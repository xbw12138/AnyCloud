//
// overlay — Tesla 菜单里的「AnyCloud 下载」面板。
//
// 进度是模块写进 /anycloud/downloads/<id>.state 的，app 挂起之后没人读它，但文
// 件一直在。overlay 是独立程序、直接读 SD 卡，所以它天然能在 app 挂起的时候显示
// 进度 —— 不需要 app 配合，也不需要 IPC。
//
// 用 libtesla 而不是自己写：层创建、按键组合、显示/隐藏它都处理好了，自己再来
// 一遍只会得到跟其它 overlay 不一致的手感。头文件在 overlay/include/。
//
#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr const char* kDownloadsDir = "/anycloud/downloads";
constexpr const char* kStateSuffix = ".state";
/// 一行的像素高度：文件名 + 两行明细 + 进度条，再加一点呼吸空间。内容区是
/// FramebufferHeight - 73 - 125 ≈ 522 px，所以最多同时画四行，再多的用
/// 「还有 N 项」带过。
constexpr s32 kRowHeight = 128;
constexpr int kMaxRows = 4;

/// 内容区左右再收多少。OverlayFrame 的版式已经把内容区往里收了 35 px，这里是在
/// 那之上再收 —— 收多了可用宽度就不够，明细行会被截断。上下同理：顶部 125 px
/// 是标题加副标题、底部 73 px 是「Back / OK」提示，那两块是 libtesla 的，动不了。
constexpr s32 kSidePadding = 4;

/// AnyCloud 的强调色（#6759EC），跟 app 里那套保持一致。
constexpr tsl::Color kAccent = {0x6, 0x5, 0xE, 0xF};
constexpr tsl::Color kTrack = {0x3, 0x3, 0x3, 0xF};

/// 面板上的一行。
struct Item {
    std::string name;
    /// <id>.state 里的 id。删除要靠它找回同一条记录的 .part / .ranges /
    /// .cancel —— 只删 .state 的话卡上会留一排再也看不见的半成品。
    std::string id;
    /// running / interrupted / done / cancelled / error。全状态都列：面板是
    /// 「最近下载」的窗口，不是「进行中」的窗口。
    std::string state;
    long long received = 0;
    long long total = 0;
    /// 字节每秒。0 表示还测不出来（刚开始下，或者只采样到一次）。
    double speed = 0.0;
};

/// 上一次采样，用来算速度。按 .state 的文件名记 —— 同一个下载的名字不变。
struct Sample {
    long long received;
    std::chrono::steady_clock::time_point at;
    /// 上一次算出来的速度。received 没变时沿用它 —— 否则那一行会在有和无之间
    /// 来回跳（overlay 约每 0.5 秒采一次，而模块每秒才写一次 .state，一半的采样
    /// 读到的 received 跟上次一样，差值为 0）。
    double speed;
};

std::map<std::string, Sample> g_samples;

/// 进度条的显示值。真值每秒才动一次，照着画会一格一格地跳 —— 每帧朝真值缓一点，
/// 看起来才像是在「走」。按文件名记，跟 g_samples 一套。
std::map<std::string, float> g_displayedFractions;

/// 往 /anycloud/overlay.log 追加一行。overlay 没有控制台，真机上「拉不出来」或
/// 「进度不动」时分不清是没被加载、还是加载了但画不出来 —— 这行日志是唯一的线索。
void breadcrumb(const char* text) {
    FILE* file = fopen("/anycloud/overlay.log", "ab");
    if (file == nullptr)
        return;
    fputs(text, file);
    fputc('\n', file);
    fclose(file);
}

bool readTextFile(const char* path, char* out, size_t cap) {
    if (cap == 0)
        return false;
    out[0] = '\0';
    FILE* file = fopen(path, "rb");
    if (!file)
        return false;
    size_t read = fread(out, 1, cap - 1, file);
    fclose(file);
    out[read] = '\0';
    return true;
}

/// 读 "key=value" 一行行的状态文件。找不到返回空串。与 app 那侧的
/// pro_util.cpp 是同一套协议，两边各写一份解析。
std::string stateValue(const std::string& text, const std::string& key) {
    const std::string prefix = key + "=";
    size_t start = text.find(prefix);
    if (start == std::string::npos)
        return std::string();
    start += prefix.size();
    size_t end = text.find('\n', start);
    if (end == std::string::npos)
        end = text.size();
    return text.substr(start, end - start);
}

long long parseLong(const std::string& text) {
    if (text.empty())
        return 0;
    return strtoll(text.c_str(), nullptr, 10);
}

/// 1048576 → "1.0 MB"。用 1024 进制，跟 Switch 自己的文件管理器一致。
std::string formatSize(long long bytes) {
    if (bytes < 0)
        bytes = 0;
    if (bytes < 1024)
        return std::to_string(bytes) + " B";
    if (bytes < 1024 * 1024)
        return std::to_string(bytes / 1024) + " KB";
    if (bytes < 1024LL * 1024 * 1024) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
        return buffer;
    }
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%.2f GB",
             (double)bytes / (1024.0 * 1024.0 * 1024.0));
    return buffer;
}

std::string formatSpeed(double bytesPerSecond) {
    if (bytesPerSecond <= 0.0)
        return std::string();
    if (bytesPerSecond < 1024.0) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%.0f B/s", bytesPerSecond);
        return buffer;
    }
    if (bytesPerSecond < 1024.0 * 1024.0) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%.0f KB/s", bytesPerSecond / 1024.0);
        return buffer;
    }
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%.1f MB/s",
             bytesPerSecond / (1024.0 * 1024.0));
    return buffer;
}

/// 剩余时间。速度还测不出来（刚开始下，或者只采样到一次）时返回空串 —— 显示一个
/// 「剩余 0 秒」比不显示更误导。
std::string formatRemaining(long long remainingBytes, double bytesPerSecond) {
    if (bytesPerSecond <= 0.0 || remainingBytes <= 0)
        return std::string();
    long long seconds = (long long)((double)remainingBytes / bytesPerSecond);
    if (seconds < 0)
        seconds = 0;

    char buffer[48];
    if (seconds < 60)
        snprintf(buffer, sizeof(buffer), "剩余 %lld 秒", seconds);
    else if (seconds < 3600)
        snprintf(buffer, sizeof(buffer), "剩余 %lld 分 %lld 秒", seconds / 60,
                 seconds % 60);
    else
        snprintf(buffer, sizeof(buffer), "剩余 %lld 小时 %lld 分", seconds / 3600,
                 (seconds % 3600) / 60);
    return buffer;
}

/// 扫下载目录，收集所有正在跑的。没有就返回空表 —— overlay 会显示「没有进行中
/// 的下载」，而不是留一片空白。
std::vector<Item> scanDownloads() {
    std::vector<Item> items;

    FsFileSystem fs;
    if (R_FAILED(fsOpenSdCardFileSystem(&fs)))
        return items;

    FsDir dir;
    if (R_FAILED(fsFsOpenDirectory(&fs, kDownloadsDir, FsDirOpenMode_ReadFiles,
                                   &dir))) {
        fsFsClose(&fs);
        return items;
    }

    // 必须是 static：FsDirectoryEntry 带一个名字缓冲，放栈上会占掉一大块。
    //
    // fsDirRead 一次最多给 64 项，剩下的要靠再调一次去取 —— 目录堆到一百多个文件
    // 之后，新写的 .state 就落在第一次读取的窗口之外。模块那侧的 downloadScan 是
    // 同一个毛病（「一直等待中」），两边都得读到底。
    static FsDirectoryEntry entries[64];
    for (;;) {
        s64 count = 0;
        if (R_FAILED(fsDirRead(&dir, &count, 64, entries)))
            break;
        for (s64 i = 0; i < count; i++) {
            if (entries[i].type != FsDirEntryType_File)
                continue;
            const char* name = entries[i].name;
            size_t nameLength = strlen(name);
            if (nameLength < 6 ||
                strcmp(name + nameLength - 6, kStateSuffix) != 0)
                continue;

            // 用 std::string 而不是固定缓冲：FsDirectoryEntry 的名字缓冲有多大由
            // libnx 决定，编译器在这里算不出上界，snprintf 会被 -Werror 拦下。
            const std::string path = std::string(kDownloadsDir) + "/" + name;
            char text[1024];
            if (!readTextFile(path.c_str(), text, sizeof(text)))
                continue;
            const std::string state = stateValue(text, "state");
            // 只列活的和待续传的：已完成的不在面板里留 —— 它是历史，传输页才是
            // 历史的家。中断的那些也列，直到 app 里把这条记录清掉（.state 随之
            // 删除，面板同步消失）。
            if (state != "running" && state != "interrupted")
                continue;

            Item item;
            // 文件名就是 id（<id>.state）。删除与排序都靠它。
            item.id = std::string(name, nameLength - strlen(kStateSuffix));
            item.name = stateValue(text, "name");
            item.state = state;
            item.received = parseLong(stateValue(text, "received"));
            item.total = parseLong(stateValue(text, "total"));

            // 速度只能靠两次采样之差算，中断的那些不再前进，不必采。
            if (state == "running") {
                // received 没变就沿用上一次的速度、连时间戳也不动 —— 模块每秒才写
                // 一次 .state，而这里约每 0.5 秒采一次，一半的采样会读到同一个值；
                // 照着算就会得到 0，那一行于是忽隐忽现。
                const auto now = std::chrono::steady_clock::now();
                auto previous = g_samples.find(name);
                if (previous == g_samples.end()) {
                    g_samples[name] = {item.received, now, 0.0};
                } else if (item.received != previous->second.received) {
                    double elapsed =
                        std::chrono::duration<double>(now - previous->second.at)
                            .count();
                    double speed = previous->second.speed;
                    if (elapsed > 0.05) {
                        double instant =
                            (double)(item.received - previous->second.received) /
                            elapsed;
                        if (instant < 0.0)
                            instant = 0.0;
                        // 再平滑一次。瞬时值本来就抖：overlay 约每 0.5 秒采一次，而
                        // 模块每秒才写一次 .state，两个窗口对不齐，观测到的「两次变
                        // 化之间过了多久」有时 1 秒有时 1.5 秒 —— 算出来的速度能差
                        // 一倍。这是测量的混叠，不是网络在跳。权重跟 app 的传输页
                        // 一致。
                        speed = previous->second.speed > 0.0
                                    ? previous->second.speed * 0.62 +
                                          instant * 0.38
                                    : instant;
                    }
                    g_samples[name] = {item.received, now, speed};
                    item.speed = speed;
                } else {
                    item.speed = previous->second.speed;
                }
            }

            if (item.name.empty())
                item.name = state == "interrupted" ? "已中断" : "下载中";
            items.push_back(item);
        }
        // 没读满一页就是到末尾了。满页才需要再读一次；count 为 0 时同样在此收工，
        // 免得空目录上转成死循环。
        if (count < 64)
            break;
    }
    fsDirClose(&dir);
    fsFsClose(&fs);

    // 在跑的排最前 —— 它们是活的。其余按编号倒序：编号新的就是最近完成的。
    // 「最多 4 条、超出的移除、只保留最新的」就是「这个顺序 + 只画 kMaxRows 行」。
    std::stable_sort(items.begin(), items.end(),
                     [](const Item& left, const Item& right) {
                         const bool leftRunning = left.state == "running";
                         const bool rightRunning = right.state == "running";
                         if (leftRunning != rightRunning)
                             return leftRunning;
                         return parseLong(left.id) > parseLong(right.id);
                     });
    return items;
}

class DownloadGui : public tsl::Gui {
public:
    tsl::elm::Element* createUI() override {
        breadcrumb("createUI");
        auto* frame = new tsl::elm::OverlayFrame("AnyCloud", "后台下载");
        frame->setContent(new tsl::elm::CustomDrawer(
            [this](tsl::gfx::Renderer* renderer, s32 x, s32 y, s32 w, s32 h) {
                this->draw(renderer, x, y, w, h);
            }));
        return frame;
    }

    void update() override {
        // update() 每帧都调（tesla.hpp 的 loop() 里它紧跟 draw()），但「每帧」不等
        // 于「每秒」：循环在 idle 时帧率很低，按帧数节流等于按一个会变的帧率节流
        // —— 真机上面板打开十几秒只扫到两次（overlay.log 里就是 #1 和 #30），进度
        // 看上去是冻住的。改成按时间：最多每 0.5 秒扫一次，与帧率无关。
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if (m_reads > 0 &&
            std::chrono::duration<double>(now - m_lastScan).count() < 0.5)
            return;
        m_lastScan = now;
        m_items = scanDownloads();
        m_reads++;

        // 头几次的扫描结果记下来。真机上「进度不更新」时分不清是没扫到、还是扫到
        // 了但画不出来 —— 这行日志能直接分辨。
        if (m_reads <= 90) {
            char detail[256];
            snprintf(detail, sizeof(detail), "扫描 #%d 共 %d 项", m_reads,
                     (int)m_items.size());
            breadcrumb(detail);
            for (const Item& item : m_items) {
                char row[256];
                snprintf(row, sizeof(row), "  %s %lld/%lld speed=%.0f",
                         item.name.c_str(), item.received, item.total,
                         item.speed);
                breadcrumb(row);
            }
        }
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState& touchPos,
                     HidAnalogStickState left, HidAnalogStickState right) override {
        // 这块面板只是「看」：选与删都归传输页，这里不抢按键。
        (void)keysDown;
        (void)keysHeld;
        (void)touchPos;
        (void)left;
        (void)right;
        return false;
    }

private:
    void draw(tsl::gfx::Renderer* renderer, s32 x, s32 y, s32 w, s32 h) {
        if (m_items.empty()) {
            // 居中。贴左边显得像是出了错，居中才像「这里暂时没事可做」。
            const char* message = "没有下载记录";
            auto size = renderer->drawString(message, false, 0, 0, 24,
                                             tsl::Color{0, 0, 0, 0});
            renderer->drawString(message, false,
                                 (tsl::cfg::FramebufferWidth - (s32)size.first) / 2,
                                 y + h / 2 - 12, 24,
                                 renderer->a(tsl::style::color::ColorDescription));
            return;
        }

        s32 rowY = y + 2;
        int drawn = 0;
        for (const Item& item : m_items) {
            if (drawn >= kMaxRows || rowY + kRowHeight > y + h)
                break;
            drawRow(renderer, x, rowY, w, item);
            rowY += kRowHeight;
            drawn++;
        }
    }

    void drawRow(tsl::gfx::Renderer* renderer, s32 x, s32 rowY, s32 w,
                 const Item& item) {
        const s32 left = x + kSidePadding;
        const s32 barWidth = w - kSidePadding * 2;
        const s32 barY = rowY + 100;

        // 文件名。maxWidth 交给 drawString 去截断并补省略号 —— 夸克的文件名能很
        // 长，不截断会压到右边框上。
        renderer->drawString(item.name.c_str(), false, left, rowY + 22, 23,
                             renderer->a(tsl::style::color::ColorText), barWidth);

        // total 为 0 = 探测失败、总大小未知（解锁后 Wi-Fi 没回来时就会这样）。
        // 这时候画一个「0%」和「45.6 MB / 0 B」比不画更误导 —— 只报已下的字节。
        const bool known = item.total > 0;
        double fraction = 0.0;
        if (known)
            fraction = (double)item.received / (double)item.total;
        if (fraction < 0.0)
            fraction = 0.0;
        if (fraction > 1.0)
            fraction = 1.0;

        if (known) {
            // 第一行明细：百分比 + 已下多少。百分比单独画、用强调色 —— 它是这一
            // 行最该被看到的东西。靠后那段的 x 偏移靠 drawString 的返回值算，它
            // 返回的就是实际画出来的宽高，不用猜字宽。
            const std::string percent =
                std::to_string((int)(fraction * 100.0)) + "%";
            auto percentSize = renderer->drawString(
                percent.c_str(), false, left, rowY + 52, 20,
                renderer->a(kAccent), barWidth / 2);
            renderer->drawString(
                (formatSize(item.received) + " / " +
                 formatSize(item.total))
                    .c_str(),
                false, left + (s32)percentSize.first + 16, rowY + 54, 18,
                renderer->a(tsl::style::color::ColorDescription),
                barWidth - (s32)percentSize.first - 16);
        } else {
            renderer->drawString(
                (formatSize(item.received) + "（总大小未知）").c_str(), false,
                left, rowY + 52, 20,
                renderer->a(tsl::style::color::ColorDescription), barWidth);
        }

        // 第二行明细：速度 + 剩余时间。拼进上一行会超出内容区被截断 —— 这块区域
        // 本来就只有 1280 宽，文件名一长更紧，所以另起一行。
        //
        // 速度要两次采样之差，第一次扫描时是 0，那就整段不显示 —— 显示一个
        // 「0 B/s」比不显示更让人以为卡住了。
        //
        // 中断的那些不显示速度与剩余时间：它们不前进，算出来的两个数都没有意义。
        // 换成一句「已中断 · 回到 app 里点重试就能接着走」—— .part 与 .ranges 都
        // 还在卡上，重试是接着走的，不是从头来。
        if (item.state == "interrupted") {
            renderer->drawString("已中断 · 回 app 点重试即可续传", false, left,
                                 rowY + 78, 17,
                                 renderer->a(tsl::style::color::ColorDescription),
                                 barWidth);
        } else {
            const std::string speed = formatSpeed(item.speed);
            if (!speed.empty()) {
                std::string tail = speed + "/s";
                const std::string remaining =
                    formatRemaining(item.total - item.received, item.speed);
                if (!remaining.empty())
                    tail += "     " + remaining;
                renderer->drawString(tail.c_str(), false, left, rowY + 78, 17,
                                     renderer->a(tsl::style::color::ColorDescription),
                                     barWidth);
            }
        }

        // 进度条走缓动：每帧朝真值靠近一点，而不是等下一轮扫描时一格一格地跳。
        // 第一帧从真值起步 —— 从 0 缓上去会让人以为刚开始下。
        float target = (float)fraction;
        auto shown = g_displayedFractions.find(item.name);
        float displayed = shown == g_displayedFractions.end() ? target : shown->second;
        displayed += (target - displayed) * 0.12f;
        if (target - displayed < 0.004f)
            displayed = target;
        g_displayedFractions[item.name] = displayed;

        if (known) {
            renderer->drawRect(left, barY, barWidth, 9, renderer->a(kTrack));
            renderer->drawRect(left, barY, (s32)(barWidth * displayed), 9,
                               renderer->a(kAccent));
        }

        // 行与行之间一道淡线。四行紧挨着糊成一块，有了分隔线才读得出「这是四件
        // 事」而不是「一段很长的文字」。超出内容区的部分由 CustomDrawer 的
        // scissoring 裁掉，不必自己判。
        renderer->drawRect(left, rowY + kRowHeight - 14, barWidth, 1,
                           renderer->a(tsl::Color{0x2, 0x2, 0x2, 0xF}));
    }

    std::vector<Item> m_items;
    int m_reads = 0;
    /// 上一次扫描的时刻。update() 按时间节流，不看帧率。
    std::chrono::steady_clock::time_point m_lastScan{};
};

class DownloadOverlay : public tsl::Overlay {
public:
    void initServices() override {
        // overlay 会被装进当前那个进程的地址空间 —— 从首页菜单打开时，那个进程
        // 未必挂过 sdmc，而 stdio 读 .state 靠的就是这一份挂载。
        fsdevMountSdmc();
        breadcrumb("initServices");
    }

    void exitServices() override {}
    void onShow() override {}
    void onHide() override {}

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<DownloadGui>();
    }
};

}  // namespace

int main(int argc, char** argv) {
    // 每次进来都从头写：追加的话上一次的痕迹会混进来，看不出这一趟走到哪一步。
    fsdevMountSdmc();
    FILE* file = fopen("/anycloud/overlay.log", "wb");
    if (file != nullptr) {
        fputs("main 进入\n", file);
        fclose(file);
    }

    int result = tsl::loop<DownloadOverlay>(argc, argv);
    breadcrumb("tsl::loop 返回");
    return result;
}