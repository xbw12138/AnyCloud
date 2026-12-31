#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <switch.h>

/// SD 卡上的文件协议。app 按 HOME 被 suspend 之后没人能给它发 IPC，所以两边的
/// 全部往来都落成文件：app 写请求，模块写状态。
#define ANYCLOUD_DIR      "/anycloud"
#define MODULE_LOG_PATH   "/anycloud/module.log"
#define PLAYLIST_PATH     "/anycloud/playlist.txt"
#define PLAYER_CMD_PATH   "/anycloud/player.cmd"
#define PLAYER_STATE_PATH "/anycloud/player.state"
#define HEARTBEAT_PATH    "/anycloud/heartbeat"
#define DOWNLOADS_DIR     "/anycloud/downloads"
#define CACERT_PATH       "/anycloud/cacert.pem"

/// playlist.txt 里不以 / 开头的路径都相对这个目录。
#define MEDIA_DIR "/media"

void sdLog(const char* text);
void sdLogRc(const char* tag, Result rc);

/// 挂载 SD 卡并建出 /anycloud。由 main 在 __appInit 之后调用。
void commonInitFs(void);

/// SD 卡文件系统句柄；挂载失败时返回 NULL。
FsFileSystem* cloudFs(void);

/// 下载工作线程专用的句柄。主线程与下载线程过去共用同一份，而主线程在下载进行中
/// 新建 .state 恰好就是那条唯一失败的路 —— 拆开后不必再猜是不是这个原因。
FsFileSystem* workerFs(void);

/// 读一个小文本文件。配置与状态都在这个量级，所以一次读完，不做流式。
bool readTextFile(const char* path, char* out, size_t cap);

/// 整文件覆盖写。
bool writeTextFile(const char* path, const char* text);

/// 去掉首尾空白，原地返回。
char* trimLine(char* text);

/// 在 "key=value" 文本里找 key 的值；找不到返回 NULL。value 直到行尾。
const char* findValue(const char* text, const char* key);

/// 逐级建目录，已存在不算失败。
bool ensureDirectory(FsFileSystem* fs, const char* path);