//
// main.c — AnyCloud Pro sysmodule 入口。
//
// 后台下载住在这里：app 按 HOME 被 suspend 之后，它照常下。输入输出走 SD 卡上的
// 文件协议（common.h），因为 app 挂起时没人能给它发 IPC。
//
// 播放代码也在（player.c），但默认不链 ffmpeg，所以那条路径是空的 —— 真机上带
// ffmpeg 的 10 MB 镜像在 boot2 阶段就映射失败。Makefile 的 WITH_FFMPEG=1 打开它。
//
#include <stdlib.h>
#include <string.h>

#include <stdlib.h>
#include <string.h>

#include <curl/curl.h>
#include <netdb.h>
#include <switch.h>
#include <switch/runtime/resolver.h>
#include <switch/services/sfdnsres.h>

#include "common.h"
#include "download.h"
#include "player.h"

/* ---- 内堆 ----
 * 静态 BSS 的写法（SwLink 那样，`char nx_inner_heap[N]`）在 10 MB 的镜像上会让
 * boot2 阶段的映射失败 —— 完整版一行日志都写不出来，而 416 KB 的无 ffmpeg 版
 * 能完整跑完启动链，分界就在镜像大小上。堆本身也占 BSS，所以一并交给
 * `svcSetHeapSize` 向系统要，BSS 里只留一个指针。
 */
#define INNER_HEAP_SIZE 0x400000
static char* g_innerHeap;
static char g_fallbackHeap[0x10000];

void __libnx_initheap(void) {
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    // 启动时向系统要一块；要不到就用 BSS 里这块 64 KB 兜底，至少日志写得出
    // 来、能把崩溃点暴露出来。
    void* heap = NULL;
    const bool gotSystemHeap =
        R_SUCCEEDED(svcSetHeapSize(&heap, INNER_HEAP_SIZE)) && heap != NULL;
    g_innerHeap = gotSystemHeap ? (char*)heap : g_fallbackHeap;
    fake_heap_start = g_innerHeap;
    fake_heap_end =
        g_innerHeap + (gotSystemHeap ? INNER_HEAP_SIZE : sizeof(g_fallbackHeap));
}

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;
u32 __nx_fsdev_direntry_cache_size = 1;

/* 服务就绪前反复重试:开机早期 sm / fs 可能还没起来。 */
static Result initWithRetry(Result (*fn)(void), int attempts) {
    Result rc = fn();
    for (int i = 1; R_FAILED(rc) && i < attempts; i++) {
        svcSleepThread(500000000ULL);
        rc = fn();
    }
    return rc;
}

void __attribute__((weak)) __appInit(void) {
    Result rcSm = initWithRetry(smInitialize, 20);
    if (R_FAILED(rcSm))
        fatalThrow(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));

    Result rcFs = initWithRetry(fsInitialize, 20);
    if (R_FAILED(rcFs))
        fatalThrow(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));

    /* 尽早建立日志通道: 之后每一步失败都能在 SD 卡上看到 */
    commonInitFs();
    sdLog("== __appInit 进入 ==");
    sdLogRc("smInitialize", rcSm);
    sdLogRc("fsInitialize", rcFs);
    sdLogRc("SD 挂载", cloudFs() ? 0 : 1);

    Result rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        rc = setsysGetFirmwareVersion(&fw);
        if (R_SUCCEEDED(rc))
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        setsysExit();
    }
    sdLogRc("setsysInitialize", rc);
    // 不再 fatal。它只是为了在日志里写下固件版本 —— 为了一行版本号而让每次开机都
    // 弹一屏错误不划算，尤其是老一点的 HOS 上这个服务本就可能没有。
    //
    // 同理适用于下面那三个：socket / nifm / ssl 失败都只记日志继续跑（下载用不了，
    // 但模块不炸）。真正没救的只有 fsInitialize 与 cloudFs()：没有 SD 卡什么都做不
    // 了。sysmodule 是 boot2 阶段加载的，一处 fatal 就是一屏错误挡在开机路上。

    sdLogRc("固件版本 (hex)", hosversionGet());

    // curl 要开 TCP/TLS 连接，而 BSD 的 transfer memory 从本进程的堆里分配 ——
    // 不 socketInitialize 的话 socket() 一律失败。缓冲必须调小（SwLink 那边是
    // 同样的原因），否则 tmemCreate 会因内存不足失败。
    SocketInitConfig socketConfig = *socketGetDefaultInitConfig();
    socketConfig.tcp_tx_buf_size = 0x8000;
    socketConfig.tcp_rx_buf_size = 0x8000;
    socketConfig.tcp_tx_buf_max_size = 0x40000;
    socketConfig.tcp_rx_buf_max_size = 0x40000;
    socketConfig.udp_tx_buf_size = 0x2400;
    socketConfig.udp_rx_buf_size = 0x2400;
    socketConfig.sb_efficiency = 2;
    socketConfig.bsd_service_type = BsdServiceType_Auto;
    const Result rcSocket = socketInitialize(&socketConfig);
    sdLogRc("socketInitialize", rcSocket);

    // 取网络配置要用；不 nifmInitialize 的话这几条一律回 kernel InvalidHandle。
    const Result rcNifm = nifmInitialize(NifmServiceType_User);
    sdLogRc("nifmInitialize", rcNifm);

    // https 直链要验证书。ssl 服务按会话计数，1 条足够：下载是串行的。
    const Result rcSsl = sslInitialize(1);
    sdLogRc("sslInitialize", rcSsl);

    // 日志本身也可能出问题（module.log 被删过），所以这三个结果另写一份，
    // 作为「新模块确实跑到了这段代码」的旁证。
    char probe[96];
    snprintf(probe, sizeof(probe), "socket=%08x nifm=%08x ssl=%08x\n", rcSocket,
             rcNifm, rcSsl);
    writeTextFile("/anycloud/init.txt", probe);
}

void __attribute__((weak)) __appExit(void) {
    sslExit();
    nifmExit();
    socketExit();
    if (cloudFs())
        fsFsClose(cloudFs());
    fsExit();
    smExit();
}

// ---------------------------------------------------------------------------
// 轮询
// ---------------------------------------------------------------------------

/// 上一条执行过的命令。app 挂起时发不出 IPC，命令靠内容变化传递，所以同一条
/// 命令要重复下发就得换 token —— 这里按整行比对。
static char g_lastCommand[256];

static void dispatchCommand(char* command) {
    sdLog(command);

    if (strcmp(command, "play") == 0) {
        playerStart(-1);
    } else if (strcmp(command, "resume") == 0) {
        playerSetPaused(false);
    } else if (strcmp(command, "pause") == 0) {
        playerSetPaused(true);
    } else if (strcmp(command, "stop") == 0) {
        playerStop();
    } else if (strcmp(command, "next") == 0) {
        playerSkip(1);
    } else if (strcmp(command, "prev") == 0) {
        playerSkip(-1);
    } else {
        sdLog("未知命令");
    }
}

static void pollPlayerCommand(void) {
    char command[256];
    if (!readTextFile(PLAYER_CMD_PATH, command, sizeof(command)))
        return;
    trimLine(command);
    if (command[0] == '\0' || strcmp(command, g_lastCommand) == 0)
        return;
    strncpy(g_lastCommand, command, sizeof(g_lastCommand) - 1);
    g_lastCommand[sizeof(g_lastCommand) - 1] = '\0';
    dispatchCommand(command);
}

/// CA 包只在缺失时建一个空占位：覆盖写会把 app 拷来的那份 200 KB 真货清成
/// 0 字节，curl 照样读不出来。真内容来自 app 的 romfs。
static void ensureCaCertFile(void) {
    FsFile file;
    if (R_SUCCEEDED(fsFsOpenFile(cloudFs(), CACERT_PATH, FsOpenMode_Read, &file))) {
        s64 size = 0;
        fsFileGetSize(&file, &size);
        fsFileClose(&file);
        if (size > 0)
            return;
    }
    writeTextFile(CACERT_PATH, "");
}

/// DNS 探针。curl 报 COULDNT_RESOLVE_HOST 时，得先分清是 sfdnsres 连不上、
/// socket 没初始化，还是解析本身的问题。
static void logDnsProbe(void) {
    char buf[192];

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    struct addrinfo* result = NULL;
    const int rc = getaddrinfo("ecfun.cc", NULL, &hints, &result);
    snprintf(buf, sizeof(buf), "getaddrinfo=%d result=%s", rc,
             result ? "有" : "空");
    sdLog(buf);
    if (result)
        freeaddrinfo(result);
    sdLogRc("resolver last result", resolverGetLastResult());

    // 直连 sfdnsres 对照一次：服务这一层通不通，与 newlib 那层的解析结果分开看。
    u32 handle = 0;
    u32 hErrno = 0;
    u32 callErrno = 0;
    u32 outSize = 0;
    char buffer[512] = {};
    sdLogRc("sfdnsres GetHostByName",
            sfdnsresGetHostByNameRequest(handle, false, "ecfun.cc", &hErrno,
                                         &callErrno, buffer, sizeof(buffer),
                                         &outSize));
    snprintf(buf, sizeof(buf), "GetHostByName: h_errno=%u size=%u", hErrno,
             outSize);
    sdLog(buf);

    NifmInternetConnectionType connectionType;
    u32 wifiStrength = 0;
    NifmInternetConnectionStatus connectionStatus;
    sdLogRc("nifm 连接状态",
            nifmGetInternetConnectionStatus(&connectionType, &wifiStrength,
                                            &connectionStatus));
}

int main(void) {
    sdLog("======== AnyCloud Pro 启动 ========");
    sdLogRc("固件版本 (hex)", hosversionGet());

    if (!cloudFs()) {
        sdLog("SD 卡挂载失败，后面什么都做不了");
        fatalThrow(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    sdLog("[main] curl 就绪");
    logDnsProbe();
    ensureDirectory(cloudFs(), DOWNLOADS_DIR);
    // 上一趟中断留下的 running 此刻一定是陈旧的 —— 标出来，否则 overlay 会一直
    // 显示一个停在某个百分比上的「下载中」。
    downloadMarkInterrupted();
    // https 直链要验证书，而模块没有自己的 romfs —— 真货是 app 的 ensureModule
    // CaCert() 从 romfs 拷过来的。这里只在缺的时候建个占位，让 curl 至少不报
    // 「文件不存在」；覆盖写会把那份 200 KB 的真货清成 0 字节，所以要先看大小。
    ensureCaCertFile();
    sdLog("[main] 下载目录就绪");
    playerInit();
    sdLog("[main] 播放线程已起");

    // 开机就执行 player.cmd 里的残留命令：重启后接着放上次那一首，是用户预期的
    // 行为，而不是「重启就没了」。
    pollPlayerCommand();

    // 心跳。app 靠「这个文件在不在」判断模块是否已经随开机跑起来 —— 装完到重启
    // 之间那段时间，正是 UI 要区分「已安装待重启」和「运行中」的地方。
    u64 ticks = 0;
    while (true) {
        pollPlayerCommand();
        downloadScan();

        if (++ticks % 5 == 0) {
            char beat[32];
            snprintf(beat, sizeof(beat), "%llu\n", (unsigned long long)ticks);
            writeTextFile(HEARTBEAT_PATH, beat);
        }

        svcSleepThread(1000000000ULL);
    }
}