#pragma once

#include <stdbool.h>

/// 起播 playlist.txt 里的第 index 首；index < 0 表示从头开始。
void playerStart(int index);

/// 停止播放并释放音频会话（会话只有两个，放完就得还回去）。
void playerStop(void);

/// delta = +1 下一首，-1 上一首。
void playerSkip(int delta);

/// true 暂停，false 继续。
void playerSetPaused(bool paused);

/// 建常驻播放线程。只在真有播放请求时才打开音频输出。
void playerInit(void);