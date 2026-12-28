// 二分用：只写一行日志然后睡死。用来判断「模块加载不了」还是「重库出事」。
#include <switch.h>

#include "common.h"

#define INNER_HEAP_SIZE 0x400000
size_t nx_inner_heap_size = INNER_HEAP_SIZE;
char nx_inner_heap[INNER_HEAP_SIZE];

void __libnx_initheap(void) {
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    fake_heap_start = nx_inner_heap;
    fake_heap_end = nx_inner_heap + INNER_HEAP_SIZE;
}

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __appInit(void) {
    smInitialize();
    fsInitialize();
    commonInitFs();
}

int main(void) {
    sdLog("======== minimal 启动 ========");
    sdLogRc("SD 挂载", cloudFs() ? 0 : 1);
    while (true) svcSleepThread(1000000000ULL);
    return 0;
}
