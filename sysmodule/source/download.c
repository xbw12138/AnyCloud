//
// download.c — 后台下载。
//
// 用 curl 而不是裸 socket：夸克 / 115 / 百度都要跟随 302，还要断点续传，这些
// 语义自己重写一遍不划算。代价是 sysmodule 得链上 curl 与 mbedtls —— 本机
// /opt/devkitpro 那份 libcurl.a 不带 TLS，所以这个模块只能在容器里编。
//
// 前后台都走这里。任务是在 app 有焦点时创建的，「会不会变后台」取决于用户之后
// 按不按 HOME，事先选不了路径；中途换路径还得对齐两套续传格式。
//
#include "download.h"

#include "common.h"

#include <errno.h>
#include <strings.h>
#include <time.h>

#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>

#define MAX_JOBS 8
#define MAX_ID 64
/// 夸克的直链有一千三百多字节：签名之外还带 x-oss-traffic-limit、
/// response-content-disposition、callback-var 等一大串 query，截断任何一段服务
/// 器都不认。header 那侧的 Cookie 同样很长（一条就几百字节）。
#define MAX_URL 2048
#define MAX_PATH 512
/// 分段最多开几条连接。跟 app 那侧的 preferredConnections() 保持一致。
#define MAX_SLICES 4
/// 比这小就单连接：多开几条的握手与调度开销划不来。
#define SEGMENT_MIN_BYTES (8LL * 1024 * 1024)
/// 传输多久没有新字节就算卡住。Wi-Fi 中途断了、或者 TCP 进了黑洞时，没有这一
/// 条 curl 会一直等下去 —— 而工作线程只有一条，后面排的任务全跟着卡死。
#define STALL_SECONDS 30
#define STALL_BYTES 1024
/// 一次任务最多跑几趟。网络抖一下、CDN 回个 5xx 都属常态，不该让用户手点重试。
#define MAX_ATTEMPTS 3
/// 自动重试之间歇多久。太短的话，一次网络抖动会连着撞三次。
#define RETRY_DELAY_NS (2000000000ULL)

typedef struct {
    char id[MAX_ID];
    char url[MAX_URL];
    char path[MAX_PATH];
    /// 目的地的文件名，只给 Tesla overlay 显示用 —— .state 里只有 id 的话，菜单
    /// 里那一行只能是个数字。
    char name[MAX_PATH];
    /// 原样照发的请求头，每行一条 "header=Key: Value"。夸克 / 115 的直链要靠
    /// cookie 与 referer 才认。
    char headers[1536];
    long token;
    bool claimed;
} Job;

/// 一段字节区间。单连接就是覆盖整个文件的那一段 —— 两条路共用同一个写回调。
typedef struct {
    char path[MAX_PATH];
    long long start;
    long long end;
    /// 已落盘的字节。进度就是各段这个值之和。
    long long have;
    /// true 表示写到 start 指定的偏移，而不是往末尾追加。分段下载走这条路：四条
    /// 连接共用一个 .part，各写自己那一段。
    bool atOffset;
    /// 写回调在 end 处截停了（服务器比 content-range 承诺的多给）。curl 因此报
    /// WRITE_ERROR —— 那不是失败，是到点了。
    bool atTotal;
    /// 整段传输期间一直开着。curl 每个回调（最多 16 KB）都 fopen/fclose 一次的话，
    /// FatFs 要反复做目录查找，而工作线程和 app 抢的是同一张卡。
    FILE* file;
} Segment;

typedef struct {
    const char* cancelPath;
    Segment* segments;
    int segmentCount;
} Progress;

static Job g_jobs[MAX_JOBS];
static int g_jobCount;
static Mutex g_jobsMutex;
static volatile bool g_workerBusy;
static Thread g_workerThread;
static alignas(0x1000) u8 g_workerStack[0x18000];
static bool g_workerStarted;

/// 正在跑的那一项，供 downloadScan 刷进度用。
static char g_activeId[MAX_ID];
static char g_activeName[MAX_PATH];
static volatile long long g_activeReceived;
static volatile long long g_activeTotal;
/// 任一写回调看到 .cancel 就置起来，所有在跑的连接一起收摊。
static volatile bool g_cancelRequested;
/// 最后一条连接报的 curl 码。runJob 靠它区分「连接层面的中断」与「服务器拒绝」：
/// 前者对用户是「被打断」（interrupted，可重试、overlay 照列），后者才是失败。
static volatile CURLcode g_lastCurlCode;
/// 诊断日志只打一次，免得每秒往 module.log 里追加同一行。
static bool g_scanLogged;
static bool g_stateLogged;

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

/// 往 buf 后面追加后缀，buf 容量不够就截断。
static void appendSuffix(char* buf, size_t cap, const char* suffix) {
    strncat(buf, suffix, cap - strlen(buf) - 1);
}

/// app 传下来的路径带的是 stdio 的挂载名前缀（sdmc:/downloads/x.zip），而
/// fsFs* 认的是相对 SD 卡根的路径（/downloads/x.zip）。前缀不剥掉，
/// fsFsRenameFile 会去找一个叫 "sdmc:" 的目录，ensureDirectory 也建不出来 ——
/// 真机上报 0x002eea02，下载明明成功了却落在 error。
static void modulePath(char* out, size_t cap, const char* path) {
    const char* source = path;
    if (strncmp(source, "sdmc:", 5) == 0)
        source += 5;

    size_t offset = 0;
    // fsFs* 的路径以 SD 卡根开头；剥掉前缀后是相对路径就补一个 '/'。
    if (source[0] != '\0' && source[0] != '/') {
        if (cap < 2) {
            out[0] = '\0';
            return;
        }
        out[0] = '/';
        offset = 1;
    }

    size_t length = strlen(source);
    if (length > cap - offset - 1)
        length = cap - offset - 1;
    memcpy(out + offset, source, length);
    out[offset + length] = '\0';
}

/// 取一行里 key 的值。findValue 给的是「从 = 后一直到文本尾」的指针，直接
/// snprintf("%s") 会把后面几行连换行一起拷进去 —— curl 拿到带换行的 URL 就报
/// CURLE_URL_MALFORMAT。这里截到行尾。
static void copyLineValue(const char* value, char* out, size_t cap) {
    const char* end = value;
    while (*end != '\0' && *end != '\n' && *end != '\r')
        end++;
    size_t length = (size_t)(end - value);
    if (length >= cap)
        length = cap - 1;
    memcpy(out, value, length);
    out[length] = '\0';
}

/// 取路径的最后一段。app 传下来的路径带着 sdmc: 前缀，但前缀在最前面，
/// strrchr('/') 找到的还是同一个名字。
static void baseName(char* out, size_t cap, const char* path) {
    const char* slash = strrchr(path, '/');
    const char* name = slash != NULL ? slash + 1 : path;
    size_t length = strlen(name);
    if (length >= cap)
        length = cap - 1;
    memcpy(out, name, length);
    out[length] = '\0';
}

static void writeJobState(const char* id, const char* name, const char* state,
                          long long received, long long total,
                          const char* error) {
    if (id[0] == '\0')
        return;

    char buf[MAX_PATH + 384];
    if (error && error[0] != '\0')
        snprintf(buf, sizeof(buf),
                 "name=%s\nstate=%s\nreceived=%lld\ntotal=%lld\nerror=%s\n",
                 name, state, received, total, error);
    else
        snprintf(buf, sizeof(buf), "name=%s\nstate=%s\nreceived=%lld\ntotal=%lld\n",
                 name, state, received, total);

    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), DOWNLOADS_DIR "/%s.state", id);

    // stdio 而不是 writeTextFile：进度是由主线程在下载进行中写的，而 writeTextFile
    // 用的那份 fsFs 句柄工作线程也在用 —— 两份并发时「新建文件」这条路失败，
    // 72.state 一个字节都没落下去，app 因此一直读不到进度（目录里现存的 .state
    // 全是工作线程写的终态，主线程写的一个都没有）。.part 就是用 fopen 写成的。
    FILE* file = fopen(path, "wb");
    if (!file) {
        if (!g_stateLogged) {
            g_stateLogged = true;
            char detail[MAX_PATH + 128];
            snprintf(detail, sizeof(detail), "fopen(%s) 失败 errno=%d", path, errno);
            sdLog(detail);
        }
        return;
    }
    fwrite(buf, 1, strlen(buf), file);
    fclose(file);
}

// ---------------------------------------------------------------------------
// curl 选项与回调
// ---------------------------------------------------------------------------

/// 模块没有自己的 romfs，CA 包只能读卡上那一份 —— 而模块开机时它可能还没被 app
/// 拷出来（app 那侧的 ensureModuleCaCert() 才是真货的来源）。所以要检查的是
/// 「存在且非空」，不是「存在」：0 字节的占位一样会让 curl 报
/// CURLE_SSL_CACERT_BADFILE。
static void applyCaCert(CURL* curl) {
    FsFile caFile;
    if (R_SUCCEEDED(fsFsOpenFile(workerFs(), CACERT_PATH, FsOpenMode_Read,
                                 &caFile))) {
        s64 caSize = 0;
        fsFileGetSize(&caFile, &caSize);
        fsFileClose(&caFile);
        if (caSize > 0)
            curl_easy_setopt(curl, CURLOPT_CAINFO, CACERT_PATH);
    }
}

/// 请求头逐条拆开传给 curl：夸克 / 115 的直链要靠 cookie 与 referer 才认。
/// 返回建好的链表，调用方负责 curl_slist_free_all —— curl_easy_cleanup 不会替
/// 你释放它。
static struct curl_slist* buildHeaderList(const Job* job) {
    struct curl_slist* headerList = NULL;
    for (const char* line = job->headers; *line != '\0';) {
        const char* newline = strchr(line, '\n');
        size_t length = newline ? (size_t)(newline - line) : strlen(line);
        if (length > 0) {
            // 一条 Cookie 就有几百字节，截断服务器就不认。工作线程栈有
            // 0x18000，放得下。
            char header[1024];
            if (length >= sizeof(header))
                length = sizeof(header) - 1;
            memcpy(header, line, length);
            header[length] = '\0';
            headerList = curl_slist_append(headerList, header);
        }
        line = newline ? newline + 1 : NULL;
    }
    return headerList;
}

/// 每条连接共用的那几项。返回 header 链，调用方负责释放。
static struct curl_slist* applyCommonOptions(CURL* curl, const Job* job) {
    curl_easy_setopt(curl, CURLOPT_URL, job->url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "AnyCloud");
    // 没有超时的话，一次连不上的 TCP 会把工作线程永远挂在这儿 —— 而它挂着的时候
    // downloadScan 直接返回，后面的任务一个都排不上。
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    // 建连成功不等于能传完。Wi-Fi 中途断了、或者 TCP 进了黑洞时，没有低速超时
    // curl 会一直等下去 —— 那正是「进度停住又不报错」的来源。
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, STALL_BYTES);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, STALL_SECONDS);
    applyCaCert(curl);

    struct curl_slist* headerList = buildHeaderList(job);
    if (headerList)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headerList);
    return headerList;
}

/// 单次写入的上限。
///
/// 这里是 stdio 的 fwrite，不是 fsFileWrite —— 后者对大 count 会直接失败（真机
/// 上报 0x00307202，写到 16163 字节就断），所以切开写；任一段失败就整次失败，
/// 半截的内容对续传没有意义。
///
/// 4 KB 是当初照着 fsFileWrite 的毛病选的，对 fwrite 来说太碎：每 4 KB 一次
/// 系统调用、一次 FAT 记账，卡一直忙，app 的 UI 线程排在后面等同一张卡 ——
/// 「下载中切前后台就卡住、下载完就恢复」就是这个。64 KB 让卡拿到成段的顺序
/// 写， syscall 次数少一个数量级。
#define WRITE_CHUNK 65536

static size_t segmentWrite(void* data, size_t size, size_t nmemb, void* userdata) {
    Segment* segment = (Segment*)userdata;
    const unsigned char* bytes = (const unsigned char*)data;
    size_t remaining = size * nmemb;
    size_t written = 0;

    // 句柄开着就不重开。
    if (segment->file == NULL) {
        // stdio 而不是 fsFs*：curl 读 CA 包走的也是 fopen，而 sdmc: 已经挂上了。
        // fsFileWrite 在这里从 offset 0 起就失败（0x00307202），而同一套 fsFs* 写
        // module.log 一直正常 —— 差别只在文件已经存在时的打开语义。
        segment->file = fopen(segment->path, segment->atOffset ? "r+b" : "ab");
        if (segment->file == NULL) {
            char detail[MAX_PATH + 32];
            snprintf(detail, sizeof(detail), "fopen(%s) 失败 errno=%d",
                     segment->path, errno);
            sdLog(detail);
            return 0;
        }
        // 放大 stdio 缓冲。curl 每个写回调（≤16 KB）都会走这里，不设缓冲就等于
        // 每 16 KB 碰一次 FatFs —— 238 MB 要碰一万多次。攒够了再落盘，次数少一个
        // 数量级，而模块与 app（以及 home）争的是同一张卡。
        //
        // 256 KB 而不是 64 KB：四条流交错写，卡看到的是四路换头的写。缓冲越大，
        // 每一路落盘的块就越大、换头就越少 —— 「下载中按 HOME 连 home 的光标都
        // 不动」要的就是这个。四条流共 1 MB，模块的堆有 4 MB，装得下。
        setvbuf(segment->file, NULL, _IOFBF, 256 * 1024);
    }

    // 分段下载：每条连接写之前都跳到自己那段的当前位置。
    //
    // 四个句柄开在同一个文件上是不行的 —— FatFs 对第二个 fopen 直接回 EIO
    // （errno=5），于是四条连接里只有第一条写成功，其余三条 curl=23 WRITE_ERROR、
    // 一个字节没落盘，而 .ranges 把四段都记成「已完成」，下一趟当场收工，文件只
    // 有三分之一。curl_multi 是单线程的，共用一个句柄 + 每次写前 fseek 才是对的。
    if (segment->atOffset &&
        fseek(segment->file, (long)(segment->start + segment->have),
              SEEK_SET) != 0) {
        sdLog("fseek 分段失败");
        fclose(segment->file);
        segment->file = NULL;
        return 0;
    }

    while (remaining > 0) {
        // 服务器比 content-range 承诺的多给就截掉。不截的话 .part 会比 total
        // 长 —— 真机上见过 232 MB 的 .part 对着 153 MB 的 total：进度条早就满
        // 了，字节还在涨。截停之后 curl 报 WRITE_ERROR，调用方靠 atTotal 认出
        // 这是「到点了」而不是失败。
        size_t allowed = remaining;
        if (segment->end >= 0) {
            const long long room =
                segment->end + 1 - segment->have - (long long)written;
            if (room <= 0) {
                segment->atTotal = true;
                break;
            }
            if ((long long)allowed > room)
                allowed = (size_t)room;
        }
        const size_t count = allowed > WRITE_CHUNK ? WRITE_CHUNK : allowed;
        if (fwrite(bytes, 1, count, segment->file) != count) {
            sdLog("fwrite 分段失败");
            fclose(segment->file);
            segment->file = NULL;
            return written;
        }
        bytes += count;
        remaining -= count;
        written += count;
    }
    segment->have += (long long)written;
    return written;
}

/// 收掉写回调开着的那个句柄。传输结束、失败、提前 continue 三条路都得走到。
static void closeSegmentFile(Segment* segment) {
    if (segment->file != NULL) {
        fclose(segment->file);
        segment->file = NULL;
    }
}

// ---------------------------------------------------------------------------
// 续传记录（.ranges）
// ---------------------------------------------------------------------------

// 偏移写没有分片文件天然带着的「这段下完了」这个事实，得自己记下来 —— 学
// aria2 的 .aria2 控制文件：旁边放一份 <id>.ranges，逐行记已完成区间的
// "start end"。没有它，重下就只能从头来；有了它，断在哪接哪。
//
// 记的是「已完成」而不是「已写了多少」：中途断电时最后那几 KB 可能只写了一半，
// 而长度对得上就说明那一段是完整的。

/// 把 ranges 写成一行行 "start end"。
static void writeRanges(const char* id, const Segment* segments, int count) {
    char buf[MAX_SLICES * 48];
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        int written = snprintf(buf + used, sizeof(buf) - used, "%lld %lld\n",
                               segments[i].start, segments[i].end);
        if (written < 0 || (size_t)written >= sizeof(buf) - used)
            break;
        used += (size_t)written;
    }

    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), DOWNLOADS_DIR "/%s", id);
    appendSuffix(path, sizeof(path), ".ranges");
    FILE* file = fopen(path, "wb");
    if (file == NULL)
        return;
    fwrite(buf, 1, used, file);
    fclose(file);
}

/// 读回 ranges。返回记下几条，segments 由调用方填。
static int readRanges(const char* id, Segment* segments, int cap) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), DOWNLOADS_DIR "/%s", id);
    appendSuffix(path, sizeof(path), ".ranges");

    char text[512];
    FILE* file = fopen(path, "rb");
    if (file == NULL)
        return 0;
    size_t read = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[read] = '\0';

    int count = 0;
    for (char* line = text; line != NULL && *line != '\0' && count < cap;) {
        char* newline = strchr(line, '\n');
        if (newline != NULL)
            *newline = '\0';
        long long start = 0;
        long long end = 0;
        if (sscanf(line, "%lld %lld", &start, &end) == 2) {
            segments[count].start = start;
            segments[count].end = end;
            count++;
        }
        line = newline != NULL ? newline + 1 : NULL;
    }
    return count;
}

/// 抹掉一份 ranges。下完了就抹掉 —— 留着的话下一份同名任务会被它误导。
static void dropRanges(const char* id) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), DOWNLOADS_DIR "/%s", id);
    appendSuffix(path, sizeof(path), ".ranges");
    fsFsDeleteFile(workerFs(), path);
}

static size_t discardWrite(void* data, size_t size, size_t nmemb, void* userdata) {
    (void)data;
    (void)userdata;
    return size * nmemb;
}

typedef struct {
    long long total;
    /// 200 响应没有 content-range，只有 content-length —— 探测拿不到总数的时候
    /// 靠它兜底。
    long long length;
} HeaderSink;

static size_t headerCallback(char* buffer, size_t size, size_t nmemb,
                             void* userdata) {
    HeaderSink* sink = (HeaderSink*)userdata;
    size_t length = size * nmemb;
    // "Content-Range: bytes 0-0/123456"。总数只在这个头里 ——
    // CURLINFO_CONTENT_LENGTH_DOWNLOAD 拿到的是这一小段的长度，不是整份文件的。
    if (length > 16 && strncasecmp(buffer, "content-range:", 14) == 0) {
        const char* slash = strchr(buffer, '/');
        if (slash)
            sink->total = strtoll(slash + 1, NULL, 10);
    } else if (length > 15 &&
               strncasecmp(buffer, "content-length:", 15) == 0) {
        const char* colon = strchr(buffer, ':');
        if (colon)
            sink->length = strtoll(colon + 1, NULL, 10);
    }
    return length;
}

static int progressCallback(void* userdata, curl_off_t total, curl_off_t now,
                            curl_off_t, curl_off_t) {
    Progress* progress = (Progress*)userdata;
    (void)now;

    // 进度立刻同步给 downloadScan：它每秒把这些值刷进 .state 供 app 读。只在
    // curl_easy_perform 返回之后才赋值的话，整场传输期间 app 读到的 received 一
    // 直是 0 —— 进度条纹丝不动，跑完才跳到 100%。
    long long sum = 0;
    for (int i = 0; i < progress->segmentCount; i++)
        sum += progress->segments[i].have;
    g_activeReceived = sum;

    // 单连接时 curl 给的 total 是「这一趟要传的字节数」—— 续传时那就是
    // 「原大小减去已下载的」，不是整份文件。只在还没有总数的时候拿它兜底；
    // 已经有总数的（探测或上一趟记下的）不许被它覆盖，否则展示出来的总大小
    // 每续传一次就小一圈。
    if (progress->segmentCount == 1 && total > 0 && g_activeTotal <= 0)
        g_activeTotal = (long long)total;

    // 非零即中止整条连接：app 写了 .cancel 就停。
    FsDirEntryType type;
    if (R_SUCCEEDED(fsFsGetEntryType(workerFs(), progress->cancelPath, &type))) {
        g_cancelRequested = true;
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 探测与下载
// ---------------------------------------------------------------------------

/// 几路并发下载。
///
/// 4 路快（夸克实测 1.5 MB/s 上下），但四路交错写共用一个句柄、各自 fseek 换头，
/// SD 卡被占死 —— home 上台时连光标都不动，下载完才恢复（真机复现过多次）。
/// 1 路是一路顺序写，卡友好得多；代价是峰值速度。
///
/// 这是个**取舍开关**，不是性能常数：哪天换了卡、或者 home 冻变得可以接受，把它
/// 调回 MAX_SLICES，fetchSegmented 与 .ranges 那一整套都还在。
#define DOWNLOAD_CONNECTIONS 1

static int preferredConnections(const char* url) {
    (void)url;
    return DOWNLOAD_CONNECTIONS;
}

/// 问服务器要总长，顺便知道它认不认 Range。回 206 就从 Content-Range 里读总数；
/// 回 200 或者压根没有这个头，就只能单连接从头下。
static long long probeTotal(const Job* job) {
    CURL* curl = curl_easy_init();
    if (!curl)
        return 0;

    HeaderSink headerSink = {0};
    struct curl_slist* headerList = applyCommonOptions(curl, job);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardWrite);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &headerSink);

    CURLcode code = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headerList);
    curl_easy_cleanup(curl);

    if (code != CURLE_OK)
        return 0;
    if (httpCode == 206 && headerSink.total > 0)
        return headerSink.total;
    // 服务器不理 Range 时回 200，总数只在 content-length 里。拿不到就返回 0 ——
    // 但 0 不是「没有总数」而是「不知道」：写回调靠 end < 0 表示不知道，别拿 0
    // 当终点，否则整条流当场被截停（真机上 curl=56、一个字节没写就是这么来的）。
    if (headerSink.length > 0)
        return headerSink.length;
    return 0;
}

/// 上一趟写进 .state 的总数。探测失败（解锁后 Wi-Fi 没回来）时用它兜底：
/// total 不归零，overlay 和传输页就不会突然变成 0 B。
static long long rememberedTotal(const char* id) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), DOWNLOADS_DIR "/%s.state", id);
    char buf[256];
    FILE* file = fopen(path, "rb");
    if (!file)
        return 0;
    size_t read = fread(buf, 1, sizeof(buf) - 1, file);
    fclose(file);
    buf[read] = '\0';
    const char* at = strstr(buf, "total=");
    if (!at)
        return 0;
    return strtoll(at + 6, NULL, 10);
}

/// 下一单项（单连接）。返回 true 表示 partPath 里是完整内容。
///
/// 两趟是必要的：服务器不理 Range 时会回 200 把整份重发一遍，接在旧内容后面就
/// 重了。第一趟发现是 200 就清掉 part 重下，第二趟不再带 Range。
static bool fetchSingle(const Job* job, const char* partPath, long long total,
                        long* outHttpCode, bool* outAborted) {
    const time_t startedAt = time(NULL);
    for (int attempt = 0; attempt < 2; attempt++) {
        CURL* curl = curl_easy_init();
        if (!curl) {
            sdLog("curl_easy_init 失败");
            return false;
        }

        // 先读长度再决定删不删：有内容的留着就是续传点，0 字节的残留没有价值，
        // 删掉免得打开它却写不进去（真机上报 0x00307202）。早先的版本是先删再读
        // 长度，于是 existing 恒为 0，下面那条 Range 分支和「200 就重来」的第二
        // 趟全是死代码 —— 下到 90% 失败后重试从头来。
        s64 existing = 0;
        FsDirEntryType existingType;
        if (R_SUCCEEDED(fsFsGetEntryType(workerFs(), partPath, &existingType))) {
            FsFile probe;
            if (R_SUCCEEDED(fsFsOpenFile(workerFs(), partPath, FsOpenMode_Read,
                                         &probe))) {
                fsFileGetSize(&probe, &existing);
                fsFileClose(&probe);
            }
            if (existing <= 0)
                fsFsDeleteFile(workerFs(), partPath);
        }

        // 上一趟多给留下的半成品可能比 total 还长：多出来的字节没有归属，截掉。
        // 不截的话 Range 的起点落在文件尾之后，服务器只能回 200 把整份重发一遍
        // —— 「重试之后又从头下一份原大小、而不是接着半截走」就是这么来的。
        if (existing > total && total > 0) {
            FsFile shrink;
            if (R_SUCCEEDED(fsFsOpenFile(workerFs(), partPath, FsOpenMode_Read,
                                         &shrink))) {
                fsFileSetSize(&shrink, total);
                fsFileClose(&shrink);
            }
            existing = total;
        }

        Segment segment;
        snprintf(segment.path, sizeof(segment.path), "%s", partPath);
        segment.start = 0;
        // end 是「这份文件该有多大」，不是「已经有多少」：续传时服务器从
        // existing 接着发，写回调靠 end 截停它多给的那一截，否则 .part 会比
        // total 长，进度早就 100% 了还在涨。total 未知（探测失败）时 end = -1，
        // 写回调不截 —— 拿 existing 当终点会把整条流当场截停。
        segment.end = total > 0 ? total - 1 : -1;
        segment.have = existing > 0 ? existing : 0;
        segment.atOffset = false;
        segment.atTotal = false;
        segment.file = NULL;

        char cancelPath[MAX_PATH + 64];
        snprintf(cancelPath, sizeof(cancelPath), DOWNLOADS_DIR "/%s", job->id);
        appendSuffix(cancelPath, sizeof(cancelPath), ".cancel");
        Progress progress = {cancelPath, &segment, 1};

        char range[64];
        if (existing > 0 && attempt == 0) {
            // 上界一起给：服务器理 Range 的话就不会多给一截。
            if (total > 0)
                snprintf(range, sizeof(range), "%lld-%lld",
                         (long long)existing, total - 1);
            else
                snprintf(range, sizeof(range), "%lld-", (long long)existing);
        }

        struct curl_slist* headerList = applyCommonOptions(curl, job);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, segmentWrite);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &segment);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
        if (existing > 0 && attempt == 0)
            curl_easy_setopt(curl, CURLOPT_RANGE, range);

        // 解锁之后 Wi-Fi 还没关联回来：curl 报 COULDNT_CONNECT。外层两次机会
        // 隔两秒太急 —— 这里多等几轮，网络回来之后它自己就能接着走。
        CURLcode code;
        for (int connectRetry = 0;; connectRetry++) {
            code = curl_easy_perform(curl);
            if (code != CURLE_COULDNT_CONNECT || connectRetry >= 4)
                break;
            svcSleepThread(3000000000ULL);
        }
        g_lastCurlCode = code;
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_slist_free_all(headerList);
        curl_easy_cleanup(curl);
        // 下面四条返回路径都得先把句柄收掉 —— 写回调开着的就是它。
        closeSegmentFile(&segment);

        *outHttpCode = httpCode;

        // 无条件记一行：curl 码、http 码、写进去多少字节。四条失败路径各写各的
        // 明细，但「走到了哪条」这件事本身也得留痕 —— 真机上出现过 state 写着
        // error 而日志里一条明细都没有的情况。
        {
            double elapsed = (double)(time(NULL) - startedAt);
            if (elapsed < 0.0)
                elapsed = 0.0;
            char summary[192];
            snprintf(summary, sizeof(summary),
                     "curl=%d http=%ld 已写=%lld 耗时=%.0fs 速度=%.2f MB/s",
                     (int)code, httpCode, segment.have, elapsed,
                     elapsed > 0.0 ? (double)segment.have / elapsed / 1048576.0
                                   : 0.0);
            sdLog(summary);
        }

        if (code != CURLE_OK &&
            // 写回调在 end 处截停 → curl 报 WRITE_ERROR。那是「到点了」，不是失败。
            !(code == CURLE_WRITE_ERROR && segment.atTotal)) {
            // 模块没有控制台，curl 的失败原因只能落在日志里。带上 http 码与
            // URL：真机上那两次失败都是「夸克直链 + 服务器返回失败」，看不出是
            // 403（签名 / cookie）还是 404（链接过期）。
            char detail[MAX_URL + 64];
            snprintf(detail, sizeof(detail), "curl=%d http=%ld url=%s",
                     (int)code, httpCode, job->url);
            sdLog(detail);
            // 进度回调返回 1 中止传输时 curl 报的是 ABORTED_BY_CALLBACK，这不是
            // 失败，是用户点了取消。
            *outAborted = (code == CURLE_ABORTED_BY_CALLBACK);
            return false;
        }
        if (httpCode >= 400) {
            char detail[MAX_URL + 64];
            snprintf(detail, sizeof(detail), "http=%ld url=%s", httpCode,
                     job->url);
            sdLog(detail);
            return false;
        }
        // 200 而不是 206：整份重发了，清掉重来。
        if (existing > 0 && httpCode == 200 && attempt == 0) {
            fsFsDeleteFile(workerFs(), partPath);
            continue;
        }
        return true;
    }
    // 两趟都没成：服务器两次都不理 Range，或者每次都回 200。这不是失败到需要
    // 文案的程度，但日志里得留一条，否则「error 却没有任何细节」无从解释。
    sdLog("两趟都没拿到完整内容");
    return false;
}

/// 分段下载：N 条连接同时拉同一条直链的不同字节区间，夸克 / 百度这类 CDN 上能
/// 明显快过单连接。
///
/// svcGetSystemTick() 的频率。libnx 的头文件没写，而「每秒多少轮」要靠它换算。
/// 拿一次真正的 1 秒 sleep 校准，之后一直用这个值 —— 每次开机只校准一次。
static u64 systemTicksPerSecond(void) {
    static u64 cached;
    if (cached != 0)
        return cached;
    const u64 before = svcGetSystemTick();
    svcSleepThread(1000000000ULL);
    cached = svcGetSystemTick() - before;
    return cached != 0 ? cached : 1;
}

/// 用的是 curl_multi 而不是 N 个线程 —— 几条连接在同一个线程里交错跑，不需要
/// 各自的线程栈，也就绕开了 libnx 的 pthread_detach 是 stub 那个坑（app 那侧为
/// 它崩过一次）。
static bool fetchSegmented(const Job* job, const char* partPath, long long total,
                           int connections, bool* outAborted) {
    // 记下开始时刻，收尾时算出速度。「慢不慢」不该靠肉眼盯进度条 —— 而 .part 是
    // 预先按总长建出来的，它的大小恒等于 total，从文件大小看不出进度。
    const time_t startedAt = time(NULL);

    // 区间按总长均分，最后一段吃掉除不尽的余数。
    Segment segments[MAX_SLICES];
    for (int i = 0; i < connections; i++) {
        long long length = total / connections;
        long long start = (long long)i * length;
        long long end = (i + 1 == connections) ? total - 1 : start + length - 1;

        segments[i].start = start;
        segments[i].end = end;
        segments[i].have = 0;
        segments[i].atTotal = false;
        segments[i].atOffset = true;
        segments[i].file = NULL;
        snprintf(segments[i].path, sizeof(segments[i].path), "%s", partPath);
    }

    // .part 先按总长建出来，四条连接各写自己那一段的偏移。不再「先写 N 个分片
    // 文件、最后再拼一遍」—— 拼接对 238 MB 的文件是两整遍全量 IO，全压在工作
    // 线程里；真机上表现是进度走到 100% 之后卡住十几秒，按键和 HOME 都没反应。
    //
    // 偏移写没有分片文件天然带着的续传，所以照 aria2 的做法在旁边记一份
    // <id>.ranges：逐行记已完成的区间，重下时只补缺的。
    s64 existingSize = -1;
    FsDirEntryType partType;
    if (R_SUCCEEDED(fsFsGetEntryType(workerFs(), partPath, &partType))) {
        FsFile probe;
        if (R_SUCCEEDED(fsFsOpenFile(workerFs(), partPath, FsOpenMode_Read,
                                     &probe))) {
            fsFileGetSize(&probe, &existingSize);
            fsFileClose(&probe);
        }
    }

    int remembered = readRanges(job->id, segments, connections);
    if (remembered == connections && existingSize == total) {
        // ranges 说全下完了，.part 的长度也对得上 —— 上一趟的成品，不必再下。
        g_activeTotal = total;
        g_activeReceived = total;
        return true;
    }

    // ranges 与 .part 对不上（换了条直链、或者中途断在写一半），两份都作废，
    // 从头来比接着一个对不上的位置更安全。
    if (remembered != 0 || existingSize >= 0) {
        dropRanges(job->id);
        if (existingSize >= 0)
            fsFsDeleteFile(workerFs(), partPath);
        remembered = 0;
    }

    if (R_FAILED(fsFsCreateFile(workerFs(), partPath, total, 0))) {
        sdLog("建 .part 失败");
        return false;
    }

    // 四条连接共用这一个句柄，每条写之前 fseek 到自己那段的当前位置。FatFs 不认
    // 同一个文件上的多个写句柄（第二个 fopen 直接 EIO），所以只能共用。
    FILE* partFile = fopen(partPath, "r+b");
    if (partFile == NULL) {
        char detail[MAX_PATH + 32];
        snprintf(detail, sizeof(detail), "fopen(%s) 失败 errno=%d", partPath,
                 errno);
        sdLog(detail);
        return false;
    }

    // ranges 记下来的那些段已经落盘了，把 have 填回去 —— 进度条从一开始就是对的，
    // 而且下面的循环会跳过它们。
    long long carried = 0;
    for (int i = 0; i < remembered; i++) {
        segments[i].have = segments[i].end - segments[i].start + 1;
        carried += segments[i].have;
    }
    if (carried > 0) {
        char detail[96];
        snprintf(detail, sizeof(detail), "续传：%d 段已在卡上，共 %lld 字节",
                 remembered, carried);
        sdLog(detail);
    }

    char cancelPath[MAX_PATH + 64];
    snprintf(cancelPath, sizeof(cancelPath), DOWNLOADS_DIR "/%s", job->id);
    appendSuffix(cancelPath, sizeof(cancelPath), ".cancel");
    Progress progress = {cancelPath, segments, connections};

    CURLM* multi = curl_multi_init();
    if (!multi) {
        sdLog("curl_multi_init 失败");
        return false;
    }

    int pending = 0;
    // curl_easy_cleanup 不会释放 CURLOPT_HTTPHEADER 那串，得自己收。
    struct curl_slist* headerLists[MAX_SLICES] = {0};
    int headerCount = 0;
    for (int i = 0; i < connections; i++) {
        if (segments[i].have == segments[i].end - segments[i].start + 1)
            continue;
        CURL* curl = curl_easy_init();
        if (!curl)
            continue;
        char range[64];
        snprintf(range, sizeof(range), "%lld-%lld", segments[i].start,
                 segments[i].end);
        // 每条连接都得走一遍公共选项。早先为了省一次 header 链的构造，只给第一
        // 条调了 applyCommonOptions，后面几条就只剩 CURLOPT_HTTPHEADER ——
        // CURLOPT_URL 也没设上去，curl 立刻报 CURLE_URL_MALFORMAT（curl=3）。
        // 表现是「四段永远只成一段，而且成的总是第一条」：换一趟下载，成功的那
        // 条就变成新加进来的第一条。
        struct curl_slist* headerList = applyCommonOptions(curl, job);
        if (headerList)
            headerLists[headerCount++] = headerList;
        curl_easy_setopt(curl, CURLOPT_RANGE, range);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, segmentWrite);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &segments[i]);
        // 四条连接共用 partFile —— FatFs 不认同一个文件上的多个写句柄。
        segments[i].file = partFile;
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progressCallback);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
        // 回填结果时要能认出是哪一段 —— CURLINFO_PRIVATE 是唯一的办法。
        curl_easy_setopt(curl, CURLOPT_PRIVATE, &segments[i]);
        if (curl_multi_add_handle(multi, curl) != CURLM_OK) {
            char detail[64];
            snprintf(detail, sizeof(detail), "curl_multi_add_handle 失败");
            sdLog(detail);
            curl_easy_cleanup(curl);
            continue;
        }
        pending++;
    }

    int running = 0;
    // 退出条件不能只看 running。真机上出现过它在只剩一条没跑完时就报 0，循环提
    // 前出去 —— 四段的文件每趟只完成一段，重试三次刚好差一段。攒够几轮空转才
    // 认输，顺带保证不会真的死循环。
    int idleRounds = 0;
    // 这一圈的轮数。循环不让路（见下面 curl_multi_wait 那段注释），有数据可读时
    // curl_multi_wait 立刻返回，于是它会一直转 —— 占满一颗核。「下载时 CPU
    // 100%」到底是不是它，只能数出来：把轮数和耗时都记下来，一除就是每秒轮数。
    // 几千轮/秒 = 它在空转；几百轮/秒 = wait 确实在睡，元凶在别处。
    unsigned long loopRounds = 0;
    u64 loopStartTick = svcGetSystemTick();
    while (pending > 0) {
        loopRounds++;
        CURLMcode mc = curl_multi_perform(multi, &running);
        // CURLM_CALL_MULTI_PERFORM 的意思是「立刻再调一次」，不是错误。当成错误
        // break 的话，这个循环一趟就出去了。
        if (mc != CURLM_OK && mc != CURLM_CALL_MULTI_PERFORM) {
            char detail[64];
            snprintf(detail, sizeof(detail), "curl_multi_perform=%d", (int)mc);
            sdLog(detail);
            break;
        }

        int queued = 0;
        CURLMsg* message;
        while ((message = curl_multi_info_read(multi, &queued)) != NULL) {
            if (message->msg != CURLMSG_DONE)
                continue;
            pending--;
            g_lastCurlCode = message->data.result;

            // 逐条记结果。真机上出现过「四段只成一段、每次重试只多成一段」，而
            // 汇总行只有一句「分段 4 条 已写=…」，看不出是哪条连接、为什么停。
            char* privateData = NULL;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE,
                              &privateData);
            Segment* segment = (Segment*)privateData;
            long segmentHttp = 0;
            curl_easy_getinfo(message->easy_handle, CURLINFO_RESPONSE_CODE,
                              &segmentHttp);
            char detail[128];
            snprintf(detail, sizeof(detail),
                     "分段 %lld-%lld curl=%d http=%ld 已写=%lld",
                     segment != NULL ? segment->start : -1,
                     segment != NULL ? segment->end : -1,
                     (int)message->data.result, segmentHttp,
                     segment != NULL ? segment->have : 0);
            sdLog(detail);

            curl_multi_remove_handle(multi, message->easy_handle);
            curl_easy_cleanup(message->easy_handle);
        }

        if (running == 0) {
            // 没有可读写的内容就别空转 CPU，但也不能立刻认输 —— running 报 0 而
            // pending 还有剩，可能只是这一瞬间四条连接都在等数据。
            if (++idleRounds >= 10)
                break;
            svcSleepThread(20000000ULL);
            continue;
        }
        idleRounds = 0;

        int numFds = 0;
        // 没有可读写的内容就歇 20 ms。纯轮询会把 CPU 占满。
        //
        // 这里原先还有一句让路的 sleep。有数据可读时 curl_multi_wait 会立刻返
        // 回，于是下载进行中这个循环是一条不肯让路的忙碌循环 —— 真机上表现为
        // 「下载过程中 anycloud 很卡」。量过两回：1 ms 封顶在每秒一千轮、速度
        // 掉到 0.71 MB/s；200 µs 好一些但照样卡。取舍定下来了：**要速度，不要
        // 不卡**，所以这句不要了。哪天真在意那个卡，再放回来。
        curl_multi_wait(multi, NULL, 0, 20, &numFds);
    }
    curl_multi_cleanup(multi);
    for (int i = 0; i < headerCount; i++)
        curl_slist_free_all(headerLists[i]);

    // 这条循环转了多少圈。循环不让路（见上面 curl_multi_wait 那段注释），有数据
    // 可读时 wait 立刻返回，于是它会一直转、占满一颗核。「下载时 CPU 100%」是不是
    // 它，数出来才知道：几千轮/秒 = 它在空转；几百轮/秒 = wait 确实在睡，元凶在
    // 别处。
    const u64 elapsedTicks = svcGetSystemTick() - loopStartTick;
    const u64 perSecond = systemTicksPerSecond();
    char loopDetail[160];
    snprintf(loopDetail, sizeof(loopDetail),
             "multi 循环 %lu 轮 / %.2f 秒 = %.0f 轮/秒", loopRounds,
             (double)elapsedTicks / (double)perSecond,
             (double)loopRounds * (double)perSecond /
                 (double)(elapsedTicks != 0 ? elapsedTicks : 1));
    sdLog(loopDetail);

    fclose(partFile);

    // 有一段的字节数不对就是没下完 —— 服务器可能给了个短响应，也可能中途断了。
    long long received = 0;
    bool complete = true;
    for (int i = 0; i < connections; i++) {
        received += segments[i].have;
        if (segments[i].have != segments[i].end - segments[i].start + 1)
            complete = false;
    }
    g_activeTotal = total;
    g_activeReceived = received;

    {
        double elapsed = (double)(time(NULL) - startedAt);
        if (elapsed < 0.0)
            elapsed = 0.0;
        char summary[192];
        snprintf(summary, sizeof(summary),
                 "分段 %d 条 已写=%lld/%lld 耗时=%.0fs 速度=%.2f MB/s", connections,
                 received, total, elapsed,
                 elapsed > 0.0 ? (double)received / elapsed / 1048576.0 : 0.0);
        sdLog(summary);
    }

    if (!complete) {
        // 哪几段没下完。「传输中断」四个字看不出是服务器给了短响应还是连接断了。
        for (int i = 0; i < connections; i++) {
            if (segments[i].have == segments[i].end - segments[i].start + 1)
                continue;
            char detail[128];
            snprintf(detail, sizeof(detail), "未完成分段 %d 区间=%lld-%lld 已写=%lld",
                     i, segments[i].start, segments[i].end, segments[i].have);
            sdLog(detail);
        }
        // 下完的那几段记进 .ranges，下一趟只补缺的 —— 这就是分段这边的续传。
        // .part 留在卡上（长度已经是 total，缺的段是洞），ranges 记着洞在哪。
        writeRanges(job->id, segments, connections);
        *outAborted = g_cancelRequested;
        return false;
    }
    // 全下完了，ranges 抹掉：留着的话下一份同名任务会被它误导。
    dropRanges(job->id);
    return true;
}

// ---------------------------------------------------------------------------
// 工作线程
// ---------------------------------------------------------------------------

/// 下一单项的结局。
typedef struct {
    /// done / error / cancelled。
    const char* state;
    long long received;
    long long total;
    const char* error;
    /// 4xx 不该重试：签名过期与链接不存在都不会因为再问一次而变好。
    bool retryable;
} JobOutcome;

static JobOutcome runJob(const Job* job) {
    char detail[MAX_URL + 32];
    snprintf(detail, sizeof(detail), "开始下载 %s", job->url);
    sdLog(detail);
    char partPath[MAX_PATH + 64];
    snprintf(partPath, sizeof(partPath), DOWNLOADS_DIR "/%s", job->id);
    appendSuffix(partPath, sizeof(partPath), ".part");

    snprintf(g_activeId, sizeof(g_activeId), "%s", job->id);
    snprintf(g_activeName, sizeof(g_activeName), "%s", job->name);
    g_cancelRequested = false;

    long long total = probeTotal(job);
    // 探测失败就用上一趟记下的总数：展示不该因为一次 Wi-Fi 没回来就变成 0 B。
    if (total <= 0)
        total = rememberedTotal(job->id);
    g_activeTotal = total;

    long httpCode = 0;
    bool aborted = false;
    bool ok;
    int connections = preferredConnections(job->url);
    if (total >= SEGMENT_MIN_BYTES && connections > 1)
        ok = fetchSegmented(job, partPath, total, connections, &aborted);
    else
        ok = fetchSingle(job, partPath, total, &httpCode, &aborted);

    if (aborted || g_cancelRequested)
        return (JobOutcome){"cancelled", g_activeReceived, g_activeTotal, NULL,
                            false};

    if (!ok) {
        // 连接层面的失败（连不上、睡过去、中途断流）对用户来说都是「被打断」，
        // 不是「下载失败」：记成 interrupted，行上是「已中断 · 可按重试接着下」，
        // overlay 也照列。记成 error 的话 overlay 只列 running/interrupted，那
        // 一行就直接消失了 —— 真机上「锁屏之后 overlay 啥也没有」就是它。
        const bool connectionSide =
            g_lastCurlCode == CURLE_COULDNT_CONNECT ||
            g_lastCurlCode == CURLE_OPERATION_TIMEDOUT ||
            g_lastCurlCode == CURLE_RECV_ERROR ||
            g_lastCurlCode == CURLE_COULDNT_RESOLVE_HOST ||
            (httpCode == 0 && total == 0);
        if (connectionSide)
            return (JobOutcome){"interrupted", g_activeReceived, g_activeTotal,
                                "网络没回来或睡过去了", false};

        const char* error;
        if (httpCode >= 400 && httpCode < 500)
            error = "服务器返回失败";
        else
            error = "传输中断";
        return (JobOutcome){"error", g_activeReceived, g_activeTotal, error,
                            httpCode < 400 || httpCode >= 500};
    }

    char target[MAX_PATH];
    modulePath(target, sizeof(target), job->path);
    char dir[MAX_PATH];
    snprintf(dir, sizeof(dir), "%s", target);
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (dir[0] != '\0')
            ensureDirectory(workerFs(), dir);
    }

    Result rc = fsFsRenameFile(workerFs(), partPath, target);
    if (R_FAILED(rc)) {
        sdLogRc("改名", rc);
        return (JobOutcome){"error", 0, 0, "写不进目标位置", false};
    }

    // 大小以改名之后的文件为准：两条路都能落到这儿，而分段那条路上 .part 是刚
    // 拼出来的，没有任何一处知道它有多大。
    s64 size = 0;
    FsFile finalFile;
    if (R_SUCCEEDED(fsFsOpenFile(workerFs(), target, FsOpenMode_Read,
                                 &finalFile))) {
        fsFileGetSize(&finalFile, &size);
        fsFileClose(&finalFile);
    }
    return (JobOutcome){"done", (long long)size, (long long)size, NULL, false};
}

static void workerThread(void* arg) {
    (void)arg;
    // 常驻，不在跑完一个任务后退出：libnx 对「同一个线程二次 threadStart」没有
    // 保证，而重新 threadCreate 又要吃掉一个句柄。半秒醒一次，代价可以忽略。
    while (true) {
        Job job;
        bool have = false;
        mutexLock(&g_jobsMutex);
        for (int i = 0; i < g_jobCount; i++) {
            if (!g_jobs[i].claimed) {
                job = g_jobs[i];
                g_jobs[i].claimed = true;
                have = true;
                break;
            }
        }
        mutexUnlock(&g_jobsMutex);
        if (!have) {
            svcSleepThread(500000000ULL);
            continue;
        }
        g_workerBusy = true;

        // 网络抖一下、CDN 回个 5xx 都属常态。自动重试，不该让用户手点 ——
        // 4xx 不重试：签名过期与链接不存在都不会因为再问一次而变好。
        JobOutcome outcome = {"error", 0, 0, "下载失败", false};
        int sleepRetries = 0;
        for (int attempt = 0; attempt < MAX_ATTEMPTS;) {
            const u64 attemptTicks = svcGetSystemTick();
            outcome = runJob(&job);
            if (strcmp(outcome.state, "done") == 0 ||
                strcmp(outcome.state, "cancelled") == 0)
                break;
            // 锁屏之后系统会睡：网络停了，curl 的低速超时把这一趟判死。这一趟不
            // 该算进 MAX_ATTEMPTS —— 三次机会全睡没了，任务就以 error 收场，app
            // 里看到的就是「锁屏之后下载直接消失」。解锁之后它还得接着走。
            const bool slept = svcGetSystemTick() - attemptTicks >
                               systemTicksPerSecond() * 5;
            if (slept && sleepRetries < 3) {
                sleepRetries++;
                sdLog("这一趟睡过去了，不记失败，等网络回来重来");
                continue;
            }
            if (!outcome.retryable || attempt + 1 == MAX_ATTEMPTS)
                break;
            char detail[64];
            snprintf(detail, sizeof(detail), "第 %d 次失败，两秒后重试",
                     attempt + 1);
            sdLog(detail);
            svcSleepThread(RETRY_DELAY_NS);
            attempt++;
        }

        g_workerBusy = false;
        // 终态写在清 busy 之后：反过来会让 downloadScan 每秒刷的「running」把
        // 刚写好的 done / error 盖掉，app 就会一直停在「下载中」。
        writeJobState(job.id, job.name, outcome.state, outcome.received,
                      outcome.total, outcome.error);

        // 跑完就把这一格还回去。不这样的话 MAX_JOBS 会被历史任务占满，之后新
        // 的 .req 一个都排不上 —— 真机上 67.req 就在目录里躺了一个钟头没人认
        // 领，而 app 那边看不出任何异常。
        mutexLock(&g_jobsMutex);
        for (int i = 0; i < g_jobCount; i++) {
            if (strcmp(g_jobs[i].id, job.id) == 0) {
                memmove(&g_jobs[i], &g_jobs[i + 1],
                        (size_t)(g_jobCount - i - 1) * sizeof(g_jobs[i]));
                g_jobCount--;
                break;
            }
        }
        mutexUnlock(&g_jobsMutex);
    }
}

static Job* findOrCreateJob(const char* id) {
    for (int i = 0; i < g_jobCount; i++)
        if (strcmp(g_jobs[i].id, id) == 0)
            return &g_jobs[i];
    if (g_jobCount >= MAX_JOBS)
        return NULL;
    Job* job = &g_jobs[g_jobCount++];
    memset(job, 0, sizeof(*job));
    snprintf(job->id, sizeof(job->id), "%s", id);
    return job;
}

/// 开机时把上次留下的 running 标成 interrupted。
///
/// 开机这一刻没有任何下载在跑，所以任何写着 running 的 .state 都是上一趟留下的 ——
/// 可能是重启、可能是按电源键睡了、也可能是 app 被关掉。不标出来的话，overlay 会
/// 一直显示一个停在某个百分比上的「下载中」，看起来像卡住了。
///
/// 只改 state= 那一行，name / received / total 原样留着 —— overlay 要靠它们告诉
/// 用户中断在哪，重试也要靠 .part 与 .ranges 接着走。
void downloadMarkInterrupted(void) {
    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(cloudFs(), DOWNLOADS_DIR,
                                   FsDirOpenMode_ReadFiles, &dir)))
        return;

    static FsDirectoryEntry entries[64];
    // 循环读到底，理由同 downloadScan：目录一超过 64 项，落在窗口外的 .state
    // 就永远标不成中断。
    for (;;) {
        s64 total = 0;
        if (R_FAILED(fsDirRead(&dir, &total, 64, entries)))
            break;
        for (s64 i = 0; i < total; i++) {
            if (entries[i].type != FsDirEntryType_File)
                continue;
            const char* name = entries[i].name;
            size_t nameLength = strlen(name);
            if (nameLength < 6 || strcmp(name + nameLength - 6, ".state") != 0)
                continue;

            char path[MAX_PATH + 64];
            // 用 memcpy 拼而不是 snprintf：FsDirectoryEntry 的名字缓冲有多大由
            // libnx 决定，编译器在这里算不出上界，snprintf 会被 -Werror 拦下。
            const char* prefix = DOWNLOADS_DIR "/";
            const size_t prefixLength = strlen(prefix);
            size_t copyLength = nameLength;
            if (copyLength > sizeof(path) - prefixLength - 1)
                copyLength = sizeof(path) - prefixLength - 1;
            memcpy(path, prefix, prefixLength);
            memcpy(path + prefixLength, name, copyLength);
            path[prefixLength + copyLength] = '\0';
            char text[512];
            FILE* file = fopen(path, "rb");
            if (file == NULL)
                continue;
            size_t read = fread(text, 1, sizeof(text) - 1, file);
            fclose(file);
            text[read] = '\0';

            const char* found = strstr(text, "state=running");
            if (found == NULL)
                continue;

            // 用 memcpy 拼而不是 snprintf：precision 是运行时算出来的，编译器在那
            // 里算不出上界，-Werror=format-truncation 会拦下来。
            const char* marker = "state=interrupted";
            size_t headLength = (size_t)(found - text);
            const char* suffix = found + strlen("state=running");
            size_t suffixLength = strlen(suffix);
            char rebuilt[1024];
            if (headLength + 17 + suffixLength + 1 > sizeof(rebuilt))
                continue;
            memcpy(rebuilt, text, headLength);
            memcpy(rebuilt + headLength, marker, 17);
            memcpy(rebuilt + headLength + 17, suffix, suffixLength);
            rebuilt[headLength + 17 + suffixLength] = '\0';

            file = fopen(path, "wb");
            if (file == NULL)
                continue;
            fwrite(rebuilt, 1, strlen(rebuilt), file);
            fclose(file);
            sdLog("标记为中断");
        }
        if (total < 64) break;
    }
    fsDirClose(&dir);
}

void downloadScan(void) {
    // 正在跑就把进度刷给 app，别抢工作线程的活。
    if (g_workerBusy) {
        writeJobState(g_activeId, g_activeName, "running", g_activeReceived,
                      g_activeTotal, NULL);
        return;
    }

    FsDir dir;
    // mode 不能是 0：ReadDirs / ReadFiles 各占一位，全 0 等于「目录和文件都不给
    // 读」，fsFsOpenDirectory 会直接报错。我们只关心 .req 这类文件。
    Result rcOpen = fsFsOpenDirectory(cloudFs(), DOWNLOADS_DIR,
                                      FsDirOpenMode_ReadFiles, &dir);
    if (R_FAILED(rcOpen)) {
        if (!g_scanLogged) {
            g_scanLogged = true;
            sdLogRc("打开下载目录", rcOpen);
        }
        return;
    }

    // 必须是 static：FsDirectoryEntry 带一个 FS_MAX_PATH 的名字缓冲，放栈上会把
    // 主线程那 0x8000 的栈打穿。
    static FsDirectoryEntry entries[64];
    bool pending = false;
    // 读满一批就处理一批，读到不满一批为止。fsDirRead 一次只给 64 项，而目录里
    // 除了 .req 还堆着 .state / .part / .part.N / .cancel —— 任务一多就超过 64，
    // 新的 .req 落在窗口之外永远排不上队（真机上 107.req 躺了一分多钟没人认领，
    // 传输页一直「等待中」）。这个坑 32→64 踩过一次，循环读才是根治。
    for (;;) {
        s64 total = 0;
        Result rcRead = fsDirRead(&dir, &total, 64, entries);
        if (R_FAILED(rcRead)) {
            if (!g_scanLogged) {
                g_scanLogged = true;
                sdLogRc("读下载目录", rcRead);
            }
            break;
        }
        for (s64 i = 0; i < total; i++) {
            if (entries[i].type != FsDirEntryType_File)
                continue;
            const char* name = entries[i].name;
            size_t nameLen = strlen(name);
            if (nameLen < 5 || strcmp(name + nameLen - 4, ".req") != 0)
                continue;

            char id[MAX_ID];
            size_t idLen = nameLen - 4;
            if (idLen >= MAX_ID)
                idLen = MAX_ID - 1;
            memcpy(id, name, idLen);
            id[idLen] = '\0';

            char reqPath[MAX_PATH + 64];
            snprintf(reqPath, sizeof(reqPath), DOWNLOADS_DIR "/%s.req", id);
            // .req 不止 URL：夸克那条 2767 字节（一千三百多的签名 URL + 几百字节
            // 的 Cookie）。缓冲小了会把 header 整段截掉，服务器就不认了。
            char text[MAX_URL + MAX_PATH + 1024];
            if (!readTextFile(reqPath, text, sizeof(text))) {
                sdLog("读了 .req 失败");
                continue;
            }

            const char* url = findValue(text, "url");
            const char* path = findValue(text, "path");
            const char* token = findValue(text, "token");
            if (!url || !path)
                continue;

            // 请求头可以有多条，逐行收进来，用 '\n' 分隔存着，取用时再拆开。
            // 夸克的一条 Cookie 就有几百字节。
            char headers[1024];
            size_t headerLength = 0;
            headers[0] = '\0';
            for (const char* line = text; line != NULL && *line != '\0';) {
                const char* newline = strchr(line, '\n');
                size_t lineLength =
                    newline ? (size_t)(newline - line) : strlen(line);
                if (lineLength > 0 && line[lineLength - 1] == '\r')
                    lineLength--;
                if (lineLength > 7 && strncmp(line, "header=", 7) == 0 &&
                    headerLength + (lineLength - 7) + 1 < sizeof(headers)) {
                    memcpy(headers + headerLength, line + 7, lineLength - 7);
                    headerLength += lineLength - 7;
                    headers[headerLength++] = '\n';
                    headers[headerLength] = '\0';
                }
                line = newline ? newline + 1 : NULL;
            }

            mutexLock(&g_jobsMutex);
            Job* job = findOrCreateJob(id);
            long newToken = token ? strtol(token, NULL, 10) : 0;
            if (job && newToken != job->token) {
                job->token = newToken;
                copyLineValue(url, job->url, sizeof(job->url));
                copyLineValue(path, job->path, sizeof(job->path));
                baseName(job->name, sizeof(job->name), job->path);
                snprintf(job->headers, sizeof(job->headers), "%s", headers);
                job->claimed = false;
                pending = true;
                sdLog("认领下载任务");
                // 认领导即删：目录里的 .req 只用来传递一次请求，留着会让目录越
                // 来越长（扫描那边已经改成循环读，不再怕长，但删掉更干净）。
                fsFsDeleteFile(cloudFs(), reqPath);
                // 上一次的取消标记也清掉，否则重试同一项会被它立刻掐断。
                char cancelPath[MAX_PATH + 64];
                snprintf(cancelPath, sizeof(cancelPath), DOWNLOADS_DIR "/%s", id);
                appendSuffix(cancelPath, sizeof(cancelPath), ".cancel");
                fsFsDeleteFile(cloudFs(), cancelPath);
                // 0 字节的 .part 没有续传的价值，认领导顺手清掉，免得目录越堆越
                // 长（真机上攒过 63/64/65/66/t/t3 六个）。有内容的留着当续传点。
                char partPath[MAX_PATH + 64];
                snprintf(partPath, sizeof(partPath), DOWNLOADS_DIR "/%s", id);
                appendSuffix(partPath, sizeof(partPath), ".part");
                FsDirEntryType partType;
                if (R_SUCCEEDED(fsFsGetEntryType(cloudFs(), partPath,
                                                 &partType))) {
                    FsFile partFile;
                    if (R_SUCCEEDED(fsFsOpenFile(cloudFs(), partPath,
                                                 FsOpenMode_Read, &partFile))) {
                        s64 partSize = 0;
                        fsFileGetSize(&partFile, &partSize);
                        fsFileClose(&partFile);
                        if (partSize == 0)
                            fsFsDeleteFile(cloudFs(), partPath);
                    }
                }
            }
            mutexUnlock(&g_jobsMutex);
        }
        if (total < 64) break;
    }
    fsDirClose(&dir);

    if (!pending)
        return;

    if (!g_workerStarted) {
        g_workerStarted = true;
        // 优先级 0x20：比 app 的主线程低一档。
        //
        // 这是替掉「睡觉换公平」的：sleep 是时间分片，睡多了掉速度、睡少了照样
        // 卡，没有两全的点。而降优先级是抢占 —— 工作线程只吃空闲 CPU，app 一有
        // 活立刻把它挤下去。速度不打折，响应也不打折。
        //
        // 最后一参是 libnx 的 **cpuid**（0~3 的单颗核，或 -2 表示本进程的默认
        // 核），不是掩码。这里原先填的 0xF 当掩码用，可 libnx 只认单颗核，15
        // 越界，threadCreate 直接失败 —— 于是任务被认领、.req 被删掉，工作线程
        // 却从没起来，每一项都停在「等待中」。真机上 module.log 的表现是
        // 「认领下载任务」后面紧跟一条「下载线程: 0x…」而没有任何「开始下载」。
        //
        // 取 3 而不是 -2：模块的主循环跑在默认核上，把下载钉到另一颗核才真的把
        // 两者分开。player.c 与 SwLink 的线程也都用 3。
        Result rc = threadCreate(&g_workerThread, workerThread, NULL, g_workerStack,
                                 sizeof(g_workerStack), 0x20, 3);
        if (R_FAILED(rc)) {
            sdLogRc("下载线程", rc);
            g_workerStarted = false;
            return;
        }
        threadStart(&g_workerThread);
    }
}