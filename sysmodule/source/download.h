#pragma once

/// 轮询 /anycloud/downloads/*.req，有新请求就起工作线程按顺序下载。
/// 由 main 的轮询循环调用。
void downloadScan(void);