// 阿星 × 时间胶囊：录音模块 v1
// 2026-12-03 写。方案 A：攒在 PSRAM，按停时一次写盘。
//
// 为什么只录人声：挂钩点在 AudioCodec::OutputData()，音乐走 OutputMusicData()，不经过这里。
// 数据格式天生就是 WAV：说话出口写喇叭的就是 16 位、单声道、24000Hz PCM，
//   补 44 字节头，正文照抄，零转码（妈妈原话："统一把音频格式定为 wav，省得转码"）。
//
// 三重保护（交接文档 4.6）：
//   1. CapsuleFeed 是 extern "C" 弱符号，audio_codec.cc 里判空调用 →
//      本文件万一没进构建，盒子行为一点不变。
//   2. CapsuleFeed 在音频回调里执行，只做 memcpy + 游标前进，不写卡、不等锁、不打日志。
//   3. PSRAM 缓冲固定 5MB（约 1 分 49 秒），满了就丢并计数，绝不 malloc 中途失败。
//
// 落盘：self.capsule.stop 里一次写完 44 字节头 + 整个缓冲。
//   写卡耗时约 1 秒（5MB @ ~5MB/s），在 MCP 工具线程里做，不在音频回调里，不影响说话。
//
// 卡没挂上就说没挂上（只查挂载点存在与否，不重复挂卡）。

#include "capsule_recorder.h"
#include "sdcard_music_mcp_tool.h"
#include "mcp_server.h"
#include "board.h"
#include "audio_codec.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define SPEAKER_RATE  24000   // 与板子 config.h 的 AUDIO_OUTPUT_SAMPLE_RATE 一致
#define SD_MOUNT      "/sdcard"

static const char* TAG = "TimeCapsule";

namespace {

// 卡好不好，交给音乐模块的 EnsureSdCardHealthyForWrite() 判断。
// 它做的是：真读一次根目录 → 读不动就卸载重挂 → 再读一次确认。
// 只 stat() 不够——挂载点目录永远在，哪怕底下的 FAT 已经失效。
bool CapsuleSdReady() {
    return EnsureSdCardHealthyForWrite();
}

// ---------- 录音缓冲（分块，不要求连续）----------
// v2 修正（2026-12-03 08:25）：v1 一次申请 5MB 连续内存，盒子报"空间不够"。
// 病根：开机时 LVGL 已从 PSRAM 拿走约 4.5MB（2.5MB 内存池 + 2MB 图片缓存），
//       8MB PSRAM 被打散，虽有空余但拼不出连续 5MB。
// 方子：分块申请——每块 1MB，能拿几块拿几块，最少 1 块（约 21.8 秒）就能录。
//       音频回调里只做"块内 memcpy + 游标前进"，跨块落盘在 stop 时顺序写。
//       这样碎片化只影响"能录多长"，不会让整个功能用不了。
constexpr size_t kChunkBytes     = 1 * 1024 * 1024;   // 每块音频 ~21.8 秒
constexpr size_t kMaxChunks      = 5;                  // 最多 5 块 = 5MB ≈ 109 秒
constexpr size_t kChunkSamples   = kChunkBytes / sizeof(int16_t);

// 了了的声音增益（2026-12-03 下午加）：立体声平均后音量偏小，放大补回来。
// 3 → 6：实测 RMS 只有 1300 左右，太轻；6 倍后约 7800，正常说话音量。
// 带削顶保护，放大过头也只是峰值削平，不会爆音成噪声。
constexpr int32_t kChildGain = 6;

int16_t* g_chunks[kMaxChunks] = {nullptr};
size_t g_chunk_count = 0;                              // 实际拿到几块
std::atomic<size_t> g_write_pos{0};  // 已经写了多少采样（跨块连续计数）
std::atomic<bool> g_recording{false}; // 是否正在录（音频回调每块先看这个）
std::atomic<size_t> g_dropped{0};    // buffer 满了丢掉的采样数
std::atomic<int64_t> g_start_us{0};  // 开始时间（esp_timer_get_time）
std::atomic<int> g_target_age{10};  // 这段胶囊录给几岁的了了（2026-12-03 加）

// 录谁的声音（2026-12-03 下午加）
//   0 = 阿星（说话出口 OutputData）
//   1 = 了了（麦克风输入 InputData）
// 两条路各有各的钩子：CapsuleFeed 管阿星，ChildFeed 管了了。
std::atomic<int> g_source{0};

// 录了了时强制开麦克风，stop 后还原成原来的状态（不是无脑关掉）
bool g_mic_was_enabled = false;

// 落盘和开始/停止互斥：防止"正在写卡时又点开始"把缓冲读串
std::mutex g_file_mutex;

size_t CapacitySamples() { return g_chunk_count * kChunkSamples; }

size_t CapacitySeconds() { return CapacitySamples() / SPEAKER_RATE; }
}  // namespace

// ============ 音频回调钩子（唯一的热路径）============
// 共用的写缓冲逻辑：阿星和了了两条路都走这个。
// 只做三件事：看标志、memcpy、游标前进。不打印、不申请、不等锁。
namespace {
// src_channels：源数据是几声道。
//   说话出口 OutputData 给的是单声道（1）。
//   麦克风入口 InputData 给的是立体声（2）——box_audio_codec.cc 里
//   slot_mode = I2S_SLOT_MODE_STEREO、slot_mask = I2S_STD_SLOT_BOTH。
//   立体声必须在这里混成单声道，否则 WAV 头写"单声道"但数据是 LRLRLR，
//   播放时时间翻倍 → 就是"拖慢"。
int FeedSamples(const int16_t* pcm, int samples, int src_channels) {
    if (!g_recording.load(std::memory_order_relaxed)) return 0;
    if (pcm == nullptr || samples <= 0) return 0;
    if (src_channels < 1) src_channels = 1;

    // 单声道采样数（立体声时是输入的一半）
    int mono_count = samples / src_channels;

    size_t pos = g_write_pos.load(std::memory_order_relaxed);
    size_t cap = CapacitySamples();
    if (pos >= cap) {
        g_dropped.fetch_add((size_t)mono_count, std::memory_order_relaxed);
        return 0;
    }
    size_t room = cap - pos;
    size_t n = ((size_t)mono_count < room) ? (size_t)mono_count : room;

    // 边混边写：可能横跨两块。
    size_t done = 0;
    while (done < n) {
        size_t at = pos + done;
        size_t chunk = at / kChunkSamples;
        size_t off = at % kChunkSamples;
        size_t block_room = kChunkSamples - off;
        size_t take = (n - done < block_room) ? (n - done) : block_room;

        int16_t* dst = g_chunks[chunk] + off;
        if (src_channels == 1) {
            memcpy(dst, pcm + done, take * sizeof(int16_t));
        } else {
            // 立体声 → 单声道：左右相加取平均。除声道数，不会爆音。
            // 平均之后音量约降 6dB，所以再乘 kChildGain 补回来（带削顶保护）。
            const int16_t* src = pcm + done * src_channels;
            for (size_t k = 0; k < take; ++k) {
                int32_t sum = 0;
                for (int c = 0; c < src_channels; ++c) {
                    sum += src[k * src_channels + c];
                }
                int32_t v = (sum / src_channels) * kChildGain;
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                dst[k] = (int16_t)v;
            }
        }
        done += take;
    }
    g_write_pos.store(pos + n, std::memory_order_relaxed);
    if (n < (size_t)mono_count) {
        g_dropped.fetch_add((size_t)mono_count - n, std::memory_order_relaxed);
    }
    return (int)n;
}
}  // namespace

// ============ 音频钩子（唯一的热路径）============
// 阿星的说话声出口。OutputData 给的是单声道。
extern "C" int CapsuleFeed(const int16_t* pcm, int samples) {
    if (g_source.load(std::memory_order_relaxed) != 0) return 0;   // 不是录阿星
    return FeedSamples(pcm, samples, 1);
}

// 了了的声音入口（麦克风）。
// 2026-12-03 第三次改：绝不能自己开任务抢麦克风——
//   抢了以后对话任务读不到数据，说不成「停止录音」，录音就停不下来（实测）。
// 正确做法：对话任务读完数据后，把同一份数据复制一份给这里。
//   对话任务只在"听"的时候才读，那正好就是孩子在说话的时候；
//   阿星说话时对话任务不读，这里也不录——所以阿星的声音天然进不来。
//
// 声道数：AudioService::ReadAudioData 在 input_sample_rate != 16000 时才保留
// 双声道，否则会先重采样成 16000 单声道。所以这里不能写死 2，
// 由调用方（AudioCodec::InputData）告诉我们 data 里已经是几声道。
// 为简单起见：AudioCodec::InputData 里的 data 来自 codec->Read()，
// 而 Read() 永远按 codec 的原始格式（立体声）填——重采样是在 ReadAudioData 里
// 之后才做的。所以这里就是 codec 的声道数。
extern "C" int ChildFeed(const int16_t* pcm, int samples) {
    if (g_source.load(std::memory_order_relaxed) != 1) return 0;   // 不是录了了
    auto* codec = Board::GetInstance().GetAudioCodec();
    int ch = (codec != nullptr) ? codec->input_channels() : 2;
    return FeedSamples(pcm, samples, ch);
}

namespace {

// ---------- WAV 头 ----------
// 44 字节，标准 RIFF/WAVE，16 位单声道。全部按小端写死。
void WriteWavHeader(FILE* f, uint32_t data_bytes) {
    uint8_t h[44];
    auto put_u32 = [](uint8_t* p, uint32_t v) {
        p[0] = (uint8_t)(v & 0xFF);
        p[1] = (uint8_t)((v >> 8) & 0xFF);
        p[2] = (uint8_t)((v >> 16) & 0xFF);
        p[3] = (uint8_t)((v >> 24) & 0xFF);
    };
    auto put_u16 = [](uint8_t* p, uint16_t v) {
        p[0] = (uint8_t)(v & 0xFF);
        p[1] = (uint8_t)((v >> 8) & 0xFF);
    };
    memcpy(h + 0, "RIFF", 4);
    put_u32(h + 4, 36 + data_bytes);       // 整个文件大小 - 8
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    put_u32(h + 16, 16);                    // fmt 块长度
    put_u16(h + 20, 1);                     // PCM
    put_u16(h + 22, 1);                     // 单声道
    put_u32(h + 24, SPEAKER_RATE);          // 采样率
    put_u32(h + 28, SPEAKER_RATE * 2);      // 字节率
    put_u16(h + 32, 2);                     // 块对齐
    put_u16(h + 34, 16);                    // 位深
    memcpy(h + 36, "data", 4);
    put_u32(h + 40, data_bytes);
    fwrite(h, 1, 44, f);
}

std::string CapsuleStart(int to_age, int source) {
    std::lock_guard<std::mutex> lk(g_file_mutex);

    if (g_recording.load()) {
        return std::string("已经在录了，先 stop 再重新开始。");
    }
    if (!CapsuleSdReady()) {
        return std::string("TF卡没挂上，录不了：可能没插卡，或者卡读不出来。");
    }

    // 目标年龄：阿星传几岁就存几岁。传 0 或不合理就用 10 兜底（但会说出来）。
    // 上限放到 100000 —— 5 位数字前缀，留位给"不止 1000"。
    if (to_age <= 0 || to_age > 100000) {
        to_age = 10;
    }
    g_target_age.store(to_age);
    g_source.store(source == 1 ? 1 : 0);

    // 录了了：把麦克风打开，让对话任务能持续读到数据。
    // 2026-12-03 第三次修：绝不起自己的读任务抢麦克风——
    //   抢了对话任务就读不到，说不成「停止录音」，录音停不下来（实测教训）。
    //   现在只开麦，数据由对话任务读，读到就复制一份给 ChildFeed。
    g_mic_was_enabled = false;
    if (g_source.load() == 1) {
        auto codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr) {
            g_mic_was_enabled = codec->input_enabled();
            codec->EnableInput(true);
            ESP_LOGI(TAG, "mic forced ON for child recording (was %s)",
                     g_mic_was_enabled ? "on" : "off");
        }
    }

    if (g_chunk_count == 0) {
        // 分块申请：能拿几块拿几块。先试 PSRAM，拿不到再退内部 RAM。
        // 每块 1MB，碎掉的 PSRAM 也还能拼上几块——这才是治"空间不够"的正方子。
        for (size_t i = 0; i < kMaxChunks; ++i) {
            void* p = heap_caps_malloc(kChunkBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (p == nullptr) {
                p = heap_caps_malloc(kChunkBytes, MALLOC_CAP_8BIT);
            }
            if (p == nullptr) break;   // 拿不到就停，已拿到的照样能用
            g_chunks[i] = (int16_t*)p;
            g_chunk_count = i + 1;
        }
        if (g_chunk_count == 0) {
            return std::string("内存不够，1MB 都腾不出来，录不了。");
        }
        ESP_LOGI(TAG, "capsule buffer: %u chunks x %uKB = %u sec",
                 (unsigned)g_chunk_count, (unsigned)(kChunkBytes / 1024),
                 (unsigned)CapacitySeconds());
    }

    g_write_pos.store(0);
    g_dropped.store(0);
    g_start_us.store(esp_timer_get_time());
    g_recording.store(true);
    ESP_LOGI(TAG, "capsule start, to_age=%d, source=%d, capacity=%u sec", to_age,
             g_source.load(), (unsigned)CapacitySeconds());
    std::string who = (source == 1) ? "了了" : "阿星";
    std::string hint = (source == 1)
        ? "录的时候我尽量不说话，你说吧。"
        : "";
    return "开始录" + who + "的声音了，对应 " + std::to_string(to_age) + " 岁。最长约 " +
           std::to_string(CapacitySeconds()) + " 秒，" + hint + "说完就 stop。";
}

std::string CapsuleStop() {
    std::lock_guard<std::mutex> lk(g_file_mutex);

    if (!g_recording.load()) {
        return std::string("现在没在录。");
    }
    g_recording.store(false);   // 先关闸，音频回调从此不再写

    // 还原麦克风状态（录了了时强制开过）
    if (g_source.load() == 1) {
        auto codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr && !g_mic_was_enabled) {
            codec->EnableInput(false);
            ESP_LOGI(TAG, "mic restored to OFF after child recording");
        }
        g_mic_was_enabled = false;
    }

    size_t samples = g_write_pos.load();
    size_t dropped = g_dropped.load();
    int64_t elapsed_s = (esp_timer_get_time() - g_start_us.load()) / 1000000;

    if (samples == 0) {
        return std::string("没录到声音，没存文件。（是不是这段时间没说话？）");
    }
    if (!CapsuleSdReady()) {
        return std::string("TF卡不见了，录音丢了。抱歉。");
    }

    // 文件名：<5位年龄>_capsule_<开机秒数>.wav
    // 2026-12-03 下午定：年龄放最前面，补到 5 位 —— 这样按文件名排序就是按年龄排。
    // 5 位是妈妈的意象：留位，说明不止 1000。
    // 例：00010_capsule_297.wav  01000_capsule_2915.wav
    // 阿星的声音存 capsule_*，了了的声音存 child_*（同前缀，排序时挨在一起好对照）。
    char name[80];
    const char* kind = (g_source.load() == 1) ? "child" : "capsule";
    snprintf(name, sizeof(name), "%05d_%s_%lld.wav", g_target_age.load(), kind,
             (long long)(esp_timer_get_time() / 1000000));
    std::string path = std::string(SD_MOUNT) + "/" + name;

    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return std::string("打不开文件，写不进去：") + path;
    }
    uint32_t data_bytes = (uint32_t)(samples * sizeof(int16_t));
    WriteWavHeader(f, data_bytes);

    // 分块顺序写：一块一块搬，最后一块可能只写一部分。
    // 缓冲是散的，但文件必须是连续的——顺序写出来就是一段完整的 WAV。
    size_t wrote = 0;
    for (size_t i = 0; i < g_chunk_count && wrote < samples; ++i) {
        size_t this_chunk = kChunkSamples;
        if (i == g_chunk_count - 1) {
            // 最后一块：只写到 samples 为止
            this_chunk = samples - wrote;
            if (this_chunk > kChunkSamples) this_chunk = kChunkSamples;
        }
        size_t n = fwrite(g_chunks[i], sizeof(int16_t), this_chunk, f);
        wrote += n;
        if (n != this_chunk) break;   // 卡写不动了，如实报错
    }
    fclose(f);

    if (wrote != samples) {
        return std::string("写盘只写了 ") + std::to_string(wrote) + "/" +
               std::to_string(samples) + " 个采样，文件可能坏了：" + path;
    }

    ESP_LOGI(TAG, "capsule saved: %s, %u samples, %lld s", path.c_str(),
             (unsigned)samples, (long long)elapsed_s);

    std::string msg = "录好了，存成 " + path + "。时长约 " + std::to_string(elapsed_s) + " 秒";
    if (dropped > 0) {
        // 采样数 ÷ 每秒采样数 = 秒
        msg += "；缓冲满了，后面丢了约 " + std::to_string(dropped / SPEAKER_RATE) + " 秒。";
    } else {
        msg += "。";
    }
    return msg;
}

std::string CapsuleStatus() {
    if (!g_recording.load()) {
        return std::string("现在没在录。");
    }
    size_t samples = g_write_pos.load();
    size_t secs = samples / SPEAKER_RATE;
    size_t dropped = g_dropped.load();
    std::string msg = "正在录，已经 " + std::to_string(secs) + " 秒，最长 " +
                      std::to_string(CapacitySeconds()) + " 秒";
    if (dropped > 0) msg += "（缓冲已满，后面在丢）";
    return msg;
}

}  // namespace

// ============ 注册 MCP 工具 ============
void InitializeCapsuleTools() {
    auto& mcp_server = McpServer::GetInstance();

    mcp_server.AddTool(
        "self.capsule.start",
        "Start recording a time capsule of AXING's own voice (from the speaker output) into PSRAM, "
        "saved as <AGE padded to 5 digits>_capsule_<seconds>.wav on the TF card. "
        "Maximum about 109 seconds. Call self.capsule.stop to save it.\n"
        "IMPORTANT: pass to_age — the age of the listener this message is for. "
        "If the user says '录给300岁的了了' or 'for his 60th birthday', pass that number. "
        "Ask the user which age if it is not clear; never silently assume 10.",
        // 用带默认值的构造：属性一定存在，operator[] 不会 abort。
        // 范围 1..100000，5 位前缀留位给"不止 1000"。
        PropertyList({Property("to_age", kPropertyTypeInteger, 10, 1, 100000)}),
        [](const PropertyList& properties) -> ToolResult {
            int to_age = properties["to_age"].value<int>();
            return CapsuleStart(to_age, 0);
        });

    mcp_server.AddTool(
        "self.capsule.start_child",
        "Start recording LIAOLIAO'S OWN VOICE from the microphone, saved as "
        "<AGE padded to 5 digits>_child_<seconds>.wav on the TF card. "
        "Use this to keep a record of how the child sounds at this age — his tone, his mood, "
        "his child voice now and his breaking voice later. Maximum about 109 seconds. "
        "Call self.capsule.stop to save it.\n"
        "IMPORTANT: pass child_age — the child's CURRENT age (not a future age). "
        "Ask if not clear. Note: recording the child needs the microphone to be on, "
        "which normally means the box is in a listening/chat state.",
        PropertyList({Property("child_age", kPropertyTypeInteger, 8, 1, 100000)}),
        [](const PropertyList& properties) -> ToolResult {
            int child_age = properties["child_age"].value<int>();
            return CapsuleStart(child_age, 1);
        });

    mcp_server.AddTool(
        "self.capsule.stop",
        "Stop recording and save the time capsule as a WAV file on the TF card. "
        "Returns the file path and duration. Call this after self.capsule.start or "
        "self.capsule.start_child when the speech is done.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult { return CapsuleStop(); });

    mcp_server.AddTool(
        "self.capsule.status",
        "Check whether a time capsule recording is in progress and how long it has been recording.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult { return CapsuleStatus(); });

    ESP_LOGI(TAG, "time capsule tools ready");
}
