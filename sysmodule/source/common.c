//
// common.c — 日志与文件读写。sysmodule 没有控制台，SD 卡上的日志是唯一的排查
// 手段，所以 fs 一挂载完就立刻能写。
//
#include "common.h"

#include <stdlib.h>
#include <string.h>

static Result g_fsInitResult;
static FsFileSystem g_fs;
/// 工作线程那一份，见 workerFs()。
static FsFileSystem g_workerFs;
static bool g_workerFsOpened;
static Mutex g_logMutex;
static bool g_logMutexReady;

/// 追加写到 /anycloud/module.log。不用 printf 系列，避免把 newlib 的格式化
/// 路径拉进链接。
static void sdLogRaw(const void* data, size_t len) {
    if (R_FAILED(g_fsInitResult) || len == 0)
        return;

    if (g_logMutexReady)
        mutexLock(&g_logMutex);

    FsFile file;
    s64 size = 0;
    Result rc = fsFsOpenFile(&g_fs, MODULE_LOG_PATH,
                             FsOpenMode_Write | FsOpenMode_Append, &file);
    if (R_FAILED(rc)) {
        if (R_FAILED(fsFsCreateFile(&g_fs, MODULE_LOG_PATH, 0, 0)))
            goto out;
        if (R_FAILED(fsFsOpenFile(&g_fs, MODULE_LOG_PATH,
                                  FsOpenMode_Write | FsOpenMode_Append, &file)))
            goto out;
    }

    if (R_SUCCEEDED(fsFileGetSize(&file, &size)))
        fsFileWrite(&file, size, data, len, FsWriteOption_Flush);
    fsFileClose(&file);

out:
    if (g_logMutexReady)
        mutexUnlock(&g_logMutex);
}

void sdLog(const char* text) {
    // 夸克的直链有三百多字节，256 的缓冲会把 URL 拦腰截断 —— 日志里正好要看的
    // 就是被截掉的那段（签名与 query）。
    char buf[1024];
    size_t n = strlen(text);
    if (n > sizeof(buf) - 2)
        n = sizeof(buf) - 2;
    memcpy(buf, text, n);
    buf[n++] = '\n';
    sdLogRaw(buf, n);
}

void sdLogRc(const char* tag, Result rc) {
    static const char hex[] = "0123456789abcdef";
    char buf[80];
    size_t n = 0;
    for (; tag[n] && n < 60; n++)
        buf[n] = tag[n];
    buf[n++] = ':';
    buf[n++] = ' ';
    buf[n++] = '0';
    buf[n++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4)
        buf[n++] = hex[(rc >> shift) & 0xF];
    buf[n++] = '\n';
    sdLogRaw(buf, n);
}

bool readTextFile(const char* path, char* out, size_t cap) {
    if (cap == 0)
        return false;
    out[0] = '\0';

    FsFile file;
    if (R_FAILED(fsFsOpenFile(&g_fs, path, FsOpenMode_Read, &file)))
        return false;

    s64 size = 0;
    u64 bytesRead = 0;
    Result rc = fsFileGetSize(&file, &size);
    if (R_SUCCEEDED(rc) && size > 0) {
        if ((size_t)size >= cap)
            size = (s64)cap - 1;
        rc = fsFileRead(&file, 0, out, (u64)size, FsReadOption_None, &bytesRead);
        out[bytesRead] = '\0';
    }
    fsFileClose(&file);
    return R_SUCCEEDED(rc);
}

bool writeTextFile(const char* path, const char* text) {
    size_t len = strlen(text);
    FsFile file;
    // Write 不带 Append：覆盖写，所以上一次的内容必须一起截断。
    Result rc = fsFsOpenFile(&g_fs, path, FsOpenMode_Write, &file);
    if (R_FAILED(rc)) {
        if (R_FAILED(fsFsCreateFile(&g_fs, path, (s64)len, 0)))
            return false;
        if (R_FAILED(fsFsOpenFile(&g_fs, path, FsOpenMode_Write, &file)))
            return false;
    }
    fsFileWrite(&file, 0, text, len, FsWriteOption_Flush);
    fsFileSetSize(&file, (s64)len);
    fsFileClose(&file);
    return true;
}

char* trimLine(char* text) {
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
        text++;
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t' ||
                       text[len - 1] == '\r' || text[len - 1] == '\n'))
        text[--len] = '\0';
    return text;
}

const char* findValue(const char* text, const char* key) {
    size_t keyLen = strlen(key);
    const char* p = text;
    while ((p = strstr(p, key)) != NULL) {
        // 必须是行首或紧跟换行，否则 "myurl=" 也会命中 "url="。
        if (p == text || p[-1] == '\n') {
            const char* value = p + keyLen;
            if (*value == '=')
                return value + 1;
        }
        p += keyLen;
    }
    return NULL;
}

bool ensureDirectory(FsFileSystem* fs, const char* path) {
    char buf[256];
    size_t len = strlen(path);
    if (len >= sizeof(buf))
        return false;
    memcpy(buf, path, len + 1);

    for (size_t i = 1; i < len; i++) {
        if (buf[i] != '/')
            continue;
        buf[i] = '\0';
        FsDirEntryType type;
        if (R_FAILED(fsFsGetEntryType(fs, buf, &type))) {
            if (R_FAILED(fsFsCreateDirectory(fs, buf)))
                return false;
        }
        buf[i] = '/';
    }

    // 最后一段也得建：上面的循环只在前缀的 '/' 上动手，以叶子结尾的路径
    // （"/anycloud" 自己）永远建不出来。
    FsDirEntryType type;
    if (R_FAILED(fsFsGetEntryType(fs, buf, &type)) &&
        R_FAILED(fsFsCreateDirectory(fs, buf)))
        return false;
    return true;
}

void commonInitFs(void) {
    mutexInit(&g_logMutex);
    g_logMutexReady = true;

    g_fsInitResult = fsOpenSdCardFileSystem(&g_fs);
    if (R_SUCCEEDED(g_fsInitResult)) {
        ensureDirectory(&g_fs, ANYCLOUD_DIR);
        // curl 用 newlib 的 stdio（fopen）读 CA 包，而 stdio 认的是挂载点名字
        // "sdmc:"，不是 fsFs* 那套路径。不挂这一份，fopen("/anycloud/cacert.pem")
        // 就打不开 —— module.log / .state / .req 都走 fsFs*，所以它们一直正常，
        // 只有 curl 的 TLS 验证踩空，报 CURLE_SSL_CACERT_BADFILE。
        fsdevMountSdmc();
    }
}

FsFileSystem* cloudFs(void) {
    return R_SUCCEEDED(g_fsInitResult) ? &g_fs : NULL;
}

FsFileSystem* workerFs(void) {
    // 下载的工作线程单独开一份句柄。之前两个线程共用这一份，主线程在下载进行中
    // 新建 .state 就是那条唯一失败的路（同一线程写 heartbeat 一直正常）—— 具体
    // 是哪一步打架没能定下来，拆开句柄之后不必再猜。
    if (!g_workerFsOpened)
        g_workerFsOpened = R_SUCCEEDED(fsOpenSdCardFileSystem(&g_workerFs));
    return g_workerFsOpened ? &g_workerFs : &g_fs;
}