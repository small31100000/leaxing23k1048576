// 阿星 × 时间胶囊：录音模块（声明）
// 2026-12-03 写。方案 A：攒在 PSRAM，按停时一次写盘。
//
// 设计约束（交接文档 4.6，别踩）：
//   1. 弱符号保护：两个音频钩子都用 __attribute__((weak)) 声明 + 判空，
//      录音模块没进构建时盒子行为一点不变。
//   2. 音频回调里只许 memcpy，不写卡、不等锁、不打日志。
//   3. buffer 满了就丢弃并计数，绝不 malloc 失败。
//   4. 卡没挂上就说没挂上，不假装录了。
#pragma once

#include <cstdint>

// ---- 音频回调挂钩点一：阿星说话声 ----
// audio_codec.cc 的 OutputData() 每块调用。只做 memcpy，立刻返回。
// 没在录（或录的不是阿星）直接 return（一个原子判断）。
extern "C" int CapsuleFeed(const int16_t* pcm, int samples);

// ---- 音频回调挂钩点二：了了的声音 ----
// audio_codec.cc 的 InputData() 读到有效样本后调用。同样只做 memcpy。
// 录的是了了的语气、感情、童音、少年音、变声期的沙哑——他本人的成长记录。
extern "C" int ChildFeed(const int16_t* pcm, int samples);

// ---- 注册 MCP 工具 ----
// 由 lichuang_dev_board.cc 的 InitializeTools() 调用，和音乐工具并排。
// 工具：
//   self.capsule.start       录阿星的声音（参数 to_age = 听的人那一年几岁）
//   self.capsule.start_child 录了了的声音（参数 child_age = 他现在的岁数）
//   self.capsule.stop        停止并落盘
//   self.capsule.status      问到哪了
//
// 文件名格式（2026-12-03 下午妈妈定）：
//   <年龄补到 5 位>_capsule_<开机秒数>.wav   阿星的声音
//   <年龄补到 5 位>_child_<开机秒数>.wav     了了的声音
//   例：00010_capsule_297.wav / 00008_child_1523.wav
//   5 位是意象：留位，说明不止 1000。按文件名排序就是按年龄排。
void InitializeCapsuleTools();
