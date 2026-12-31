//
// cloud: download task manager page.
//

#include "cloud/pages/downloads_page.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sys/stat.h>

#include <borealis/core/thread.hpp>
#include <borealis/views/image.hpp>

#include "cloud/drive/local_provider.hpp"
#include "cloud/pages/comic_reader.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/pages/text_reader.hpp"
#include "cloud/ui/popup.hpp"
#include "cloud/util/media_order.hpp"
#include "cloud/util/trace_log.hpp"
#include "cloud/util/zip_extract.hpp"
#include "cpr/async.h"
#include "nxkit/ui/auto_tab_frame.hpp"

#ifdef CLOUD_HAS_MUPDF
#include "cloud/pages/pdf_viewer.hpp"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

const int kRefreshPeriodMs = 500;

/// 传输页上「已结束」最多建几张卡片，其余走「查看全部」的二级页。
///
/// 94 条全建卡片实测要 900 ms（refresh 耗时 903.6 ms / 94 行），而且全在 UI 线程
/// 上；传输进行中它每 500 ms 跑一遍，等于这一页把整机拖住。堆也只剩几 MB ——
/// 每张卡片好几个 std::string，几百次分配正好把堆压崩过。
constexpr size_t kMaxFinishedRows = 4;

uint64_t nowMs() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

NVGcolor withAlpha(NVGcolor color, float alpha) {
    color.a = alpha;
    return color;
}

std::string formatBytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(buf, sizeof(buf), "%.0f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    }
    return buf;
}

std::string formatDuration(uint64_t seconds) {
    if (seconds < 1) seconds = 1;
    std::string hourUnit = "cloud/download/hour"_i18n;
    std::string minuteUnit = "cloud/download/minute"_i18n;
    std::string secondUnit = "cloud/download/second"_i18n;

    if (seconds >= 3600) {
        std::string out =
            std::to_string(seconds / 3600) + hourUnit;
        uint64_t minutes = (seconds % 3600) / 60;
        if (minutes > 0) out += std::to_string(minutes) + minuteUnit;
        return out;
    }
    if (seconds >= 60) {
        std::string out = std::to_string(seconds / 60) + minuteUnit;
        uint64_t rest = seconds % 60;
        if (rest > 0) out += std::to_string(rest) + secondUnit;
        return out;
    }
    return std::to_string(seconds) + secondUnit;
}

bool isActive(DownloadState state) {
    return state == DownloadState::Queued ||
           state == DownloadState::Running;
}

NVGcolor stateColor(DownloadState state) {
    brls::Theme theme = brls::Application::getTheme();
    switch (state) {
        case DownloadState::Running:
            return theme["brls/accent"];
        case DownloadState::Done:
            return nvgRGB(72, 199, 132);
        case DownloadState::Failed:
            return nvgRGB(236, 96, 96);
        case DownloadState::Queued:
        case DownloadState::Cancelled:
        default:
            return theme["cloud/text_secondary"];
    }
}

std::string stateText(DownloadState state) {
    switch (state) {
        case DownloadState::Queued: return "cloud/download/queued"_i18n;
        case DownloadState::Running: return "cloud/download/running"_i18n;
        case DownloadState::Done: return "cloud/download/done"_i18n;
        case DownloadState::Failed: return "cloud/download/failed"_i18n;
        case DownloadState::Cancelled: return "cloud/download/cancelled"_i18n;
    }
    return "cloud/download/queued"_i18n;
}

std::string kindText(TransferKind kind) {
    return kind == TransferKind::Upload ? "cloud/transfer/upload"_i18n
                                        : "cloud/transfer/download"_i18n;
}

/// 小标签：这条任务是 sysmodule 在跑。两条路在传输页上原本长得一模一样，「选了后
/// 台却像前台」有一半是看不出来 —— 标出来就有了。
brls::Label* routeBadge(brls::Theme& theme) {
    brls::Label* badge = new brls::Label();
    badge->setText("cloud/download/route_badge"_i18n);
    badge->setFontSize(11);
    badge->setHeight(15);
    badge->setMarginLeft(8);
    badge->setSingleLine(true);
    badge->setTextColor(theme["brls/accent"]);
    return badge;
}

/// Upload failures surface as provider error codes; show a readable message
/// while keeping the generic text for anything that is already human sized.
std::string transferErrorText(const DownloadTask& task) {
    // saveHistory() 把「退出时还在跑」的任务记成 error="interrupted"，那是个内部
    // 标记，不是给人看的。不映射的话列表上就摆着一行英文。
    if (task.error == "interrupted") return "cloud/download/err_interrupted"_i18n;
    if (task.kind != TransferKind::Upload) return task.error;
    if (task.error == "cloud/upload/file_missing")
        return "cloud/upload/msg_file_missing"_i18n;
    if (task.error == "cloud/upload/read_failed")
        return "cloud/upload/msg_read_failed"_i18n;
    if (task.error == "cloud/upload/auth")
        return "cloud/upload/msg_auth"_i18n;
    if (task.error.rfind("cloud/upload/", 0) == 0)
        return "cloud/upload/msg_failed"_i18n;
    return task.error;
}

/// Labels measure to NaN width when their text is empty, which corrupts the
/// whole row's layout, so empty labels are collapsed instead.
void setLabelText(brls::Label* label, const std::string& text) {
    label->setText(text);
    label->setVisibility(text.empty() ? brls::Visibility::GONE
                                      : brls::Visibility::VISIBLE);
}

/// setLabelText, but only when the text really changed.
///
/// brls 的 Label::setText() 是无条件 invalidate() 的。这一页每 500 ms 重刷一次，
/// 而两次之间绝大多数行的文字压根没变（模块一秒才写一次 .state）—— 照原样写等
/// 于每半秒把整页所有行重排一遍。下载进行中尤其明显：用户正看着进度，机器却在
/// 反复排一份没变的版。
///
/// `last` 是这一格的上一次内容，由调用方保存在 Row / 页面上；重建行时它跟着一起
/// 清零，于是新行的第一帧一定会写进去。
void setLabelTextIfChanged(brls::Label* label, std::string& last,
                            const std::string& text) {
    if (last == text)
        return;
    last = text;
    setLabelText(label, text);
}

/// Joins the non-empty parts with a middle dot separator.
std::string joinMeta(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& part : parts) {
        if (part.empty()) continue;
        if (!out.empty()) out += "  ·  ";
        out += part;
    }
    return out;
}

std::string lowerExtension(const std::string& name) {
    size_t slash = name.find_last_of("/\\");
    std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) return std::string();
    std::string ext = base.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

std::string directoryOf(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

/// A finished download as a local playback entry: the path doubles as the id,
/// which the player hands straight to mpv.
DriveFile localFileFor(const DownloadTask& task) {
    DriveFile file;
    file.id = task.path;
    file.name = task.name;
    file.providerId = "local";
    file.provider = "本地文件";
    return file;
}

bool pathExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

std::string baseDirForZip(const std::string& zipPath) {
    size_t slash = zipPath.find_last_of('/');
    size_t dot = zipPath.find_last_of('.');
    if (dot != std::string::npos &&
        (slash == std::string::npos || dot > slash))
        return zipPath.substr(0, dot);
    return zipPath + "_extracted";
}

std::string uniqueDir(const std::string& base) {
    if (!pathExists(base)) return base;
    for (int i = 2; i < 1000; i++) {
        std::string candidate = base + " (" + std::to_string(i) + ")";
        if (!pathExists(candidate)) return candidate;
    }
    return base;
}

/// Action the A button performs on a finished row.
std::string finishedRowHint(const DownloadTask& task) {
    if (task.kind == TransferKind::Download &&
        task.state == DownloadState::Done && !task.path.empty()) {
        MediaKind kind = localFileFor(task).mediaKind();
        if (kind == MediaKind::Video || kind == MediaKind::Audio)
            return "cloud/download/play"_i18n;
        if (lowerExtension(task.name) == "zip" ||
            lowerExtension(task.path) == "zip")
            return "cloud/download/extract"_i18n;
    }
    return "cloud/download/details"_i18n;
}

std::mutex g_extractMutex;
std::set<std::string> g_extracting;

/// Shows a cancellable progress card and extracts the archive in the
/// background.
void beginExtract(const std::string& zipPath) {
    {
        std::lock_guard<std::mutex> lock(g_extractMutex);
        if (!g_extracting.insert(zipPath).second) {
            brls::Application::notify("cloud/download/extract_busy"_i18n);
            return;
        }
    }

    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);

    brls::Label* title = new brls::Label();
    title->setText("cloud/download/extracting"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Label* percent = new brls::Label();
    percent->setText("0%");
    percent->setFontSize(34);
    percent->setHeight(42);
    percent->setMarginTop(12);
    percent->setTextColor(theme["cloud/text"]);
    card->addView(percent);

    brls::Label* detail = new brls::Label();
    detail->setText("0 / 0");
    detail->setFontSize(13);
    detail->setMarginTop(6);
    detail->setTextColor(theme["cloud/text_secondary"]);
    card->addView(detail);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::CENTER);
    actions->setWidthPercentage(100);
    actions->setMarginTop(20);

    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto alive = std::make_shared<std::atomic<bool>>(true);

    auto abort = [cancelled, alive] {
        cancelled->store(true);
        alive->store(false);
        brls::Application::popActivity();
    };

    PillButton* cancelButton =
        new PillButton("cloud/files/action/cancel"_i18n, false, abort);
    cancelButton->dropTrailingMargin();
    actions->addView(cancelButton);
    card->addView(actions);

    card->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [abort](brls::View*) {
                             abort();
                             return true;
                         });

    presentPopup(card, cancelButton);

    const std::string doneText = "cloud/download/extract_done"_i18n;
    const std::string failedText = "cloud/download/extract_failed"_i18n;
    const std::string cancelledText = "cloud/download/extract_cancelled"_i18n;

    cpr::async([zipPath, doneText, failedText, cancelledText, cancelled, alive,
                percent, detail] {
        std::string outputDir = uniqueDir(baseDirForZip(zipPath));
        auto last = std::chrono::steady_clock::now();

        ZipExtractResult result = extractZip(
            zipPath, outputDir, [cancelled] { return cancelled->load(); },
            [&](uint64_t done, uint64_t total, int files, int totalFiles,
                const std::string&) {
                auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::milliseconds(200)) return;
                last = now;

                int value = total > 0
                                ? (int)(done * 100 / total)
                                : (totalFiles > 0 ? files * 100 / totalFiles
                                                  : 0);
                std::string percentText = std::to_string(value) + "%";
                std::string detailText =
                    std::to_string(files) + " / " + std::to_string(totalFiles);
                brls::sync([alive, percent, detail, percentText, detailText] {
                    if (!alive->load()) return;
                    percent->setText(percentText);
                    detail->setText(detailText);
                });
            });

        std::string message;
        if (result.ok)
            message = doneText;
        else if (result.error == "cancelled")
            message = cancelledText;
        else
            message = failedText + " " + result.error;

        brls::sync([zipPath, message, alive] {
            {
                std::lock_guard<std::mutex> lock(g_extractMutex);
                g_extracting.erase(zipPath);
            }
            if (alive->load()) {
                alive->store(false);
                brls::Application::popActivity();
            }
            brls::Application::notify(message);
        });
    });
}

/// Rounded track with a gradient fill, sized by the caller.
class ProgressBar : public brls::View {
public:
    void setProgress(float value) {
        float next = std::min(1.0f, std::max(0.0f, value));
        if (next == this->progress) return;
        this->progress = next;
        this->invalidate();
    }

    void setTrack(NVGcolor color) { this->trackColor = color; }

    void setFill(NVGcolor start, NVGcolor end) {
        this->fillStart = start;
        this->fillEnd = end;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        float radius = height * 0.5f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, radius);
        nvgFillColor(vg, this->trackColor);
        nvgFill(vg);

        if (this->progress <= 0.0f) return;
        float fillWidth = std::max(height, width * this->progress);
        NVGpaint paint = nvgLinearGradient(vg, x, y, x + width, y,
                                          this->fillStart, this->fillEnd);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, fillWidth, height, radius);
        nvgFillPaint(vg, paint);
        nvgFill(vg);
    }

private:
    float progress = 0.0f;
    NVGcolor trackColor = nvgRGBA(255, 255, 255, 40);
    NVGcolor fillStart = nvgRGB(255, 255, 255);
    NVGcolor fillEnd = nvgRGBA(255, 255, 255, 215);
};

/// Large outlined arrow used by the empty state.
class EmptyArt : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        brls::Theme theme = brls::Application::getTheme();
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;

        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, 38);
        nvgFillColor(vg, theme["cloud/surface"]);
        nvgFill(vg);

        nvgStrokeWidth(vg, 2.5f);
        nvgStrokeColor(vg, withAlpha(theme["brls/accent"], 0.9f));
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);

        nvgBeginPath(vg);
        nvgMoveTo(vg, cx, cy - 16);
        nvgLineTo(vg, cx, cy + 6);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 9, cy - 4);
        nvgLineTo(vg, cx, cy + 7);
        nvgLineTo(vg, cx + 9, cy - 4);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 15, cy + 15);
        nvgLineTo(vg, cx - 15, cy + 24);
        nvgLineTo(vg, cx + 15, cy + 24);
        nvgLineTo(vg, cx + 15, cy + 15);
        nvgStroke(vg);
    }
};


/// One line of "label  value" inside the details card.
void addInfoRow(brls::Box* card, const std::string& key,
                const std::string& value, NVGcolor color) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* row = new brls::Box(brls::Axis::ROW);
    row->setAlignItems(brls::AlignItems::CENTER);
    row->setWidthPercentage(100);
    row->setMarginTop(10);

    brls::Label* label = new brls::Label();
    label->setText(key);
    label->setFontSize(12);
    label->setHeight(18);
    label->setWidth(80);
    label->setTextColor(theme["cloud/text_secondary"]);
    row->addView(label);

    brls::Label* text = new brls::Label();
    text->setText(value);
    text->setFontSize(13);
    text->setHeight(18);
    text->setSingleLine(true);
    text->setGrow(1);
    text->setTextColor(color);
    row->addView(text);

    card->addView(row);
}

/// One task card. Highlight is drawn manually because a plain Box does not
/// show focus on its own.
class TaskCard : public brls::Box {
public:
    TaskCard(const std::string& hint, std::function<void()> activate)
        : activate(std::move(activate)) {
        this->setAxis(brls::Axis::COLUMN);
        this->setMarginBottom(10);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(brls::Application::getTheme()["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        this->registerAction(hint, brls::BUTTON_A, [this](brls::View*) {
            if (this->activate) this->activate();
            return true;
        });
        this->registerClickAction([this](brls::View*) {
            if (this->activate) this->activate();
            return true;
        });
        this->refreshStyle();
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

private:
    std::function<void()> activate;
};

class RefreshTask : public brls::RepeatingTask {
public:
    explicit RefreshTask(DownloadPage* page)
        : brls::RepeatingTask(kRefreshPeriodMs), page(page) {}

    void run() override {
        // 没人看着就别刷。AutoTabFrame::setTabAttachedView() 切标签时是把旧的那页
        // removeView() 摘下去的，所以 getParent() 为空就说明这页不在屏幕上 —— 而
        // 下载进行中它照样每 500 ms 把所有行重排一遍，用户在「文件」标签里翻目录
        // 时全花在一份看不见的版上。
        if (this->page->getParent() == nullptr)
            return;

        const bool active = DownloadManager::instance().hasActiveTransfer();
        // 刚刚停下来那一拍也得刷：终态（完成 / 失败 / 取消）正是在「已经没有任务
        // 在跑了」的这一刻落盘的，漏掉它会把「下载中」永远留在屏幕上。
        const bool worth = this->page->worthRefreshing() ||
                           (this->wasActive && !active);
        this->wasActive = active;
        // 进来先记一笔，限速到距上一笔超过 2 秒才记（和心跳同一把尺）。卡住的话
        // 日志里就只有这一笔、没有跟着的「耗时」—— 一眼看出是 refresh 里没出来；
        // 连它都没有而心跳停了，就是循环体里别的地方。
        static std::chrono::steady_clock::time_point lastEnter;
        const std::chrono::steady_clock::time_point nowEnter =
            std::chrono::steady_clock::now();
        if (lastEnter.time_since_epoch().count() == 0 ||
            std::chrono::duration<double>(nowEnter - lastEnter).count() > 2.0) {
            lastEnter = nowEnter;
            TraceLog::instance().add("refresh: enter");
        }
        if (worth)
            this->page->refresh();
    }

private:
    DownloadPage* page;
    bool wasActive = false;
};

}  // namespace

DownloadPage::~DownloadPage() {
    if (this->timer) {
        this->timer->stop();
        delete this->timer;
        this->timer = nullptr;
    }
}

DownloadPage::DownloadPage(bool showAllFinished)
    : showAllFinished(showAllFinished) {
    brls::Theme theme = brls::Application::getTheme();

    // 二级页是 push 出去的 Activity，而 borealis 的 Activity 不自带 B：这个代码
    // 库里推出去的页都自己注册（SdFilePage / LocalDirPage / SettingsPage 都有）。
    // 不注册的话按 B 没人接，回不去。标签页那一份不注册 —— 它的 B 交给
    // MainActivity，跟别的标签一致。
    if (showAllFinished) {
        this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                             [](brls::View*) {
                                 brls::Application::popActivity();
                                 return true;
                             });
    }

    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    this->setPadding(24, 48, 20, 48);
    this->setBackgroundColor(theme["cloud/bg"]);

    this->addView(this->buildSelectBar());

    brls::ScrollingFrame* scroll = new brls::ScrollingFrame();
    scroll->setGrow(1);
    this->listBox = new brls::Box(brls::Axis::COLUMN);
    this->listBox->setGrow(1);
    scroll->setContentView(this->listBox);
    this->addView(scroll);

    // Y toggles multi-select; X acts on the selection (or clears finished
    // tasks when nothing is selected).
    this->registerAction("cloud/download/select"_i18n, brls::BUTTON_Y,
                         [this](brls::View*) {
                             this->toggleSelectMode();
                             return true;
                         });
    this->registerAction("cloud/download/delete"_i18n, brls::BUTTON_X,
                         [this](brls::View*) {
                             if (this->selecting && !this->selected.empty())
                                 this->confirmDeleteSelected();
                             else if (!this->selecting)
                                 this->confirmClearFinished();
                             return true;
                         });

    this->timer = new RefreshTask(this);
    this->timer->start();
    this->refresh();
}

/// Slim bar shown only while multi-select is active; the selection count used
/// to live in the removed summary card.
brls::Box* DownloadPage::buildSelectBar() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* bar = new brls::Box(brls::Axis::ROW);
    bar->setAlignItems(brls::AlignItems::CENTER);
    bar->setHeight(38);
    bar->setPadding(0, 14, 0, 14);
    bar->setCornerRadius(10);
    bar->setMarginBottom(10);
    bar->setBackgroundColor(theme["cloud/surface_alt"]);
    bar->setVisibility(brls::Visibility::GONE);

    this->selectText = new brls::Label();
    this->selectText->setFontSize(13);
    this->selectText->setHeight(18);
    this->selectText->setTextColor(theme["cloud/text"]);
    bar->addView(this->selectText);

    this->selectBar = bar;
    return bar;
}

void DownloadPage::refresh() {
    const auto started = std::chrono::steady_clock::now();

    // 弹窗盖在上面时这一页不是顶层，列表看不见，重建出来的卡片也没人看 —— 而重
    // 建要当着旧卡片还没回收的时候再建一套。堆只剩一两 MB 的时候，这正是压垮它的
    // 那一次分配。
    //
    // `built` 前面那半是必须的：二级页在构造函数里就调 refresh()，那一下 activity
    // 还没 push、这一页还不是顶层，照旧早退的话推出去的永远是一页空列表（真机上
    // 「查看全部」推进去是空页，根就在这）。首建不受这条限制。
    if (this->built && !this->isTopActivity()) return;

    std::vector<DownloadTask> tasks = DownloadManager::instance().snapshot();

    // 比的是「上次建卡片时任务表有多少条」，不是 rows.size() —— 「已结束」封顶
    // 之后两者本来就不相等，照 rows 比的话每一拍都算 stale，每 500 ms 重建一遍
    // 全部卡片，封顶就白封了。
    bool stale = !this->built || tasks.size() != this->expectedTasks;
    if (!stale) {
        // 按「已经建出的行」比对，不是按任务表。「已结束」封顶之后任务表比行多
        // 一大截，照任务表比的话那些没有行的任务会让每一拍都算 stale —— 于是每
        // 500 ms 拆一遍列表重建：选中框跟着闪，Row 是新的、speed 归零，速度与剩
        // 余时间也就没了。真机上两个症状同时出现，根就在这里。
        for (const Row& row : this->rows) {
            const DownloadTask* task = this->findTask(row.id);
            if (!task || isActive(task->state) != row.activeSection) {
                stale = true;
                break;
            }
        }
    }

    this->latest = tasks;
    if (stale) this->rebuild();

    uint64_t now = nowMs();
    for (Row& row : this->rows) {
        const DownloadTask* task = this->findTask(row.id);
        if (task) this->updateRow(row, *task, now);
    }
    this->updateSummary();
    this->applyTabRoutes();

    // Never leave the tab without a focus target: navigation would die. Only
    // while this page is the top activity though — a task finishing (or a new
    // upload queued from another page) rebuilds the rows even when this page is
    // buried, and grabbing the focus then left the visible page with no cursor.
    if (!this->rows.empty() && this->isTopActivity() &&
        brls::Application::getCurrentFocus() == nullptr)
        brls::Application::giveFocus(this->rows.front().card);

    // 这一趟在 UI 线程上花多久。任务进行时它每 500 ms 跑一遍，而「已结束」里躺着
    // 九十几条记录 —— 每条都要 findTask（O(n)）再 updateRow。超过一帧的预算就记
    // 一笔，好知道卡是不是这里来的。
    const double elapsedMs =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started)
            .count();
    if (elapsedMs > 8.0) {
        char detail[96];
        snprintf(detail, sizeof(detail), "refresh 耗时 %.1f ms，%zu 行",
                 elapsedMs, this->rows.size());
        TraceLog::instance().add(detail);
    }
}

void DownloadPage::focusFirstRow() {
    if (this->rows.empty() || !this->isTopActivity()) return;
    brls::Application::giveFocus(this->rows.front().card);
}

void DownloadPage::applyTabRoutes() {
    brls::View* tabItem = this->activeTabItem();
    if (!tabItem || this->rows.empty()) return;

    for (Row& row : this->rows) {
        if (!row.card) continue;
        // LEFT always escapes to the tab bar; UP does too from the first row,
        // otherwise it steps through the list as usual.
        row.card->setCustomNavigationRoute(brls::FocusDirection::LEFT,
                                           tabItem);
    }
    this->rows.front().card->setCustomNavigationRoute(
        brls::FocusDirection::UP, tabItem);
}

brls::Box* DownloadPage::sectionHeader(const std::string& title, size_t count,
                                       bool spaced,
                                       brls::Label** summaryOut) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::CENTER);
    header->setMarginTop(spaced ? 14 : 2);
    header->setMarginBottom(10);
    header->setMarginLeft(4);

    brls::Box* mark = new brls::Box();
    mark->setWidth(3);
    mark->setHeight(14);
    mark->setCornerRadius(2);
    mark->setMarginRight(8);
    mark->setBackgroundColor(theme["brls/accent"]);
    header->addView(mark);

    brls::Label* label = new brls::Label();
    label->setText(title + "  " + std::to_string(count));
    label->setFontSize(14);
    label->setHeight(20);
    label->setGrow(1);
    label->setTextColor(theme["cloud/text"]);
    header->addView(label);

    if (summaryOut) {
        brls::Label* summary = new brls::Label();
        summary->setFontSize(12);
        summary->setHeight(17);
        summary->setMarginRight(6);
        summary->setTextColor(theme["brls/accent"]);
        summary->setVisibility(brls::Visibility::GONE);
        header->addView(summary);
        *summaryOut = summary;
    }

    return header;
}

void DownloadPage::buildEmptyState() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* empty = new brls::Box(brls::Axis::COLUMN);
    empty->setGrow(1);
    empty->setAlignItems(brls::AlignItems::CENTER);
    empty->setJustifyContent(brls::JustifyContent::CENTER);

    EmptyArt* art = new EmptyArt();
    art->setWidth(100);
    art->setHeight(100);
    art->setMarginBottom(18);
    empty->addView(art);

    brls::Label* title = new brls::Label();
    title->setText("cloud/download/empty"_i18n);
    title->setFontSize(19);
    title->setTextColor(theme["cloud/text"]);
    title->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    title->setMarginBottom(8);
    empty->addView(title);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/download/empty_hint"_i18n);
    hint->setFontSize(13);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    empty->addView(hint);

    this->listBox->addView(empty);
}

bool DownloadPage::isTopActivity() const {
    std::vector<brls::Activity*> activities =
        brls::Application::getActivitiesStack();
    if (activities.empty()) return false;
    return const_cast<DownloadPage*>(this)->getParentActivity() ==
           activities.back();
}

bool DownloadPage::worthRefreshing() const {
    if (!this->built) return true;
    if (DownloadManager::instance().hasActiveTransfer()) return true;
    // 条数对不上说明任务表变了：别处新起了一个任务，或者这行被清掉了。
    if (DownloadManager::instance().taskCount() != this->expectedTasks)
        return true;
    // 某一行建出来之后它的任务换了分区 —— 典型的是在后台下完，或者在「已结
    // 束」里按了重试。分区只在 rebuild() 里挪，而 updateRow() 只同步 row.state、
    // 不同步行的位置：只比状态的话，一条放错分区的行会一直待在那儿（真机上就是
    // 「重试了还在已结束的列表里下」）。
    for (const Row& row : this->rows) {
        const DownloadTask* task = this->findTask(row.id);
        if (!task || isActive(task->state) != row.activeSection)
            return true;
    }
    return false;
}

void DownloadPage::rebuild() {
    // Keep the highlight on the same task after a rebuild.
    uint64_t focusedId = 0;
    for (const Row& row : this->rows)
        if (row.card && row.card->isFocused()) focusedId = row.id;

    // 展开 / 收起那一行按下去会重建列表。焦点停在它上面时重建之后要还给它 ——
    // 不然一按 A 焦点就跳回列表头，像换了个地方。
    bool moreFocused = false;
    for (brls::View* view = brls::Application::getCurrentFocus(); view;
         view = view->getParent()) {
        if (view == this->moreCard) {
            moreFocused = true;
            break;
        }
    }

    // Deleting the focused row would leave Application::currentFocus pointing
    // at freed memory: this borealis build's giveFocus(nullptr) is a no-op, so
    // the pointer is never cleared and the next focus change or draw follows a
    // stale vtable. Hand focus to the tab item, which outlives the list.
    bool focusInList = false;
    for (brls::View* view = brls::Application::getCurrentFocus(); view;
         view = view->getParent()) {
        if (view == this->listBox) {
            focusInList = true;
            break;
        }
    }
    if (focusInList) {
        if (brls::View* tab = this->activeTabItem())
            brls::Application::giveFocus(tab);
    }

    this->listBox->clearViews();
    this->rows.clear();
    this->activeSummary = nullptr;
    this->moreCard = nullptr;
    this->built = true;
    // refresh() 拿它判断「任务表变没变」。见 refresh() 里那段注释。
    this->expectedTasks = this->latest.size();
    uint64_t now = nowMs();
    char breadcrumb[64];
    snprintf(breadcrumb, sizeof(breadcrumb), "download: rebuild %zu rows",
             this->latest.size());
    TraceLog::instance().add(breadcrumb);

    // Forget selections of tasks that no longer exist.
    this->selected.erase(
        std::remove_if(this->selected.begin(), this->selected.end(),
                       [this](uint64_t id) { return !this->findTask(id); }),
        this->selected.end());
    if (this->latest.empty()) this->selecting = false;

    if (this->latest.empty()) {
        this->buildEmptyState();
        return;
    }

    std::vector<const DownloadTask*> active;
    std::vector<const DownloadTask*> finished;
    for (const auto& task : this->latest) {
        if (isActive(task.state))
            active.push_back(&task);
        else
            finished.push_back(&task);
    }

    if (!active.empty()) {
        this->listBox->addView(this->sectionHeader(
            "cloud/download/section/active"_i18n, active.size(), false,
            &this->activeSummary));
        for (const DownloadTask* task : active)
            this->listBox->addView(this->buildActiveCard(*task, now));
    }
    if (!finished.empty()) {
        this->listBox->addView(this->sectionHeader(
            "cloud/download/section/finished"_i18n, finished.size(),
            !active.empty()));
        // 封顶。latest 是新的在前，所以截的是「最近这些」。传输页只放
        // kMaxFinishedRows 条，其余走二级页 —— 在原地展开会让列表忽然长出一截，
        // 那一截的样式跟上面几张卡片对不齐，看着怪。
        const size_t shown =
            this->showAllFinished ? finished.size() : kMaxFinishedRows;
        for (size_t i = 0; i < finished.size() && i < shown; i++)
            this->listBox->addView(this->buildFinishedRow(*finished[i], now));

        if (!this->showAllFinished && finished.size() > shown) {
            this->moreCard =
                new TaskCard(brls::getStr("cloud/download/open_all"), [] {
                    // 同一个类换一个参数：行、行内的操作、高亮样式全都从这儿
                    // 出，二级页和传输页不可能长得不一样。
                    brls::Application::pushActivity(
                        new brls::Activity(new DownloadPage(true)));
                });
            this->moreCard->setPadding(10, 18, 10, 18);
            brls::Label* label = new brls::Label();
            label->setFontSize(13);
            label->setTextColor(
                brls::Application::getTheme()["cloud/text_secondary"]);
            label->setHeight(18);
            label->setText(brls::getStr("cloud/download/view_all",
                                        finished.size()));
            this->moreCard->addView(label);
            this->listBox->addView(this->moreCard);
        }
    }

    if (!this->isTopActivity()) return;

    if (moreFocused && this->moreCard) {
        brls::Application::giveFocus(this->moreCard);
        return;
    }

    Row* focusedRow = nullptr;
    for (Row& row : this->rows)
        if (row.id == focusedId) focusedRow = &row;

    if (focusedRow)
        brls::Application::giveFocus(focusedRow->card);
    else if (!this->rows.empty())
        brls::Application::giveFocus(this->rows.front().card);
}

brls::Box* DownloadPage::buildActiveCard(const DownloadTask& task,
                                         uint64_t now) {
    brls::Theme theme = brls::Application::getTheme();

    const std::string hint =
        this->selecting ? "cloud/download/choose"_i18n
                        : "cloud/download/details"_i18n;
    TaskCard* card = new TaskCard(hint, [this, id = task.id] {
        this->runRowAction(id);
    });
    card->setPadding(14, 18, 14, 18);

    brls::Box* top = new brls::Box(brls::Axis::ROW);
    top->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* check = new brls::Label();
    check->setFontSize(15);
    check->setHeight(20);
    check->setMarginRight(10);
    check->setTextColor(theme["brls/accent"]);
    check->setVisibility(this->selecting ? brls::Visibility::VISIBLE
                                         : brls::Visibility::GONE);
    top->addView(check);

    brls::Label* name = new brls::Label();
    name->setText(task.name);
    name->setFontSize(17);
    name->setTextColor(theme["cloud/text"]);
    name->setHeight(22);
    name->setSingleLine(true);
    name->setGrow(1);
    top->addView(name);
    if (task.viaModule) top->addView(routeBadge(theme));

    brls::Label* headline = new brls::Label();
    headline->setFontSize(21);
    headline->setHeight(26);
    headline->setMarginLeft(12);
    headline->setTextColor(theme["brls/accent"]);
    headline->setVisibility(brls::Visibility::GONE);
    top->addView(headline);
    card->addView(top);

    ProgressBar* bar = new ProgressBar();
    bar->setHeight(8);
    bar->setMarginTop(10);
    bar->setWidthPercentage(100);
    bar->setTrack(theme["cloud/surface_alt"]);
    bar->setFill(theme["brls/accent"],
                 withAlpha(theme["brls/accent"], 0.55f));
    card->addView(bar);

    brls::Box* meta = new brls::Box(brls::Axis::ROW);
    meta->setAlignItems(brls::AlignItems::CENTER);
    meta->setMarginTop(8);

    if (!task.provider.empty()) {
        brls::Box* badge = new brls::Box(brls::Axis::ROW);
        badge->setAlignItems(brls::AlignItems::CENTER);
        badge->setHeight(20);
        badge->setPadding(0, 8, 0, 8);
        badge->setCornerRadius(10);
        badge->setMarginRight(10);
        badge->setBackgroundColor(theme["cloud/surface_alt"]);

        brls::Label* source = new brls::Label();
        source->setText(task.provider);
        source->setFontSize(11);
        source->setTextColor(theme["cloud/text_secondary"]);
        source->setHeight(15);
        badge->addView(source);
        meta->addView(badge);
    }

    brls::Label* detail = new brls::Label();
    detail->setFontSize(12.5f);
    detail->setTextColor(theme["cloud/text_secondary"]);
    detail->setHeight(18);
    detail->setSingleLine(true);
    detail->setGrow(1);
    detail->setVisibility(brls::Visibility::GONE);
    meta->addView(detail);
    card->addView(meta);

    Row row;
    row.id = task.id;
    row.card = card;
    row.check = check;
    row.name = name;
    row.headline = headline;
    row.detail = detail;
    row.bar = bar;
    row.state = task.state;
    row.activeSection = true;
    row.lastBytes = task.received;
    row.lastMs = now;
    this->rows.push_back(row);

    return card;
}

brls::Box* DownloadPage::buildFinishedRow(const DownloadTask& task,
                                          uint64_t now) {
    brls::Theme theme = brls::Application::getTheme();

    const std::string hint =
        this->selecting ? "cloud/download/choose"_i18n
                        : finishedRowHint(task);
    TaskCard* card = new TaskCard(hint, [this, id = task.id] {
        this->runRowAction(id);
    });
    card->setPadding(10, 18, 10, 18);

    brls::Box* top = new brls::Box(brls::Axis::ROW);
    top->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* check = new brls::Label();
    check->setFontSize(15);
    check->setHeight(20);
    check->setMarginRight(8);
    check->setTextColor(theme["brls/accent"]);
    check->setVisibility(this->selecting ? brls::Visibility::VISIBLE
                                         : brls::Visibility::GONE);
    top->addView(check);

    brls::Label* dot = new brls::Label();
    dot->setText("●");
    dot->setFontSize(10);
    dot->setHeight(16);
    dot->setMarginRight(8);
    dot->setTextColor(stateColor(task.state));
    top->addView(dot);

    brls::Label* name = new brls::Label();
    name->setText(task.name);
    name->setFontSize(15);
    name->setTextColor(theme["cloud/text"]);
    name->setHeight(20);
    name->setSingleLine(true);
    name->setGrow(1);
    top->addView(name);
    if (task.viaModule) top->addView(routeBadge(theme));

    brls::Label* headline = new brls::Label();
    headline->setFontSize(12.5f);
    headline->setHeight(18);
    headline->setMarginLeft(12);
    headline->setTextColor(stateColor(task.state));
    headline->setVisibility(brls::Visibility::GONE);
    top->addView(headline);

    brls::Label* chevron = new brls::Label();
    chevron->setText("›");
    chevron->setFontSize(18);
    chevron->setHeight(22);
    chevron->setMarginLeft(8);
    chevron->setTextColor(theme["cloud/text_secondary"]);
    top->addView(chevron);
    card->addView(top);

    brls::Box* meta = new brls::Box(brls::Axis::ROW);
    meta->setMarginTop(3);
    meta->setMarginLeft(this->selecting ? 41 : 18);

    brls::Label* detail = new brls::Label();
    detail->setFontSize(12);
    detail->setTextColor(theme["cloud/text_secondary"]);
    detail->setHeight(16);
    detail->setSingleLine(true);
    detail->setGrow(1);
    detail->setVisibility(brls::Visibility::GONE);
    meta->addView(detail);
    card->addView(meta);

    Row row;
    row.id = task.id;
    row.card = card;
    row.check = check;
    row.name = name;
    row.headline = headline;
    row.detail = detail;
    row.bar = nullptr;
    row.state = task.state;
    row.lastBytes = task.received;
    row.lastMs = now;
    this->rows.push_back(row);

    return card;
}

void DownloadPage::updateRow(Row& row, const DownloadTask& task,
                             uint64_t now) {
    brls::Theme theme = brls::Application::getTheme();

    row.name->setText(task.name);

    if (row.check) {
        bool marked = this->isSelected(task.id);
        row.check->setText(marked ? "●" : "○");
        row.check->setTextColor(marked ? theme["brls/accent"]
                                       : theme["cloud/text_secondary"]);
    }

    float progress = 0.0f;
    if (task.total > 0)
        progress = (float)((double)task.received / (double)task.total);
    if (task.state == DownloadState::Done) progress = 1.0f;
    if (auto* bar = dynamic_cast<ProgressBar*>(row.bar))
        bar->setProgress(progress);

    std::string headline;
    std::string detail;
    NVGcolor headlineColor = stateColor(task.state);
    bool detailIsError = false;

    switch (task.state) {
        case DownloadState::Queued:
            headline = stateText(task.state);
            detail = joinMeta({kindText(task.kind),
                               task.total > 0 ? formatBytes(task.total)
                                              : std::string()});
            break;

        case DownloadState::Running: {
            // 只在 received 真的往前走了才算速度。
            //
            // 这一页每次 refresh() 都会走到这里，而 received 只在模块写 .state 时
            // （一秒一次）才变。原先的条件是 received >= lastBytes，于是那些没变的
            // 帧照样算出一个 instant = 0，把平滑值一路衰减 38% —— 等到下一次真变化
            // 时又猛跳一下。显示出来就是锯齿。
            if (task.received < row.lastBytes) {
                // 重试会把 received 打回去，旧的基准作废。
                row.lastBytes = task.received;
                row.lastMs = now;
                row.speed = 0.0;
            } else if (task.received > row.lastBytes && now > row.lastMs) {
                double instant = (double)(task.received - row.lastBytes) *
                                 1000.0 / (double)(now - row.lastMs);
                row.speed = row.speed <= 0.0
                                ? instant
                                : row.speed * 0.62 + instant * 0.38;
                row.lastBytes = task.received;
                row.lastMs = now;
            }

            if (task.total > 0) {
                int percent = (int)(progress * 100.0f);
                if (percent > 100) percent = 100;
                if (percent < 0) percent = 0;
                headline = std::to_string(percent) + "%";
                detail = formatBytes(task.received) + " / " +
                         formatBytes(task.total);
            } else {
                detail = formatBytes(task.received);
            }

            std::string speedText;
            std::string etaText;
            if (row.speed >= 1.0) {
                speedText = formatBytes((uint64_t)row.speed) + "/s";
                if (task.total > task.received) {
                    uint64_t remaining = task.total - task.received;
                    etaText = "cloud/download/eta"_i18n + " " +
                              formatDuration(
                                  (uint64_t)((double)remaining / row.speed));
                }
            }
            detail = joinMeta({detail, speedText, etaText});
            break;
        }

        case DownloadState::Done:
            headline = stateText(task.state);
            detail = task.kind == TransferKind::Upload
                         ? joinMeta({kindText(task.kind),
                                     formatBytes(task.total)})
                         : joinMeta({formatBytes(task.total), task.path});
            break;

        case DownloadState::Failed:
            headline = stateText(task.state);
            detail = transferErrorText(task);
            detailIsError = true;
            break;

        case DownloadState::Cancelled:
            headline = stateText(task.state);
            detail = task.kind == TransferKind::Upload
                         ? joinMeta({kindText(task.kind),
                                     formatBytes(task.total)})
                         : joinMeta({formatBytes(task.total), task.path});
            break;
    }

    setLabelTextIfChanged(row.headline, row.lastHeadline, headline);
    row.headline->setTextColor(headlineColor);
    setLabelTextIfChanged(row.detail, row.lastDetail, detail);
    row.detail->setTextColor(detailIsError ? stateColor(DownloadState::Failed)
                                           : theme["cloud/text_secondary"]);
    row.state = task.state;
}

void DownloadPage::updateSummary() {
    // Selection count lives in the slim bar above the list.
    bool selecting = this->selecting;
    if (this->selectBar) {
        this->selectBar->setVisibility(selecting ? brls::Visibility::VISIBLE
                                                 : brls::Visibility::GONE);
        if (selecting && this->selectText)
            this->selectText->setText(
                "cloud/download/selected"_i18n + " " +
                std::to_string(this->selected.size()) + " / " +
                std::to_string(this->latest.size()));
    }

    if (!this->activeSummary) return;

    size_t active = 0;
    uint64_t total = 0;
    uint64_t received = 0;
    for (const auto& task : this->latest) {
        if (!isActive(task.state)) continue;
        active++;
        if (task.total > 0) {
            total += task.total;
            received += std::min(task.received, task.total);
        }
    }

    double speed = 0.0;
    for (const Row& row : this->rows) speed += row.speed;

    std::string summary;
    if (active > 0 && total > 0) {
        int percent = (int)((double)received * 100.0 / (double)total);
        if (percent > 100) percent = 100;
        summary = std::to_string(percent) + "%";
    }
    std::string speedText =
        speed >= 1.0 ? formatBytes((uint64_t)speed) + "/s" : std::string();
    if (!speedText.empty())
        summary = summary.empty() ? speedText : summary + "   " + speedText;

    setLabelTextIfChanged(this->activeSummary, this->lastSummary, summary);
}

const DownloadTask* DownloadPage::findTask(uint64_t id) const {
    for (const auto& task : this->latest)
        if (task.id == id) return &task;
    return nullptr;
}

bool DownloadPage::isSelected(uint64_t id) const {
    return std::find(this->selected.begin(), this->selected.end(), id) !=
           this->selected.end();
}

void DownloadPage::toggleSelect(uint64_t id) {
    auto it = std::find(this->selected.begin(), this->selected.end(), id);
    if (it != this->selected.end())
        this->selected.erase(it);
    else
        this->selected.push_back(id);
    this->refresh();
}

void DownloadPage::toggleSelectMode() {
    this->selecting = !this->selecting;
    this->selected.clear();
    this->rebuild();
    this->refresh();
}

void DownloadPage::runRowAction(uint64_t id) {
    const DownloadTask* task = this->findTask(id);
    if (!task) return;

    if (this->selecting) {
        this->toggleSelect(id);
        return;
    }

    if (task->kind == TransferKind::Download &&
        task->state == DownloadState::Done && !task->path.empty()) {
        MediaKind kind = localFileFor(*task).mediaKind();
        if (kind == MediaKind::Video || kind == MediaKind::Audio) {
            this->playLocal(*task, kind == MediaKind::Audio);
            return;
        }
        if (kind == MediaKind::Image) {
            brls::Box* viewer = new brls::Box(brls::Axis::COLUMN);
            viewer->setGrow(1);
            viewer->setFocusable(true);
            viewer->setHideHighlight(true);
            viewer->setBackgroundColor(nvgRGBA(0, 0, 0, 255));

            brls::Image* image = new brls::Image();
            image->setGrow(1);
            image->setScalingType(brls::ImageScalingType::FIT);
            image->setImageFromFile(task->path);
            viewer->addView(image);

            viewer->registerAction("", brls::BUTTON_B,
                                   [](brls::View*) -> bool {
                                       brls::Application::popActivity();
                                       return true;
                                   });
            brls::Application::pushActivity(new brls::Activity(viewer));
            return;
        }
        if (lowerExtension(task->name) == "zip" ||
            lowerExtension(task->path) == "zip") {
            this->confirmExtract(*task);
            return;
        }

        std::string extension = lowerExtension(task->name);
        if (extension.empty()) extension = lowerExtension(task->path);
        if (extension == "cbz" || extension == "cbr" || extension == "cb7") {
            brls::Application::pushActivity(
                new brls::Activity(new ComicReaderPage(task->path)));
            return;
        }
        if (extension == "epub" || extension == "txt" ||
            extension == "md" || extension == "markdown") {
            brls::Application::pushActivity(
                new brls::Activity(new TextReaderPage(task->path)));
            return;
        }
        if (extension == "pdf") {
#ifdef CLOUD_HAS_MUPDF
            brls::Application::pushActivity(
                new brls::Activity(new PdfViewerPage(task->path)));
#else
            brls::Application::notify("cloud/pdf/unsupported"_i18n);
#endif
            return;
        }
    }
    this->showDetails(id);
}

void DownloadPage::playLocal(const DownloadTask& task, bool audio) {
    MediaKind wanted = audio ? MediaKind::Audio : MediaKind::Video;
    std::string directory = directoryOf(task.path);
    auto provider = std::make_shared<LocalDriveProvider>();

    // Same-folder playback, mirroring the file list: the other finished
    // entries in this folder become the playlist.
    std::vector<DriveFile> playlist;
    size_t start = 0;
    // The folder name labels the album in the shelf's "recently played".
    std::string folderName = directory;
    const size_t slash = folderName.find_last_of("/\\");
    if (slash != std::string::npos) folderName = folderName.substr(slash + 1);
    for (const auto& other : this->latest) {
        if (other.state != DownloadState::Done || other.path.empty()) continue;
        if (directoryOf(other.path) != directory) continue;
        DriveFile file = localFileFor(other);
        if (file.mediaKind() != wanted) continue;
        if (file.parentName.empty()) file.parentName = folderName;
        if (other.id == task.id) start = playlist.size();
        playlist.push_back(std::move(file));
    }
    if (playlist.empty()) {
        playlist.push_back(localFileFor(task));
        if (playlist.back().parentName.empty())
            playlist.back().parentName = folderName;
        start = 0;
    } else if (!audio) {
        // Same episode ordering as the file list, so downloaded series play in
        // order too.
        const PlaylistOrder order = orderPlaylist(playlist, playlist[start].id);
        start = order.index;
        logPlaylistOrder("downloads", playlist, order.episodes);
    }

    brls::Application::pushActivity(new brls::Activity(
        new PlayerPage(provider, std::move(playlist), start, audio)));
}

void DownloadPage::confirmExtract(const DownloadTask& task) {
    if (task.path.empty()) return;
    std::string zipPath = task.path;
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* card = makePopupCard(46);

    brls::Label* title = new brls::Label();
    title->setText("cloud/download/extract"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Label* message = new brls::Label();
    message->setText("cloud/download/extract_confirm"_i18n);
    message->setFontSize(13);
    message->setMarginTop(10);
    message->setTextColor(theme["cloud/text_secondary"]);
    card->addView(message);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::FLEX_END);
    actions->setWidthPercentage(100);
    actions->setMarginTop(22);

    PillButton* cancel =
        new PillButton("cloud/files/action/cancel"_i18n, false, [] {
            brls::Application::popActivity();
        });
    actions->addView(cancel);

    // Start the extraction only once this popup has really left the activity
    // stack; pushing the progress activity before its deferred pop would make
    // the pop remove the wrong activity.
    PillButton* confirm = new PillButton(
        "cloud/download/extract"_i18n, false, [zipPath] {
            brls::Application::popActivity(
                brls::TransitionAnimation::NONE,
                [zipPath] { beginExtract(zipPath); });
        });
    confirm->dropTrailingMargin();
    actions->addView(confirm);

    card->addView(actions);
    presentPopup(card, confirm);
}

void DownloadPage::confirmDeleteSelected() {
    std::vector<uint64_t> ids = this->selected;
    if (ids.empty()) return;

    this->showConfirm(
        "cloud/download/delete"_i18n,
        "cloud/download/delete_selected_confirm"_i18n + " (" +
            std::to_string(ids.size()) + ")",
        "cloud/download/delete"_i18n, true, [ids] {
            for (uint64_t id : ids) DownloadManager::instance().remove(id);
        });
}

void DownloadPage::confirmClearFinished() {
    bool anyFinished = false;
    for (const auto& task : this->latest)
        if (!isActive(task.state)) {
            anyFinished = true;
            break;
        }
    if (!anyFinished) return;

    this->showConfirm("cloud/download/clear"_i18n,
                      "cloud/download/clear_confirm"_i18n,
                      "cloud/download/clear"_i18n, false, [] {
                          DownloadManager::instance().clearFinished();
                      });
}

brls::View* DownloadPage::activeTabItem() {
    brls::View* view = this;
    while (view) {
        if (auto* frame = dynamic_cast<AutoTabFrame*>(view)) {
            int index = frame->getActiveIndex();
            return index >= 0 ? frame->getItem(index) : nullptr;
        }
        view = view->getParent();
    }
    return nullptr;
}

void DownloadPage::showConfirm(const std::string& title,
                               const std::string& message,
                               const std::string& confirmText, bool danger,
                               std::function<void()> onConfirm) {
    presentConfirm(title, message, confirmText, danger, std::move(onConfirm));
}

void DownloadPage::showDetails(uint64_t id) {
    const DownloadTask* found = this->findTask(id);
    if (!found) return;
    DownloadTask task = *found;

    brls::Theme theme = brls::Application::getTheme();
    NVGcolor accent = theme["brls/accent"];

    brls::Box* card = makePopupCard(58);

    // Title and state pill.
    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::FLEX_START);
    header->setWidthPercentage(100);

    brls::Label* title = new brls::Label();
    title->setText(task.name);
    title->setFontSize(19);
    title->setTextColor(theme["cloud/text"]);
    title->setGrow(1);
    header->addView(title);

    brls::Box* pill = new brls::Box(brls::Axis::ROW);
    pill->setAlignItems(brls::AlignItems::CENTER);
    pill->setHeight(22);
    pill->setPadding(0, 9, 0, 9);
    pill->setMarginLeft(12);
    pill->setCornerRadius(11);
    pill->setBackgroundColor(withAlpha(stateColor(task.state), 0.14f));

    brls::Label* state = new brls::Label();
    state->setText(stateText(task.state));
    state->setFontSize(11.5f);
    state->setHeight(16);
    state->setTextColor(stateColor(task.state));
    pill->addView(state);
    header->addView(pill);
    card->addView(header);

    if (!task.provider.empty()) {
        brls::Label* provider = new brls::Label();
        provider->setText(task.provider);
        provider->setFontSize(12);
        provider->setHeight(18);
        provider->setMarginTop(6);
        provider->setTextColor(theme["cloud/text_secondary"]);
        card->addView(provider);
    }

    // Progress, using the same bar as the task cards.
    if (task.total > 0) {
        float progress = (float)((double)task.received / (double)task.total);
        if (task.state == DownloadState::Done) progress = 1.0f;

        ProgressBar* bar = new ProgressBar();
        bar->setHeight(6);
        bar->setMarginTop(16);
        bar->setWidthPercentage(100);
        bar->setTrack(theme["cloud/surface_alt"]);
        NVGcolor barColor = (task.state == DownloadState::Running ||
                             task.state == DownloadState::Queued)
                                ? accent
                                : stateColor(task.state);
        bar->setFill(barColor, withAlpha(barColor, 0.55f));
        bar->setProgress(progress);
        card->addView(bar);

        brls::Box* sizeRow = new brls::Box(brls::Axis::ROW);
        sizeRow->setAlignItems(brls::AlignItems::CENTER);
        sizeRow->setWidthPercentage(100);
        sizeRow->setMarginTop(8);

        brls::Label* size = new brls::Label();
        size->setText(formatBytes(task.received) + " / " +
                      formatBytes(task.total));
        size->setFontSize(12);
        size->setHeight(18);
        size->setGrow(1);
        size->setTextColor(theme["cloud/text_secondary"]);
        sizeRow->addView(size);

        brls::Label* percent = new brls::Label();
        percent->setText(std::to_string((int)(progress * 100.0f)) + "%");
        percent->setFontSize(12);
        percent->setHeight(18);
        percent->setTextColor(stateColor(task.state));
        sizeRow->addView(percent);
        card->addView(sizeRow);
    }

    if (!task.path.empty())
        addInfoRow(card, "cloud/download/path"_i18n, task.path,
                   theme["cloud/text"]);
    if (!task.error.empty())
        addInfoRow(card, "cloud/download/error"_i18n, transferErrorText(task),
                   stateColor(DownloadState::Failed));

    // Divider then the actions.
    brls::Box* divider = new brls::Box();
    divider->setHeight(1);
    divider->setWidthPercentage(100);
    divider->setMarginTop(16);
    divider->setBackgroundColor(theme["cloud/border"]);
    card->addView(divider);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::FLEX_END);
    actions->setWidthPercentage(100);
    actions->setMarginTop(16);

    PillButton* close =
        new PillButton("cloud/download/close"_i18n, false, [] {
            brls::Application::popActivity();
        });
    actions->addView(close);

    PillButton* remove =
        new PillButton("cloud/download/delete_record"_i18n, true, [id] {
            DownloadManager::instance().remove(id);
            brls::Application::popActivity();
        });
    actions->addView(remove);

    PillButton* primary = nullptr;
    if (isActive(task.state)) {
        primary = new PillButton("cloud/download/cancel"_i18n, false, [id] {
            DownloadManager::instance().cancel(id);
            brls::Application::popActivity();
        });
    } else if (task.retryable && (task.state == DownloadState::Failed ||
                                  task.state == DownloadState::Cancelled)) {
        // 面包屑：真机上这一下崩过，而崩在 retry() 里还是崩在之后的重建里，从
        // 崩溃报告分不出来（栈是扫描出来的，不可信）。留一行就能分出来。
        primary = new PillButton("cloud/download/retry"_i18n, false, [id] {
            TraceLog::instance().add("download: retry begin " +
                                     std::to_string(id));
            DownloadManager::instance().retry(id);
            TraceLog::instance().add("download: retry returned");
            brls::Application::popActivity();
        });
    }

    if (primary) {
        actions->addView(primary);
        primary->dropTrailingMargin();
    } else {
        remove->dropTrailingMargin();
    }

    card->addView(actions);
    presentPopup(card, primary ? (brls::View*)primary : (brls::View*)close);
}

}  // namespace cloud
