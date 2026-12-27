//
// cloud: in-app "Live TV" page (channels of the configured IPTV playlist).
//

#include "cloud/pages/local_file_picker.hpp"
#include "cloud/pages/tv_page.hpp"

#include <cctype>
#include <cstdio>
#include <ctime>
#include <functional>
#include <map>
#include <utility>
#include <vector>

#include "cloud/drive/drive_provider.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/ui/cover_image_view.hpp"
#include "cloud/ui/loading_spinner.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/logo_cache.hpp"
#include "cloud/util/error_log.hpp"
#include "cloud/util/live_lines.hpp"
#include "cloud/util/trace_log.hpp"
#include "cpr/async.h"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// First UTF-8 character of `text`: the placeholder glyph of a channel that
/// has no station logo in the playlist.
std::string firstGlyph(const std::string& text) {
    if (text.empty()) return std::string();
    unsigned char lead = (unsigned char)text[0];
    size_t length = lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
    if (length > text.size()) length = 1;
    return text.substr(0, length);
}

/// Minimal provider for a live stream: the player only asks for
/// downloadInfo(), everything else answers empty.
class LiveProvider : public DriveProvider {
public:
    explicit LiveProvider(std::string url) : url(std::move(url)) {}

    std::string id() const override { return "push"; }
    std::string name() const override { return "LAN"; }
    std::string rootId() const override { return "0"; }

    void loadCredentials() override {}
    bool isLoggedIn() const override { return true; }
    void logout() override {}

    void qrToken(std::function<void(const std::string&, const std::string&,
                                    const std::string&)> callback) override {
        callback("", "", "unsupported");
    }
    void qrPoll(const std::string&,
                std::function<void(QrStatus, const std::string&)>
                    callback) override {
        callback(QrStatus::Expired, "unsupported");
    }

    void accountInfo(
        std::function<void(const AccountInfo&, const std::string&)>
            callback) override {
        callback(AccountInfo{}, "");
    }

    void listFiles(const std::string&, int, int,
                   std::function<void(const std::vector<DriveFile>&, int,
                                      const std::string&)> callback) override {
        callback({}, 0, "");
    }

    void downloadInfo(
        const std::string&,
        std::function<void(const std::string&, const std::string&,
                           const std::string&)> callback) override {
        callback(this->url, "", "");
    }

    void videoStreams(
        const std::string&,
        std::function<void(const std::vector<VideoStream>&, const std::string&,
                           const std::string&)> callback) override {
        callback({}, "", "");
    }

    void makeDir(const std::string&, const std::string&,
                 SimpleCallback callback) override {
        callback("unsupported");
    }
    void rename(const std::string&, const std::string&,
                SimpleCallback callback) override {
        callback("unsupported");
    }
    void remove(const std::vector<std::string>&,
                SimpleCallback callback) override {
        callback("unsupported");
    }
    void move(const std::vector<std::string>&, const std::string&,
              SimpleCallback callback) override {
        callback("unsupported");
    }

private:
    std::string url;
};

/// 台标缓存文件：url 的哈希做文件名，长网址不必当文件名用。
}  // namespace

/// 频道浮层左栏里的一颗分组 pill。浮层盖在画面上，所以这里的配色是**写死的
/// 深色**（跟着主题走会在浅色主题下变成白底白字）。
class GroupPill : public brls::Box {
public:
    GroupPill(const std::string& title, bool selected,
              std::function<void()> callback)
        : callback(std::move(callback)), selected(selected) {
        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(38);
        this->setPadding(0, 14, 0, 14);
        this->setMarginBottom(6);
        this->setCornerRadius(19);
        this->setHighlightCornerRadius(19);
        this->setBorderColor(nvgRGB(143, 131, 255));
        this->setBorderThickness(0);
        this->setFocusable(true);
        // 焦点只由 accent 描边表达：borealis 自己那圈白色 highlight 压在深色
        // 面板上太抢眼。
        this->setHideHighlight(true);

        this->label = new brls::Label();
        this->label->setText(title);
        this->label->setFontSize(15);
        this->label->setHeight(20);
        this->label->setSingleLine(true);
        this->label->setGrow(1);
        this->addView(this->label);

        this->registerAction("", brls::BUTTON_A, [this](brls::View*) {
            if (this->callback) this->callback();
            return true;
        });
        this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                             [this](brls::View*) {
                                 if (this->onBack) this->onBack();
                                 return true;
                             });
        this->refreshStyle();
    }

    void setSelected(bool selected) {
        this->selected = selected;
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

    /// B on a pill closes the panel instead of leaving the TV.
    std::function<void()> onBack;

private:
    void refreshStyle() {
        const bool focused = this->isFocused();
        if (this->selected) {
            // 选中的分组是一颗实心 accent pill：电视家就是这么标当前位置的。
            this->setBackgroundColor(nvgRGB(143, 131, 255));
            this->setBorderThickness(0);
            this->label->setTextColor(nvgRGB(11, 14, 20));
            return;
        }
        this->setBackgroundColor(focused ? nvgRGBA(255, 255, 255, 26)
                                         : nvgRGBA(0, 0, 0, 0));
        this->setBorderThickness(focused ? 2.0f : 0.0f);
        this->label->setTextColor(focused ? nvgRGBA(255, 255, 255, 240)
                                          : nvgRGBA(255, 255, 255, 165));
    }

    std::function<void()> callback;
    brls::Label* label = nullptr;
    bool selected = false;
};

/// 频道浮层里的一行：台标 + 台名 + 线路数，焦点是一圈 accent 描边。
/// 同样写死深色配色 —— 浮层坐在画面上，不跟主题走。
class ChannelRow : public brls::Box {
public:
    ChannelRow(const std::string& name, const std::string& epgId, size_t lines,
               const std::string& logo, bool current,
               std::function<void()> callback)
        : callback(std::move(callback)), alive(std::make_shared<bool>(true)) {
        const NVGcolor accent = nvgRGB(143, 131, 255);

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(66);
        this->setPadding(0, 12, 0, 12);
        this->setMarginBottom(6);
        this->setCornerRadius(12);
        this->setHighlightCornerRadius(12);
        this->setBorderColor(accent);
        this->setBorderThickness(0);
        this->setFocusable(true);
        this->setHideHighlight(true);

        this->addView(this->tile(name, logo, accent));

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
        text->setShrink(1);
        text->setMarginLeft(12);

        brls::Label* title = new brls::Label();
        title->setText(name);
        title->setFontSize(16);
        title->setTextColor(current ? accent : nvgRGBA(255, 255, 255, 235));
        title->setHeight(21);
        title->setSingleLine(true);
        text->addView(title);

        brls::Label* detail = new brls::Label();
        detail->setFontSize(12);
        detail->setTextColor(nvgRGBA(255, 255, 255, 140));
        detail->setHeight(16);
        detail->setMarginTop(2);
        detail->setSingleLine(true);
        text->addView(detail);
        this->detail = detail;
        this->epgId = epgId;
        this->lines = lines;
        this->refreshSubtitle();

        this->addView(text);

        this->registerAction("cloud/tv/play"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 // 点台是这条链路上唯一没有兜底的地方：异常一路逃到
                                 // mainLoop 顶层就把整个 app 带走（崩溃栈正停在
                                 // 点台的回调里）。
                                 try {
                                     if (this->callback) this->callback();
                                 } catch (const std::exception& e) {
                                     ErrorLog::instance().write(
                                         std::string("tv: 点台异常: ") + e.what());
                                 } catch (...) {
                                     ErrorLog::instance().write("tv: 点台异常: 未知异常");
                                 }
                                 return true;
                             });
        this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                             [this](brls::View*) {
                                 if (this->onBack) this->onBack();
                                 return true;
                             });
        this->refreshStyle();
    }

    ~ChannelRow() override { *this->alive = false; }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

    /// 设计稿的选中行是一圈发光的描边。borealis 自带的 shadow 是黑投影，出不来
    /// accent 色，所以自己叠两层由外向内变实的描边冒充辉光；描边画在 view 边界
    /// 之外没问题 —— borealis 全程没有 per-view scissor（只有 drawHighlight 里
    /// 那句防御性的 nvgResetScissor）。
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (this->isFocused() && width > 0 && height > 0) {
            const float spread[2] = {5.0f, 2.5f};
            const unsigned char alpha[2] = {40, 96};
            for (int layer = 0; layer < 2; layer++) {
                const float grow = spread[layer];
                nvgBeginPath(vg);
                nvgRoundedRect(vg, x - grow, y - grow, width + grow * 2,
                               height + grow * 2, 12 + grow);
                nvgStrokeColor(vg, nvgRGBA(143, 131, 255, alpha[layer]));
                nvgStrokeWidth(vg, 3.0f);
                nvgStroke(vg);
            }
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

    /// B on a row closes the panel instead of leaving the TV.
    std::function<void()> onBack;

    /// 第二行写当前节目名。节目单是后台拉的，拉完调用方逐行调这个把文字回填 ——
    /// 整栏重建会把用户正在走的焦点拽回去，不值当。
    void refreshSubtitle() {
        // 有节目单就写节目名（设计稿要的是这个），没有才退回线路数：节目单只
        // 覆盖央视那几十个台，回落是常态。
        const IptvProgramme programme = epgNow(this->epgId);
        this->detail->setText(programme.title.empty()
                                  ? brls::getStr("cloud/tv/lines",
                                                 (int)this->lines)
                                  : programme.title);
    }

private:
    brls::Label* detail = nullptr;
    std::string epgId;
    size_t lines = 0;

private:
    /// 台标，没有台标就用首字徽章顶上：两种情况下这一行的高度都一样，
    /// 列表不会参差不齐。
    brls::View* tile(const std::string& name, const std::string& logo,
                     NVGcolor accent) {
        if (!logo.empty()) {
            CoverImageView* image = new CoverImageView();
            image->setWidth(46);
            image->setHeight(46);
            image->setCornerRadii(8, 8);
            // 台标是透明底的图形，裁剪填满会切掉两边，得整张缩进框里。
            image->setContain(true);
            image->setFillColor(nvgRGBA(255, 255, 255, 22));
            // 命中缓存就直接画上去，避免闪一下空块。
            const std::string cached = readCachedLogo(logo);
            if (!cached.empty()) {
                image->setImageData(cached);
            } else {
                auto alive = this->alive;
                fetchLogo(logo, [image, alive](const std::string& bytes) {
                    if (!*alive) return;
                    image->setImageData(bytes);
                });
            }
            return image;
        }
        brls::Box* badge = new brls::Box(brls::Axis::ROW);
        badge->setWidth(46);
        badge->setHeight(46);
        badge->setAlignItems(brls::AlignItems::CENTER);
        badge->setJustifyContent(brls::JustifyContent::CENTER);
        badge->setCornerRadius(8);
        badge->setBackgroundColor(
            nvgRGBA((unsigned char)(accent.r * 255),
                    (unsigned char)(accent.g * 255),
                    (unsigned char)(accent.b * 255), 38));
        brls::Label* glyph = new brls::Label();
        glyph->setText(firstGlyph(name));
        glyph->setFontSize(21);
        glyph->setTextColor(accent);
        glyph->setHeight(26);
        badge->addView(glyph);
        return badge;
    }

    void refreshStyle() {
        const bool focused = this->isFocused();
        this->setBackgroundColor(focused ? nvgRGBA(255, 255, 255, 26)
                                         : nvgRGBA(0, 0, 0, 0));
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::function<void()> callback;
    /// 台标是异步取的，回调到达时这一行可能已经被 clearViews() 释放。
    std::shared_ptr<bool> alive;
};

namespace {

std::string errorText(const std::string& error) {
    if (error == "cloud/tv/err_nosource")
        return brls::getStr("cloud/settings/tv_source_unset");
    if (error == "cloud/tv/err_unknown") return brls::getStr(error);
    return error;
}

/// clearViews() 释放子视图，而被释放的可能正拿着焦点。clearFocus() 把
/// currentFocus 摘掉（giveFocus 会对旧焦点调 onFocusLost()，悬空指针在那里取
/// parent 就崩），lastFocusedView 同理 —— getDefaultFocus() 会解引用它。
void dropFocusInside(brls::Box* box) {
    if (!box) return;
    for (brls::View* view = brls::Application::getCurrentFocus(); view;
         view = view->getParent()) {
        if (view != box) continue;
        box->setLastFocusedView(nullptr);
        brls::Application::clearFocus();
        return;
    }
}

}  // namespace

TvPage::~TvPage() { *this->alive = false; }

brls::View* TvPage::createContentView() {
    TraceLog::instance().add("tv: page opened");
    // 接着上次看：分组和频道都从配置里恢复，找不到就退回第一个。
    this->lastChannel =
        nxkit::Config::instance().getString("player.tv_last_channel");
    this->selectedGroup =
        (size_t)nxkit::Config::instance().getInt("player.tv_last_group", 0);

    // 电视家式的入口：画面是主体，没有"先看一页列表再进播放页"这一步。
    // 加载期间这一页是黑的；播放器一挂上就得把底色撤掉 —— NanoVG 是整帧结束
    // 才落笔的（Application::frame 里 nvgEndFrame 在所有 view 之后），不透明
    // 底色会盖在 mpv 的 GL blit 之上，画面就没了。
    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setBackgroundColor(nvgRGB(0, 0, 0));
    // 加载期间这一屏没有任何可聚焦的子视图，giveFocus(nullptr) 又什么都不做，
    // currentFocus 就留在上一页（设置页）的那一行上 —— 黑屏中间于是浮着一圈
    // 跟内容毫无关系的描边。让根节点自己接住焦点，并藏掉它的圈。
    root->setFocusable(true);
    root->setHideHighlight(true);
    this->rootView = root;

    // 加载中转一圈：比一行字更像"在干活"，也顺带把这一屏填满。
    this->spinner = new LoadingSpinner();
    static_cast<LoadingSpinner*>(this->spinner)
        ->setCaption("cloud/tv/loading"_i18n);
    this->spinner->setPositionType(brls::PositionType::ABSOLUTE);
    this->spinner->setPositionLeftPercentage(50);
    this->spinner->setPositionTopPercentage(50);
    this->spinner->setTranslationX(-42);
    this->spinner->setTranslationY(-42);
    root->addView(this->spinner);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    brls::sync([this] { brls::Application::giveFocus(this->rootView); });

    // The work happens off the UI thread, so the page paints right away with
    // the "loading" line instead of freezing on the http request.
    this->load(false);
    attachNowPlayingOverlay(root);
    return root;
}

void TvPage::load(bool forceRefresh) {
    if (this->loading) return;
    this->loading = true;
    if (this->spinner) {
        static_cast<LoadingSpinner*>(this->spinner)
            ->setCaption("cloud/tv/loading"_i18n);
        this->spinner->setVisibility(brls::Visibility::VISIBLE);
    }

    auto alive = this->alive;
    TraceLog::instance().add(std::string("tv: load force=") +
                             (forceRefresh ? "1" : "0"));
    cpr::async([this, alive, forceRefresh] {
        IptvSnapshot snapshot;
        try {
            snapshot = iptvSnapshot(forceRefresh);
        } catch (const std::exception& e) {
            // An exception escaping a pool thread ends the whole process, so
            // it is caught here and shown on the page instead.
            ErrorLog::instance().write(std::string("tv: 读取频道列表异常: ") +
                                       e.what());
            snapshot.error = e.what();
        } catch (...) {
            ErrorLog::instance().write("tv: 读取频道列表异常: 未知异常");
            snapshot.error = "cloud/tv/err_unknown";
        }
        brls::sync([this, alive, snapshot] {
            if (!*alive) return;
            this->loading = false;
            try {
                this->rebuild(snapshot);
            } catch (const std::exception& e) {
                ErrorLog::instance().write(std::string("tv: 建列表异常: ") +
                                           e.what());
            } catch (...) {
                ErrorLog::instance().write("tv: 建列表异常: 未知异常");
            }
        });
    });
}

void TvPage::rebuild(const IptvSnapshot& snapshot) {
    this->snapshotForGrid = snapshot;
    TraceLog::instance().add("tv: rebuild channels=" +
                             std::to_string(snapshot.channels.size()));

    if (!snapshot.error.empty()) {
        static_cast<LoadingSpinner*>(this->spinner)
            ->setCaption(errorText(snapshot.error));
        return;
    }

    // Groups keep the order in which they first appear. Same helper the share
    // page uses — the ordering used to be written twice and drifted.
    const IptvGrouping grouping = groupChannels(snapshot.channels);

    if (grouping.groups.empty()) {
        static_cast<LoadingSpinner*>(this->spinner)
            ->setCaption("cloud/tv/empty"_i18n);
        return;
    }

    this->groups = grouping.groups;
    this->members = grouping.members;
    // Keep the selected group across reloads; a fresh page starts on the
    // first one.
    if (this->selectedGroup >= this->groups.size()) this->selectedGroup = 0;

    // 画面先行：起播上次看的台（没有就播第一个），然后把频道浮层盖上去。
    this->startLastChannel();
    this->openChannelList();

    // 节目单是 7 MB 量级的一份 xml，不能压在起播这一帧上：先按线路数把列表画出
    // 来，后台拉完再逐行回填当前节目名。缓存里那份先顶着，所以多数时候行上直接
    // 就有节目名。
    if (epgNeedsFetch()) {
        TraceLog::instance().add("tv: guide stale, fetching");
        auto alive = this->alive;
        cpr::async([this, alive] {
            epgFetch();
            brls::sync([this, alive] {
                if (!*alive) return;
                for (ChannelRow* row : this->channelRows) row->refreshSubtitle();
            });
        });
    }
}

/// 起播上次的台；播放器还没起来时才建。浮层里的每一次选台都走
/// openChannelInPlayer()，在同一个播放器上原地换流，画面不中断。
void TvPage::startLastChannel() {
    if (this->livePlayer) return;
    for (size_t group = 0; group < this->members.size(); group++) {
        for (size_t index : this->members[group]) {
            const IptvChannel& channel = this->snapshotForGrid.channels[index];
            if (channel.name == this->lastChannel && !channel.urls.empty()) {
                this->selectedGroup = group;
                this->openChannel(channel);
                return;
            }
        }
    }
    for (size_t group = 0; group < this->members.size(); group++) {
        if (this->members[group].empty()) continue;
        const IptvChannel& channel =
            this->snapshotForGrid.channels[this->members[group].front()];
        if (channel.urls.empty()) continue;
        this->selectedGroup = group;
        this->openChannel(channel);
        return;
    }
}

/// 频道浮层的左栏：一组 pill，选中那颗是实心 accent。
void TvPage::buildGroupColumn() {
    dropFocusInside(this->groupList);
    this->groupPills.clear();
    this->groupList->clearViews();

    for (size_t index = 0; index < this->groups.size(); index++) {
        if (this->members[index].empty()) continue;
        GroupPill* pill = new GroupPill(
            this->groups[index].empty()
                ? brls::getStr("cloud/tv/ungrouped")
                : stripEmoji(this->groups[index]),
            index == this->selectedGroup, [this, index] {
                this->selectedGroup = index;
                for (size_t other = 0; other < this->groupPills.size(); other++)
                    this->groupPills[other]->setSelected(
                        other == this->selectedGroup);
                this->buildChannelColumn();
            });
        pill->onBack = [this] { this->closeChannelList(); };
        this->groupList->addView(pill);
        this->groupPills.push_back(pill);
    }

    // 重新拉一次播放列表：以前它是页面顶上的一个按钮，现在页面没有顶了，
    // 就挂在分组列表的末尾。频道源同理 —— 设置页那一节整节挪走了，改源就在
    // 看着频道列表的时候改。
    auto tail = [this](const std::string& title, std::function<void()> action) {
        GroupPill* pill = new GroupPill(title, false, std::move(action));
        pill->onBack = [this] { this->closeChannelList(); };
        this->groupList->addView(pill);
        this->groupPills.push_back(pill);
    };
    tail(brls::getStr("cloud/tv/refresh"), [this] { this->load(true); });
    tail(brls::getStr("cloud/tv/source"), [this] { this->editTvSource(); });
    tail(brls::getStr("cloud/tv/import"), [this] { this->importPlaylist(); });
}

/// 频道源：输一个 m3u 的 URL 或 sdmc: 路径。存完立刻重拉列表 —— 用户就在
/// 这个浮层里，列表不更新会以为没生效。
void TvPage::editTvSource() {
    brls::Application::getImeManager()->openForText(
        [this](std::string typed) {
            iptvSetSource(typed);
            this->load(true);
        },
        brls::getStr("cloud/tv/source"),
        brls::getStr("cloud/tv/source_hint"), 512, iptvSource());
}

/// 从 SD 卡挑一个 .m3u，省得手输路径。
void TvPage::importPlaylist() {
    brls::Application::pushActivity(new LocalFilePickerPage(
        [this](const std::vector<std::string>& paths) {
            if (paths.empty()) return;
            iptvSetSource(paths[0]);
            this->load(true);
        },
        std::string("sdmc:/"), brls::getStr("cloud/tv/import"), std::string(),
        true));
}

/// 频道浮层的右栏：当前分组的频道行，焦点落在上次看的那个台上。
void TvPage::buildChannelColumn() {
    if (!this->channelList) return;
    dropFocusInside(this->channelList);
    this->channelRows.clear();
    this->channelList->clearViews();

    const std::vector<size_t>& indexes =
        this->selectedGroup < this->members.size()
            ? this->members[this->selectedGroup]
            : std::vector<size_t>{};
    this->currentChannelIndexes = indexes;
    TraceLog::instance().add("tv: list group=" +
                             std::to_string(this->selectedGroup) + " channels=" +
                             std::to_string(indexes.size()));

    // 选中行跟着画面走：播的是哪个台，焦点和 accent 高亮就落在哪一行。以前是拿
    // config 里的 player.tv_last_channel 猜，猜错（换源之后那个台没了、或它没有
    // 线路）就跟画面上播的对不上。
    const std::string playing =
        this->livePlayer ? this->livePlayer->fileName() : std::string();

    ChannelRow* target = nullptr;
    for (size_t index : indexes) {
        const IptvChannel& channel = this->snapshotForGrid.channels[index];
        const bool current = !playing.empty() && channel.name == playing;
        ChannelRow* row = new ChannelRow(
            channel.name, channel.epgId, channel.urls.size(), channel.logo,
            current, [this, channel] {
                this->openChannel(channel);
                this->closeChannelList();
            });
        row->onBack = [this] { this->closeChannelList(); };
        this->channelList->addView(row);
        this->channelRows.push_back(row);
        if (!target) target = row;
        if (current) target = row;
    }
    if (target) {
        ChannelRow* focus = target;
        brls::sync([focus] { brls::Application::giveFocus(focus); });
    }
}

void TvPage::openChannel(const IptvChannel& channel) {
    if (channel.urls.empty()) return;
    TraceLog::instance().add("tv: tap " + channel.name + " lines=" +
                             std::to_string(channel.urls.size()));
    tvRecordWatched(channel, (int)this->selectedGroup);
    this->lastChannel = channel.name;
    // 播放器已经在跑了就在它上面原地换流：画面不中断，也就不用再推一层页面。
    if (this->livePlayer) {
        this->openChannelInPlayer(channel);
        return;
    }
    // "电视家" behaviour: the tap plays a line at once, no line sheet and no
    // waiting for the speed probe. A dead mirror is handled by the player's own
    // line fallback, and upgradeLiveLine() promotes a faster one in the
    // background. 起播落在「这个台上次播通的那条」上，不是第一条 —— 否则慢的那条
    // 每次打开都得重新等一遍测速。
    const size_t line = tvLastLine(channel.name, channel.urls.size());
    this->play(channel.name, channel.urls[line], channel.urls, line);
    TraceLog::instance().add("tv: play returned");
    if (channel.urls.size() > 1) this->upgradeLiveLine(channel);
    TraceLog::instance().add("tv: probe started");
}

/// Like openChannel, but the player already exists (L / R channel switch):
/// the page restarts itself right away, so no new activity is pushed and the
/// switch feels instant.
void TvPage::openChannelInPlayer(const IptvChannel& channel) {
    if (channel.urls.empty()) return;
    PlayerPage* page = this->livePlayer;
    if (!page) return;
    const size_t line = tvLastLine(channel.name, channel.urls.size());
    page->setStatus("cloud/player/loading"_i18n);
    page->setLiveLines(channel.urls, line);
    page->playChannelUrl(channel.name, channel.urls[line]);
    TraceLog::instance().add("tv: switch -> " + channel.name);
    if (channel.urls.size() > 1) this->upgradeLiveLine(channel);
}

/// Measures the mirrors of the channel that is on screen and moves the player
/// to the fastest one when the line it started on is too slow. Probing runs on
/// the cpr worker pool, one line after the other: a bare std::thread per tap
/// asks the (nearly full) process heap for a fresh stack every single time, and
/// that is where the app used to die.
void TvPage::upgradeLiveLine(const IptvChannel& channel) {
    PlayerPage* page = this->livePlayer;
    if (!page) return;
    cpr::async([this, page, channel] {
        std::vector<double> speeds;
        try {
            speeds = probeLiveLines(channel.urls);
        } catch (...) {
            ErrorLog::instance().write("tv: 线路测速异常，保留当前线路");
            return;
        }
        if (speeds.size() < channel.urls.size()) return;
        size_t best = 0;
        for (size_t i = 1; i < speeds.size(); i++)
            if (speeds[i] > speeds[best]) best = i;
        // 300 KB/s covers a 1080p live stream: a restart in the middle of
        // a programme is worse than staying on a slightly slower line.
        constexpr double kGoodEnough = 300.0;
        if (best == 0 || speeds[0] >= kGoodEnough) return;
        brls::sync([this, page, channel, best] {
            // The user may have switched to another channel meanwhile.
            if (page->fileName() != channel.name) return;
            page->setLiveLines(channel.urls, best);
            page->playChannelUrl(channel.name, channel.urls[best]);
            // 换成功的这条记下来，下次打开直接用它。
            tvRecordLine(channel.name, best);
            TraceLog::instance().add("tv: 换到更快的线路 " +
                                     std::to_string(best + 1));
        });
    });
}

void TvPage::play(const std::string& name, const std::string& url,
                  const std::vector<std::string>& lines, size_t index) {
    auto provider = std::make_shared<LiveProvider>(url);

    DriveFile file;
    file.id = url;
    file.name = name;
    file.providerId = "push";
    file.provider = "LAN";

    std::vector<DriveFile> playlist;
    playlist.push_back(file);
    TraceLog::instance().add("tv: create player " + name);
    PlayerPage* page = nullptr;
    try {
        page = new PlayerPage(provider, std::move(playlist), 0, false);
    } catch (const std::exception& e) {
        ErrorLog::instance().write(std::string("tv: 播放页创建失败: ") + e.what());
        brls::Application::notify(e.what());
        return;
    } catch (...) {
        ErrorLog::instance().write("tv: 播放页创建失败: 未知异常");
        return;
    }
    TraceLog::instance().add("tv: player created");
    page->setLiveLines(lines, index);
    // L / R on the player switch the channel: hand the position inside the
    // current group's channel list back so the player can restart itself on
    // the neighbouring channel.
    page->setLiveChannels([this](int step) { this->switchLiveChannel(step); });
    page->setLiveChannelList([this] { this->openChannelList(); });
    page->onLiveLinePicked = [this](size_t index) {
        tvRecordLine(this->lastChannel, index);
    };
    this->livePlayer = page;
    // 播放器是这一页的子视图，不是新推的一层 activity：状态栏和频道浮层才能
    // 稳稳地压在画面之上（新 activity 还得 override isTranslucent 才透得出画面）。
    page->setChromeLayer(this->buildChrome());
    this->rootView->addView(page);
    // 画面顶上来了，底色必须撤掉，否则整帧结束时它盖住视频（见上面注释）。
    this->rootView->setBackgroundColor(nvgRGBA(0, 0, 0, 0));
    if (this->spinner)
        this->spinner->setVisibility(brls::Visibility::GONE);
    brls::Application::giveFocus(page);
    TraceLog::instance().add("tv: player attached");
}

/// 播放器之上的自定义层：右上角的 ●直播 + 时钟，和频道浮层（左栏分组 pill +
/// 右栏频道行）。两者都是播放器的子视图，所以必定盖在画面之上；配色写死深色，
/// 不跟主题走。
brls::View* TvPage::buildChrome() {
    brls::Box* chrome = new brls::Box(brls::Axis::COLUMN);
    chrome->setPositionType(brls::PositionType::ABSOLUTE);
    chrome->setPositionLeft(0);
    chrome->setPositionTop(0);
    chrome->setWidthPercentage(100);
    chrome->setHeightPercentage(100);
    chrome->setFocusable(false);

    // 右上角只剩这两颗胶囊：台标和台名去掉了 —— 频道名在浮层里就看得到，画面上
    // 再摆一份是重复。胶囊靠右，所以整条横跨但内容贴到 FLEX_END。
    this->statusBar = new brls::Box(brls::Axis::ROW);
    this->statusBar->setPositionType(brls::PositionType::ABSOLUTE);
    this->statusBar->setPositionLeft(32);
    this->statusBar->setPositionTop(24);
    this->statusBar->setPositionRight(32);
    this->statusBar->setHeight(52);
    this->statusBar->setAlignItems(brls::AlignItems::CENTER);
    this->statusBar->setJustifyContent(brls::JustifyContent::FLEX_END);
    this->statusBar->setFocusable(false);
    chrome->addView(this->statusBar);
    this->buildStatusChips();

    this->channelPanel = new brls::Box(brls::Axis::ROW);
    this->channelPanel->setPositionType(brls::PositionType::ABSOLUTE);
    this->channelPanel->setPositionLeft(40);
    // 撑满屏幕、上下各留 3%（720p 上约 22 px）：固定 500 高的卡片浮在 720 的屏
    // 上，底下空着一大条，看着像没画完。
    this->channelPanel->setPositionTopPercentage(3.0f);
    this->channelPanel->setWidth(470);
    this->channelPanel->setHeightPercentage(94.0f);
    this->channelPanel->setPadding(16);
    this->channelPanel->setCornerRadius(20);
    this->channelPanel->setBackgroundColor(nvgRGBA(12, 14, 20, 214));
    this->channelPanel->setVisibility(brls::Visibility::GONE);

    brls::ScrollingFrame* groups = new brls::ScrollingFrame();
    groups->setGrow(0);
    groups->setShrink(0);
    groups->setWidth(158);
    this->groupList = new brls::Box(brls::Axis::COLUMN);
    this->groupList->setGrow(1);
    groups->setContentView(this->groupList);
    this->channelPanel->addView(groups);

    brls::ScrollingFrame* channels = new brls::ScrollingFrame();
    channels->setGrow(1);
    channels->setMarginLeft(12);
    this->channelList = new brls::Box(brls::Axis::COLUMN);
    this->channelList->setGrow(1);
    channels->setContentView(this->channelList);
    this->channelPanel->addView(channels);

    chrome->addView(this->channelPanel);
    return chrome;
}

/// 顶部状态栏：台标 / 台名 / ● 直播 / 时钟。常驻，跟设计稿一样一直挂在画面顶
/// 上；换台时重建一次，好让台标和台名跟着变。
/// 右上角那两颗胶囊：●直播 + 时钟。内容是静态的，建一次就够 —— 换台不改它们
/// （频道名在浮层里看得到），所以 openChannel() 那几处重建全去掉了，顺带也不会
/// 再叠出多条时钟 delay 链。
void TvPage::buildStatusChips() {
    if (!this->statusBar) return;

    // ● 直播：红点 + 文字，胶囊底。
    brls::Box* liveChip = new brls::Box(brls::Axis::ROW);
    liveChip->setAlignItems(brls::AlignItems::CENTER);
    liveChip->setHeight(34);
    liveChip->setPadding(0, 14, 0, 14);
    liveChip->setCornerRadius(17);
    liveChip->setBackgroundColor(nvgRGBA(0, 0, 0, 150));
    brls::Label* dot = new brls::Label();
    dot->setText("●");
    dot->setFontSize(12);
    dot->setTextColor(nvgRGB(255, 77, 79));
    dot->setHeight(16);
    dot->setMarginRight(6);
    liveChip->addView(dot);
    brls::Label* liveText = new brls::Label();
    liveText->setText("cloud/tv/live"_i18n);
    liveText->setFontSize(15);
    liveText->setTextColor(nvgRGBA(255, 255, 255, 225));
    liveText->setHeight(20);
    liveChip->addView(liveText);
    this->statusBar->addView(liveChip);

    brls::Box* clock = new brls::Box(brls::Axis::ROW);
    clock->setAlignItems(brls::AlignItems::CENTER);
    clock->setHeight(34);
    clock->setPadding(0, 14, 0, 14);
    clock->setMarginLeft(10);
    clock->setCornerRadius(17);
    clock->setBackgroundColor(nvgRGBA(0, 0, 0, 150));
    brls::Label* clockText = new brls::Label();
    clockText->setFontSize(15);
    clockText->setTextColor(nvgRGBA(255, 255, 255, 200));
    clockText->setHeight(20);
    clock->addView(clockText);
    this->statusBar->addView(clock);
    this->clockText = clockText;

    this->tickClock();
}

/// 时钟每 20 秒走一次。胶囊常驻，所以这条链一直续到这一页销毁（每次查
/// alive —— 20 秒足够用户退出看电视页）。
void TvPage::tickClock() {
    if (!this->clockText) return;
    const time_t now = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);
    char buffer[8];
    snprintf(buffer, sizeof(buffer), "%02d:%02d", local.tm_hour, local.tm_min);
    this->clockText->setText(buffer);
    // 这一次跳转必须查 alive：20 秒足够用户退出看电视页，届时 this 已经没了，
    // 照着它读成员就是崩溃（崩溃栈正停在 tickClock 里）。
    auto alive = this->alive;
    brls::delay(20000, [this, alive] {
        if (!*alive) return;
        this->tickClock();
    });
}

/// Y in the player: the channel list opens as a panel on top of the picture.
void TvPage::openChannelList() {
    if (!this->livePlayer || !this->channelPanel) return;
    this->buildGroupColumn();
    this->buildChannelColumn();
    this->channelPanel->setVisibility(brls::Visibility::VISIBLE);
}

/// B / A on a channel row: the panel closes and the focus goes back to the
/// player, which keeps playing underneath the whole time.
void TvPage::closeChannelList() {
    if (!this->channelPanel) return;
    this->channelPanel->setVisibility(brls::Visibility::GONE);
    if (this->livePlayer) brls::Application::giveFocus(this->livePlayer);
}

/// L / R in the player: restart the (single) PlayerPage on the neighbouring
/// channel instead of pushing a new page, so switching feels instant.
void TvPage::switchLiveChannel(int step) {
    if (this->currentChannelIndexes.empty()) return;
    const size_t count = this->currentChannelIndexes.size();
    // The player's playlist holds exactly the opened channel; find it by name
    // so the walk continues from where the user actually is.
    size_t from = 0;
    if (this->livePlayer) {
        const std::string name = this->livePlayer->fileName();
        for (size_t i = 0; i < count; i++) {
            const IptvChannel& channel =
                this->snapshotForGrid.channels[this->currentChannelIndexes[i]];
            if (channel.name == name) {
                from = i;
                break;
            }
        }
    }
    // Two channels of one group can share a name; match the url too so the
    // walk continues from the line that is actually playing.
    if (this->livePlayer) {
        const std::string playingUrl = this->livePlayer->playingUrl();
        for (size_t i = 0; i < count; i++) {
            const IptvChannel& channel =
                this->snapshotForGrid.channels[this->currentChannelIndexes[i]];
            for (const std::string& line : channel.urls) {
                if (line == playingUrl) {
                    from = i;
                    break;
                }
            }
        }
    }
    const size_t next = (from + count + (step > 0 ? 1 : count - 1)) % count;
    if (next == from) return;

    const IptvChannel& channel =
        this->snapshotForGrid.channels[this->currentChannelIndexes[next]];
    if (this->livePlayer) this->openChannelInPlayer(channel);
    // L / R 换台也是一次「看了这个台」：不写回 config，下次进入还会落回旧台，
    // 浮层的选中行也跟着错。
    tvRecordWatched(channel, (int)this->selectedGroup);
    this->lastChannel = channel.name;
}

}  // namespace cloud
