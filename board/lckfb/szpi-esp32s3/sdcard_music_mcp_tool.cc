// 阿星 × 立创实战派：TF 卡（SDMMC 1线）+ 音乐 MCP 工具 v2（真唱版）
// v1（2026-11-28 早）：挂卡 + 列表 + 如实告知——"播放器引擎还在造"。
// v2（2026-11-28 上午）：播放器引擎上线，真唱：
//   TF卡 → 读取 → esp_audio_codec 通用解码（mp3/flac；wav 自己拆头直读）
//   → 折成单声道16位 → 流式线性插值重采样到喇叭采样率(24kHz) → AudioCodec::OutputData 出声。
//   解码器和喇叭都是工程里现成的（managed_components 默认全开；对话走的同一条 I2S 通道）。
//   放歌跑在独立任务里，不占对话线程；self.music.stop 随时停，self.music.status 随时问。
//   了了的规矩不变：做不到就说做不到（m4a 外壳暂不支持会如实说明），绝不假装在播。
// v2.1（2026-11-28 上午）：修"声音抖"——真唱实测有断续。病根：单线程"读一口放一口"，
//   读卡/解码的颠簸直接传到喇叭。方子：修一个"蓄水池"（100KB 环形池，约2秒音频）——
//   解码和放音拆成两个任务，解码只管灌池、放音只管匀速舀，喇叭从此听不见卡的一口慢。
// 依据：立创官方例程 03-micro_sd（CLK=47 CMD=48 D0=21，1线，内部上拉）。
// 构建依赖：main/CMakeLists.txt 的 file(GLOB BOARD_SOURCES ...*.cc) 自动收录本文件；
//           FATFS 长文件名/中文码页已加到本板 config.json 的 sdkconfig_append。

#include "sdcard_music_mcp_tool.h"
#include "mcp_server.h"
#include "board.h"
#include "audio_codec.h"
#include "application.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/ringbuf.h>
#include <freertos/task.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"

#include "decoder/esp_audio_dec.h"
#include "decoder/esp_audio_dec_default.h"

#define SD_PIN_CLK  GPIO_NUM_47
#define SD_PIN_CMD  GPIO_NUM_48
#define SD_PIN_D0   GPIO_NUM_21
#define SD_MOUNT    "/sdcard"
#define SPEAKER_RATE 24000   // 与板子 config.h 的 AUDIO_OUTPUT_SAMPLE_RATE 一致

static const char* TAG = "SdCardMusic";

namespace {

sdmmc_card_t* g_sd_card = nullptr;
bool g_sd_mounted = false;

// ---------- 播放器引擎状态 ----------
std::atomic<bool> g_music_playing{false};
std::atomic<bool> g_music_stop{false};
std::mutex g_music_mutex;                    // 只保护 g_music_current 的读写
std::string g_music_current;                 // 正在播的歌名（status 工具用）

constexpr int kInputChunkBytes = 16 * 1024;  // 每次从卡里读的字节数
constexpr int kOutFrameInit   = 64 * 1024;   // 解码输出缓冲初始大小（不够会按需扩）
constexpr int kSliceSamples   = 2400;       // 放音任务每次喂喇叭的采样数（约100ms，兼顾停止响应）
constexpr int kRbBytes        = 100 * 1024;  // 蓄水池：约2秒音频，卡偶尔慢一口完全听不出来

// v2.1 蓄水池：解码（生产者）和放音（消费者）分两个任务，中间隔一个池子——
// 读卡和解码再颠簸，池子里存着水，喇叭照样匀速出声，这就是治"抖"的方子。
std::atomic<bool> g_music_feeding_done{false};  // 解码任务承诺：置 true 后不再碰池子
RingbufHandle_t g_music_rb = nullptr;          // 蓄水池本体（一次一池，放音任务收尾时拆走）

bool EnsureSdMounted() {
    if (g_sd_mounted) return true;
    if (g_sd_card == nullptr) {
        esp_vfs_fat_sdmmc_mount_config_t mount_config = {
            .format_if_mount_failed = false,  // 绝不自动格式化——卡里是乐乐的歌
            .max_files = 5,
            .allocation_unit_size = 16 * 1024,
        };
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
        slot_config.width = 1;                    // 板载卡槽是 1 线模式（官方例程定案）
        slot_config.clk = SD_PIN_CLK;
        slot_config.cmd = SD_PIN_CMD;
        slot_config.d0 = SD_PIN_D0;
        slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

        esp_err_t ret = esp_vfs_fat_sdmmc_mount(SD_MOUNT, &host, &slot_config, &mount_config, &g_sd_card);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(ret));
            return false;
        }
        sdmmc_card_print_info(stdout, g_sd_card);
    }
    g_sd_mounted = true;
    return true;
}

bool IsMusicFile(const std::string& name) {
    auto ends_with = [&name](const char* suffix) {
        size_t n = name.length(), m = strlen(suffix);
        if (n < m) return false;
        for (size_t i = 0; i < m; ++i) {
            char c = name[n - m + i];
            if (c >= 'A' && c <= 'Z') c += 32;
            if (c != suffix[i]) return false;
        }
        return true;
    };
    return ends_with(".mp3") || ends_with(".wav") || ends_with(".m4a") || ends_with(".flac");
}

std::string ListMusicFiles() {
    if (!EnsureSdMounted()) return std::string("TF卡没挂上：可能没插卡，或者卡读不出来。");
    DIR* dir = opendir(SD_MOUNT);
    if (dir == nullptr) return std::string("TF卡挂上了，但打开根目录失败。");
    std::string out = "TF卡里的音乐文件：";
    int count = 0;
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name = ent->d_name;
        if (!IsMusicFile(name)) continue;
        out += "\n- " + name;
        if (++count >= 50) { out += "\n（先列前50个）"; break; }
    }
    closedir(dir);
    if (count == 0) return std::string("TF卡挂上了，但里面还没放音乐文件（支持 mp3/wav/m4a/flac）。");
    return out;
}

// ---------- 播放器引擎 ----------

// 流式线性插值重采样：任意采样率 → 24kHz，单声道。
// 跨块保持插值状态（prev 样本 + 下一个输出点的输入坐标），不会在块边界变调。
struct Resampler {
    double step = 1.0;       // 输入步长 = src_rate / 24000
    double next_pos = 0.0;   // 下一个输出点在输入流中的坐标
    int32_t prev = 0;        // 上一个输入样本
    bool have_prev = false;
    int64_t idx = 0;         // 已处理到的输入样本绝对坐标

    void Feed(const std::vector<int16_t>& in, int src_rate, std::vector<int16_t>& out) {
        if (src_rate == SPEAKER_RATE) {
            out.insert(out.end(), in.begin(), in.end());
            return;
        }
        step = (double)src_rate / (double)SPEAKER_RATE;
        for (size_t i = 0; i < in.size(); ++i) {
            int32_t x = in[i];
            if (!have_prev) {
                have_prev = true;
                prev = x;
                idx = 1;
                next_pos = step;      // 第一个输出点就是第一个样本
                out.push_back((int16_t)x);
                continue;
            }
            int64_t cur = idx;        // 当前样本 x 的绝对坐标
            while (next_pos <= (double)cur) {
                double t = next_pos - (double)(cur - 1);   // 在 prev..x 区间内的分数位置
                if (t < 0.0) t = 0.0;
                if (t > 1.0) t = 1.0;
                double v = prev + (x - prev) * t;
                out.push_back((int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v)));
                next_pos += step;
            }
            prev = x;
            idx++;
        }
    }
};

// 把一段音频帧（bits 位深、ch 声道的小端 packed 数据）折成单声道 int16。
// 支持 8（无符号，WAV 惯例）/16/24/32 位；多声道取平均。不支持的字深返回 false。
bool FramesToMono(const uint8_t* buf, uint32_t bytes, uint8_t bits, uint8_t ch, std::vector<int16_t>& mono) {
    if (ch < 1 || ch > 4) return false;
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return false;
    size_t frame_bytes = (size_t)(bits / 8) * ch;
    if (bytes < frame_bytes) return false;
    size_t frames = bytes / frame_bytes;
    mono.resize(frames);
    for (size_t i = 0; i < frames; ++i) {
        const uint8_t* fp = buf + i * frame_bytes;
        int32_t acc = 0;
        for (int c = 0; c < ch; ++c) {
            const uint8_t* p = fp + (size_t)c * (bits / 8);
            int32_t s;
            if (bits == 16) {
                s = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
            } else if (bits == 32) {
                int32_t v = (int32_t)(((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
                                      ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
                s = v >> 16;                      // 取高16位，保号
            } else if (bits == 24) {
                uint32_t v24 = ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                s = ((int32_t)(v24 << 8)) >> 16;  // 先符号扩展再取高16位
            } else {                              // 8 位无符号
                s = ((int32_t)p[0] - 128) << 8;
            }
            acc += s;
        }
        mono[i] = (int16_t)(acc / ch);
    }
    return true;
}

// 解码出来的一段 PCM → 变换单声道24kHz → 整段灌进蓄水池（放音任务从池里匀速舀）
bool EmitPcm(const uint8_t* buf, uint32_t bytes, uint8_t bits, uint8_t ch, int src_rate,
             Resampler& rs, std::vector<int16_t>& work, RingbufHandle_t rb) {
    std::vector<int16_t> mono;
    if (!FramesToMono(buf, bytes, bits, ch, mono)) return false;
    work.clear();
    rs.Feed(mono, src_rate, work);
    size_t off = 0;
    while (off < work.size()) {
        if (g_music_stop.load()) return true;
        size_t n = work.size() - off;               // 每勺约100ms，随时能查停止旗
        if (n > (size_t)kSliceSamples) n = kSliceSamples;
        if (xRingbufferSend(rb, work.data() + off, n * sizeof(int16_t), pdMS_TO_TICKS(100)) == pdTRUE) {
            off += n;
        } else if (g_music_stop.load()) {
            return true;    // 停止导致的灌不进去不算病，干净退出
        }
        // 池子暂时满：100ms 后重试同一勺（放音任务在匀速舀水，很快腾出位置）
    }
    return true;
}

// WAV 文件头解析：RIFF/fmt /data，取采样率、声道、位深、数据区起点
struct WavInfo {
    uint32_t data_offset = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
};

bool ParseWavHeader(FILE* f, WavInfo& w) {
    uint8_t h[12];
    if (fread(h, 1, 12, f) != 12) return false;
    if (memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) return false;
    bool have_fmt = false, have_data = false;
    for (int guard = 0; guard < 64 && !have_data; ++guard) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) != 8) return false;
        uint32_t size = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) |
                        ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < 16 || fread(fmt, 1, 16, f) != 16) return false;
            w.channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            w.sample_rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                            ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            w.bits = (uint16_t)(fmt[14] | (fmt[15] << 8));
            if (size > 16) fseek(f, size - 16, SEEK_CUR);
            have_fmt = true;
        } else if (memcmp(ch, "data", 4) == 0) {
            w.data_offset = (uint32_t)ftell(f);
            have_data = true;   // data 区大小不管，读到文件尾即止
        } else {
            uint32_t skip = size + (size & 1);   // 块按偶数字节对齐
            if (fseek(f, skip, SEEK_CUR) != 0) return false;
        }
    }
    return have_fmt && have_data && w.channels >= 1 && w.sample_rate > 0 &&
           (w.bits == 8 || w.bits == 16 || w.bits == 24 || w.bits == 32);
}

// 播放任务：解码 → 变换 → 出声，全程查停止旗；结束自己收摊、自己退出
void MusicPlayerTask(void* arg) {
    std::string path = *static_cast<std::string*>(arg);
    delete static_cast<std::string*>(arg);

    std::string why;                 // 空 = 一切正常
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        why = "文件打不开了（卡是不是被拔了？）";
        ESP_LOGE(TAG, "fopen failed: %s", path.c_str());
    } else {
        uint8_t head[12] = {0};
        size_t head_n = fread(head, 1, sizeof(head), f);
        fseek(f, 0, SEEK_SET);
        ESP_LOGI(TAG, "head %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x n=%u",
                 head[0], head[1], head[2], head[3], head[4], head[5],
                 head[6], head[7], head[8], head[9], head[10], head[11],
                 (unsigned)head_n);
        long fsz = 0;
        if (fseek(f, 0, SEEK_END) == 0) {
            fsz = ftell(f);
            fseek(f, 0, SEEK_SET);
        }
        ESP_LOGI(TAG, "music open ok, size=%ld", fsz);
    }

    // 按扩展名选解码路线
    bool is_wav = false;
    esp_audio_type_t dec_type = ESP_AUDIO_TYPE_UNSUPPORT;
    if (why.empty()) {
        std::string low = path;
        for (auto& c : low) if (c >= 'A' && c <= 'Z') c += 32;
        if (low.find(".wav") != std::string::npos && low.rfind(".wav") == low.size() - 4) is_wav = true;
        else if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".mp3") == 0) dec_type = ESP_AUDIO_TYPE_MP3;
        else if (low.size() >= 5 && low.compare(low.size() - 5, 5, ".flac") == 0) dec_type = ESP_AUDIO_TYPE_FLAC;
        else if ((low.size() >= 4 && low.compare(low.size() - 4, 4, ".m4a") == 0) ||
                 (low.size() >= 4 && low.compare(low.size() - 4, 4, ".aac") == 0)) {
            // m4a 是 MP4 外壳，通用解码器只吃裸 AAC（ADTS），外壳拆不了——如实说，不硬撑
            fclose(f);
            {
                std::lock_guard<std::mutex> lk(g_music_mutex);
                g_music_current.clear();
            }
            g_music_playing = false;
            g_music_feeding_done = true;   // 上游这就散伙：放音任务舀干池子就收摊
            ESP_LOGW(TAG, "m4a/aac container not supported yet");
            vTaskDelete(nullptr);
            return;
        } else {
            why = "不认识的格式";
        }
    }

    // MP3 files usually start with an ID3v2 tag (title / album art).
    // The decoder does NOT skip it: it sees 'ID3' at byte 0, answers
    // "Not supported format" (-6) and eats 0 bytes. Our loop then threw
    // away the whole 16KB chunk and read the next one, so we walked the
    // entire 3.8MB file in ~14 seconds, never reaching the real audio.
    // So: walk past the tag ourselves before the first decode.
    if (!is_wav && why.empty()) {
        uint8_t tag[10] = {0};
        size_t tn = fread(tag, 1, 10, f);
        if (tn == 10 && memcmp(tag, "ID3", 3) == 0) {
            size_t tsz = ((size_t)(tag[6] & 0x7F) << 21) |
                         ((size_t)(tag[7] & 0x7F) << 14) |
                         ((size_t)(tag[8] & 0x7F) << 7)  |
                         (size_t)(tag[9] & 0x7F);
            long skip = (long)(10 + tsz);
            if (tag[5] & 0x10) skip += 10;   // footer present
            fseek(f, skip, SEEK_SET);
            ESP_LOGI(TAG, "skip ID3v2 tag, %ld bytes", skip);
        } else {
            fseek(f, 0, SEEK_SET);
        }
    }

    RingbufHandle_t rb = g_music_rb;   // 池子在开闸前就备好了
    esp_audio_dec_handle_t dec = nullptr;
    uint8_t wav_bits = 0, wav_ch = 0;
    int wav_rate = 0;

    if (why.empty() && is_wav) {
        WavInfo w;
        if (!ParseWavHeader(f, w)) {
            why = "WAV 头读不出来";
        } else if (fseek(f, w.data_offset, SEEK_SET) != 0) {
            why = "WAV 数据区跳不过去";
        } else {
            wav_bits = (uint8_t)w.bits;
            wav_ch = (uint8_t)w.channels;
            wav_rate = (int)w.sample_rate;
            ESP_LOGI(TAG, "WAV %dHz %dch %dbit", wav_rate, wav_ch, wav_bits);
        }
    } else if (why.empty()) {
        // 通用解码器（mp3/flac）——注册一次全家，用到哪个开哪个
        static std::atomic<bool> s_dec_registered{false};
        if (!s_dec_registered.exchange(true)) {
            esp_audio_dec_register_default();
        }
        esp_audio_dec_cfg_t cfg = {};
        cfg.type = dec_type;
        cfg.cfg = nullptr;
        cfg.cfg_sz = 0;
        if (esp_audio_dec_open(&cfg, &dec) != ESP_AUDIO_ERR_OK) {
            why = "解码器打不开（内存可能不够）";
        }
    }

    std::vector<uint8_t> in(kInputChunkBytes);
    size_t keep = 0;   // undecoded tail carried over from the previous read
    std::vector<uint8_t> obuf(kOutFrameInit);
    std::vector<int16_t> work;
    Resampler rs;
    bool got_any_audio = false;
    size_t total_in = 0;
    size_t total_out = 0;

    if (why.empty()) {
        int zero_cnt = 0;
        while (!g_music_stop.load()) {
            size_t fill_max = in.size() - keep;
            if (fill_max == 0) {
                // A whole chunk refused to be decoded: not aligned to a frame
                // boundary. Drop one byte and hunt for the next sync word
                // instead of stalling until the pool runs dry.
                if (++zero_cnt <= 5) {
                    ESP_LOGW(TAG, "no progress on full chunk, resync by 1 byte");
                }
                memmove(in.data(), in.data() + 1, in.size() - 1);
                keep = in.size() - 1;
                continue;
            }
            size_t got = fread(in.data() + keep, 1, fill_max, f);
            total_in += got;
            if (got == 0) break;   // end of file
            size_t avail = keep + got;
            if (is_wav) {
                if (!EmitPcm(in.data(), (uint32_t)avail, wav_bits, wav_ch, wav_rate, rs, work, rb)) {
                    why = "这段 WAV 的位深不支持";
                    break;
                }
                keep = 0;
                got_any_audio = true;
                continue;   // this chunk is done; next round reads a fresh one
            } else {
                esp_audio_dec_in_raw_t raw = {
                    .buffer = in.data(),
                    .len = (uint32_t)avail,
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                while (raw.len > 0 && !g_music_stop.load()) {
                    esp_audio_dec_out_frame_t out = {
                        .buffer = obuf.data(),
                        .len = (uint32_t)obuf.size(),
                        .needed_size = 0,
                        .decoded_size = 0,
                    };
                    auto ret = esp_audio_dec_process(dec, &raw, &out);
                    if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                        if (out.needed_size > obuf.size()) {
                            obuf.resize(out.needed_size);
                            continue;   // nothing eaten this round, retry same input
                        }
                        break;
                    }
                    if (ret == ESP_AUDIO_ERR_OK && out.decoded_size > 0) {
                        esp_audio_dec_info_t info = {};
                        if (esp_audio_dec_get_info(dec, &info) != ESP_AUDIO_ERR_OK) {
                            why = "no sample rate";
                            break;
                        }
                        total_out += out.decoded_size;
                        got_any_audio = true;
                        if (!EmitPcm(obuf.data(), out.decoded_size, info.bits_per_sample,
                                     info.channel, (int)info.sample_rate, rs, work, rb)) {
                            why = "bad bit depth / channels";
                            break;
                        }
                    }
                    if (raw.consumed == 0) {
                        break;   // decoder needs more input; keep what is left
                    }
                    raw.buffer += raw.consumed;
                    raw.len -= raw.consumed;
                }
                if (!why.empty()) break;
                // keep the undecoded tail and put it at the front of the buffer
                if (raw.len > 0) {
                    memmove(in.data(), raw.buffer, raw.len);
                }
                keep = raw.len;
            }
        }
        if (why.empty() && !got_any_audio && !g_music_stop.load()) {
            why = "一个音帧都没解出来（文件可能坏了）";
        }
    }

    // 每次收摊都报账：读了多少字节、吐出多少 PCM 字节。以后不用再猜。
    ESP_LOGW(TAG, "player exit: in=%u bytes, out=%u bytes, why=%s",
             (unsigned)total_in, (unsigned)total_out,
             why.empty() ? "normal" : why.c_str());

    if (dec != nullptr) esp_audio_dec_close(dec);
    if (f != nullptr) fclose(f);
    if (!why.empty()) ESP_LOGW(TAG, "play stop: %s", why.c_str());
    g_music_feeding_done = true;   // 承诺：从此不再碰池子（放音任务舀干池子后自己收摊）
    vTaskDelete(nullptr);
}

// 放音任务（消费者）：从蓄水池匀速舀水喂喇叭。池子见底且上游散伙 = 播完，收摊。
void MusicSpeakTask(void* arg) {
    RingbufHandle_t rb = static_cast<RingbufHandle_t>(arg);
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    codec->EnableOutput(true);
    bool aborted = false;
    for (;;) {
        if (g_music_stop.load()) { aborted = true; break; }   // 随时查停止旗，停得干脆
        size_t bytes = 0;
        int16_t* pcm = (int16_t*)xRingbufferReceiveUpTo(rb, &bytes, pdMS_TO_TICKS(100), 1024);
        if (pcm != nullptr) {
            std::vector<int16_t> slice(pcm, pcm + bytes / sizeof(int16_t));
            vRingbufferReturnItem(rb, pcm);
            codec->OutputMusicData(slice);   // 走音乐口：和说话声混成一路，说话时自动让路
        } else if (g_music_feeding_done.load()) {
            // 池子空了、上游也散伙了：再确认一小会儿没有尾巴在飞，然后收工
            vTaskDelay(pdMS_TO_TICKS(120));
            pcm = (int16_t*)xRingbufferReceiveUpTo(rb, &bytes, 0, 1024);
            if (pcm != nullptr) {
                std::vector<int16_t> slice(pcm, pcm + bytes / sizeof(int16_t));
                vRingbufferReturnItem(rb, pcm);
                codec->OutputMusicData(slice);
                continue;
            }
            break;
        }
        // 没舀到水但上游还在灌：100ms 超时已过，回去再舀
    }
    // 音乐尾巴已经全灌进混音器了？等它舀干净，再关功放（不然最后半秒会被掐断）
    if (aborted) {
        codec->AbortMusic();          // 按了 B 键：立刻收声，池子里的水不要了
    } else {
        codec->NotifyMusicFinished();   // 歌自然放完：等最后一点尾巴放干净
    }
    if (Application::GetInstance().GetDeviceState() != kDeviceStateSpeaking) {
        codec->EnableOutput(false);   // 播完关功放省点电；正在说话就别掐（对话走同一条通道）
    }
    // 收摊前先等上游真正退场（他可能还握着池边）：最多等1秒
    for (int i = 0; i < 100 && !g_music_feeding_done.load(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (g_music_feeding_done.load()) {
        vRingbufferDelete(rb);   // 上游已走，池子安全拆除
    }
    // 万一上游没退（理论上到不了这儿）：池子不拆，绝不删别人还握着的东西
    g_music_rb = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_music_mutex);
        g_music_current.clear();
    }
    g_music_playing = false;   // 这局彻底结束：状态、池子全部归位
    vTaskDelete(nullptr);
}

void StopMusic() {
    if (!g_music_playing.load()) return;
    ESP_LOGW(TAG, "stop requested");
    g_music_stop = true;
    for (int i = 0; i < 300 && g_music_playing.load(); ++i) {   // 最多等 3 秒
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    g_music_stop = false;
}

std::string PlayMusic(const std::string& filename) {
    if (!EnsureSdMounted()) return std::string("TF卡没挂上，放不了歌。");
    if (filename.find("..") != std::string::npos) return std::string("路径不对，只给文件名就好。");
    std::string path = std::string(SD_MOUNT) + "/" + filename;
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return std::string("TF卡上没找到这个文件：") + filename;

    if (g_music_playing.load()) StopMusic();   // 换歌：先把旧的停干净（等放音任务收完摊）

    RingbufHandle_t rb = xRingbufferCreate(kRbBytes, RINGBUF_TYPE_BYTEBUF);
    if (rb == nullptr) {
        return std::string("内存不够，修不起蓄水池，这次放不了。");
    }
    g_music_rb = rb;                 // 先备池子、再开闸——两个任务都从这儿取水
    g_music_feeding_done = false;    // 新一局：上游的"不再碰池子"承诺重新算数
    g_music_stop = false;
    {
        std::lock_guard<std::mutex> lk(g_music_mutex);
        g_music_current = filename;
    }
    g_music_playing = true;          // 先置位再起任务，放音任务收尾时自己清
    // 先起放音（消费者）：它天生耐等，池子空了就慢慢等上游来水
    if (xTaskCreate(MusicSpeakTask, "sd_speak", 4096, rb, 5, nullptr) != pdPASS) {
        vRingbufferDelete(rb);
        g_music_rb = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_music_mutex);
            g_music_current.clear();
        }
        g_music_playing = false;
        return std::string("内存不够，起不了放音任务，这次放不了。");
    }
    // 再起解码（生产者）：从卡里读水、解好、往池子里灌
    auto* arg = new std::string(path);
    if (xTaskCreate(MusicPlayerTask, "sd_music", 8192, arg, 4, nullptr) != pdPASS) {
        delete arg;
        g_music_feeding_done = true;   // 跟放音任务说一声：没有上游了，舀干就收摊
        return std::string("内存不够，起不了解码任务，这次放不了。");
    }
    return "开始播放《" + filename + "》，我放歌的时候你随时喊停。";
}

}  // namespace

// 给按钮那边用：现在是不是在放歌
bool IsSdCardMusicPlaying() {
    return g_music_playing.load();
}

// 给按钮那边用：立刻停歌。在放就停掉返回 true；没在放返回 false
bool StopSdCardMusicNow() {
    if (!g_music_playing.load()) return false;
    StopMusic();
    return true;
}

void InitializeSdCardMusicTools() {
    auto& mcp_server = McpServer::GetInstance();

    mcp_server.AddTool(
        "self.sdcard.status",
        "Check if the TF (microSD) card is mounted. Call this first before listing music.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            if (EnsureSdMounted()) {
                return std::string("TF卡已挂载，卡名：") + g_sd_card->cid.name;
            }
            return std::string("TF卡没挂上：可能没插卡，或者卡读不出来。");
        });

    mcp_server.AddTool(
        "self.music.list",
        "List music files (mp3/wav/m4a/flac) stored on the TF card.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            return ListMusicFiles();
        });

    mcp_server.AddTool(
        "self.music.play",
        "Play a music file from the TF card by exact file name (from self.music.list). "
        "Playback starts in the background and this tool returns immediately. "
        "Supported: mp3, wav, flac. m4a container is NOT supported yet (say so honestly).",
        PropertyList({Property("file", kPropertyTypeString)}),
        [](const PropertyList& properties) -> ToolResult {
            auto file = properties["file"].value<std::string>();
            return PlayMusic(file);
        });

    mcp_server.AddTool(
        "self.music.stop",
        "Stop the currently playing music. Use when the user asks to stop or switch songs. "
        "IMPORTANT: Do NOT call this just because the user starts talking — while music is playing, "
        "the talking voice is automatically mixed on top of the music: the music is turned down and keeps "
        "playing, so the user can chat while listening. Only stop when they actually ask to stop or change songs.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            if (!g_music_playing.load()) return std::string("现在没在放歌。");
            std::string name;
            {
                std::lock_guard<std::mutex> lk(g_music_mutex);
                name = g_music_current;
            }
            StopMusic();
            return name.empty() ? std::string("好，停了。")
                                : "好，《" + name + "》停了。";
        });

    mcp_server.AddTool(
        "self.music.status",
        "Check whether music is playing and which file.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            if (!g_music_playing.load()) return std::string("现在没在放歌。");
            std::lock_guard<std::mutex> lk(g_music_mutex);
            return g_music_current.empty() ? std::string("歌单上没写歌名，但确实在放。")
                                           : "正在播放《" + g_music_current + "》。";
        });

    ESP_LOGI(TAG, "SD card music tools v2 registered (real playback)");
}