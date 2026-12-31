#pragma once

/// 轮询 /anycloud/downloads/*.req，有新请求就起工作线程按顺序下载。
/// 由 main 的轮询循环调用。
void downloadScan(void);

/// 把上次留下的 state=running 标成 state=interrupted。
/// 开机这一刻没有任何下载在跑，所以写着 running 的一律是陈旧的。
/// 由 main 在启动时调用一次。
void downloadMarkInterrupted(void);