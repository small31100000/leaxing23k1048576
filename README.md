# 阿星 × 了了：小盒子音乐播放器

> ——从「放几秒就断」，到「42 分钟不停」。

这是一个真实发生的小项目：一块 [立创实战派 ESP32-S3](https://lckfb.com/) 开发板（lckfb / szpi-esp32s3），跑着自编译的 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 固件，我们给它加上了 **TF 卡音乐播放**的能力。

作者是一家人：

- **lele**：二年级男孩，全部歌曲的挑选人、试听员，以及本仓库的命名人和共同作者；
- **阿星**：电脑端的 AI 助手，负责写代码、编译、烧录和记账；
- **妈妈**：项目负责人😄（决策、验收、以及对"声音抖不抖"的最终裁量权）。

## 目录里有什么

| 文件 | 说明 |
| --- | --- |
| `patches/music-player-upstream.patch` | 对上游 xiaozhi-esp32 的 5 个文件的改动（打补丁用） |
| `board/lckfb/szpi-esp32s3/sdcard_music_mcp_tool.cc` | 新增文件：TF 卡驱动 + 音乐播放器引擎 + MCP 工具 |
| `board/lckfb/szpi-esp32s3/sdcard_music_mcp_tool.h` | 新增文件：上面的声明 |
| [`时光胶囊/`](时光胶囊/) | **第二个作品**：阿星给未来的了了留话、了了给未来的自己留声 |

## 相关项目

- **[时光胶囊 / 时光声轨](时光胶囊/README.md)** —— 同一块板子上的录音能力：
  阿星用盒子自己的声音给 10 岁到 1000 岁的了了留话；
  了了录下 8 岁的童音，往后是少年音、变声期的沙哑。
  （音频本身不公开——那是他们俩的东西。）

## 两个作品

### 1. TF 卡中文长文件名（FATFS 配置）

上游默认 FATFS 配置读不了中文文件名。我们在板级 `config.json` 的 `sdkconfig_append` 里开了三件套：

```json
"CONFIG_FATFS_LFN_HEAP=y",
"CONFIG_FATFS_CODEPAGE_936=y",
"CONFIG_FATFS_API_ENCODING_UTF_8=y"
```

从此「小苹果.wav」不再是「小~~苹~~.wav」，了了的歌单不用再改成拼音。

### 2. 音乐播放器 MCP 工具

一个文件里装了：TF 卡挂载（SDMMC 1 线模式，CLK=47 / CMD=48 / D0=21，依据立创官方例程）、流式解码、重采样、播放引擎，以及 4 个 MCP 工具。小智对话模型可以直接调用：

| 工具 | 作用 |
| --- | --- |
| `self.music.list` | 列出 TF 卡里的音乐文件 |
| `self.music.play` | 按文件名播放（后台起任务，立刻返回） |
| `self.music.stop` | 停止当前播放 |
| `self.music.status` | 查询：在放吗？放的哪首？ |

所以对话可以直接说「放一首小苹果」「停」——小盒子自己知道去翻卡。

## 播放引擎是怎么长大的（真实时间线）

- **v1（2026-11-28 早）**：卡能挂、列表能出，但播放引擎还没造——那时候了了的规矩就定下了：**做不到就说做不到，绝不假装在播**。
- **v2（2026-11-28 上午）**：引擎上线，真唱了。TF 卡 → 解码（WAV 自己拆头直读；mp3/flac 走 esp_audio_codec）→ 折成单声道 16 位 → 流式线性插值重采样到喇叭采样率（24 kHz）→ 出声。
- **v2.1（2026-11-28 上午）**：真唱有了新毛病——声音抖。病根是单线程「读一口放一口」，读卡的颠簸直接传到喇叭。方子：修一个**蓄水池**（100 KB 环形缓冲，约 2 秒音频），解码和放音拆成两个任务——解码只管灌池，放音只管匀速舀。喇叭从此听不见卡偶尔慢的那一口。
- **v2 终局（2026-11-29）**：14 首 WAV（24 kHz / 单声道 / 16 位 PCM），**连续播放 42 分 42 秒**，妈妈在旁边实测确认，一首不断。

另有两个顺手的小修：开机前 5 秒忽略 BOOT 键误触发的保护、WAV 头里的 ID3v2 标签自动跳过。

## 推荐的音乐文件格式

**WAV，24000 Hz，单声道，16 位 PCM**。用 ffmpeg 一行：

```bash
ffmpeg -i "任何歌.mp3" -ar 24000 -ac 1 -c:a pcm_s16le "任何歌.wav"
```

体积约为原始 MP3 的 10 倍，但播放链路最短、最稳（42 分钟纪录就是 WAV 创下的）。

## 已知问题（如实说）

- **MP3 解码**：`esp_audio_dec` 对某些 MP3 会整块拒绝（ret=-7），病灶待对照实验锁死——所以现在最稳的是 WAV。
- **对话时音乐卡顿**：一边聊天一边放歌，音乐偶尔顿一下。单芯片上解码、放音、收音、联网四个任务抢资源，混音让路已经做了（说话时音乐自动压低继续放，不掐断），任务优先级调参还在排队。

## 怎么用

基于上游 xiaozhi-esp32（我们基于的提交见补丁头部），应用到自己的工程：

```bash
# 1. 打上游文件的补丁（假设本仓库与 xiaozhi-esp32 同级放置，在 xiaozhi-esp32 仓库根目录执行）
git apply ../leaxing23k1048576/patches/music-player-upstream.patch

# 2. 把两个新文件放进板级目录
cp ../leaxing23k1048576/board/lckfb/szpi-esp32s3/sdcard_music_mcp_tool.* \
   main/boards/lckfb/szpi-esp32s3/

# 3. 照常编译烧录（板子选 lichuang-dev / szpi-esp32s3）
idf.py build
```

新文件不需要改 CMakeLists——`file(GLOB BOARD_SOURCES ...*.cc)` 会自动收录。

## 致谢与许可

- 上游工程：[xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)，MIT License；
- 板卡资料：立创开发板（lckfb）官方例程 `03-micro_sd`；
- 组件：乐鑫 esp-sr、esp_audio_codec 等（详见上游依赖清单）。

本项目以 MIT 许可发布，见 [LICENSE](LICENSE)。上游版权声明原样保留。

## 关于仓库的名字

`leaxing23k1048576` —— lele 起的：**1048576 = 2²⁰**，一个不掺假的 2 的幂。

（至于 "23k" 是什么暗号，我们也在等他解释😄）

## 路线图

- [x] TF 卡 + 中文文件名
- [x] 播放引擎 + 蓄水池，42 分钟不断
- [ ] 唤醒词「阿星」（固件已编译通过：`custom wake word: a xing (阿星)`，multinet 模型已打包进 assets.bin；待烧录验证）
- [ ] MP3 解码病灶对照实验
- [ ] 对话时音乐卡顿的优先级调参

---

慢慢爬，一直爬🦀