// 阿星 × 立创实战派：TF 卡音乐工具（声明）
// 由 lichuang_dev_board.cc 的 InitializeTools() 调用注册
#pragma once

// 注册音乐工具（list / play / stop / status）
void InitializeSdCardMusicTools();

// 现在是不是在放歌（按钮那边用来判断：这一下是"停歌"还是"开始说话"）
bool IsSdCardMusicPlaying();

// 立刻停歌（按 B 键用）：在放就停掉，并返回 true；没在放返回 false
bool StopSdCardMusicNow();
