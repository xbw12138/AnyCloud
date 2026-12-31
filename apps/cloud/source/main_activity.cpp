//
// cloud: main activity with the file browser and profile tabs.
//

#include "cloud/main_activity.hpp"

#include "cloud/util/keep_awake.hpp"

#include <cpr/async.h>

#include <chrono>

#include <cstdlib>
#include <ctime>
#include <functional>
#include <memory>
#include <vector>

#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/favorites_store.hpp"
#include "cloud/drive/listening_store.hpp"
#include "cloud/drive/music_session.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/pages/downloads_page.hpp"
#include "cloud/pages/file_list_page.hpp"
#include "cloud/pages/profile_page.hpp"
#include "cloud/pages/recent_page.hpp"
#include "cloud/ui/boot_splash.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/ui/perf_overlay.hpp"
#include "cloud/ui/status_bar.hpp"
#include "cloud/update_check.hpp"
#include "cloud/util/analytics.hpp"
#include "cloud/util/announcement.hpp"
#include "cloud/util/book_library.hpp"
#include "cloud/util/sd_share.hpp"
#include "cloud/util/time_sync.hpp"
#include "cloud/util/trace_log.hpp"
#include "nxkit/config.hpp"
#include "nxkit/ui/auto_tab_frame.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

// Recent(0) / files(1) / favorites(2) / downloads(3) / profile(4); the
// history and favorites tabs can hide when empty.
constexpr int kDownloadsTabIndex = 3;

AutoTabFrame* gTabs = nullptr;
AutoSidebarItem* gRecentTab = nullptr;
RecentPage* gRecentPage = nullptr;
AutoSidebarItem* gFavoritesTab = nullptr;
std::shared_ptr<bool> gTabsAlive = std::make_shared<bool>(true);

/// Drive name pill pinned to the right end of the tab bar. It is a passive
/// indicator; switching lives on the profile page.
class ProviderBadge : public brls::Box {
public:
    ProviderBadge() {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(34);
        this->setPadding(0, 16, 0, 16);
        this->setCornerRadius(17);
        this->setBackgroundColor(theme["cloud/surface_alt"]);

        this->label = new brls::Label();
        this->label->setFontSize(14);
        this->label->setTextColor(theme["cloud/text_secondary"]);
        this->label->setHeight(18);
        this->addView(this->label);
    }

    void setText(const std::string& text) { this->label->setText(text); }

private:
    brls::Label* label = nullptr;
};

ProviderBadge* gProviderBadge = nullptr;

/// Bottom-centred toast of the shell. borealis' Application::notify() is a stub
/// in this fork, so anything that wants a toast goes through showAppToast().
brls::Box* gToastHost = nullptr;
brls::Label* gToastLabel = nullptr;
int gToastToken = 0;

/// The intro hands the focus back to the shell when it ends. A dialog pushed
/// before that moment loses the focus and cannot be picked, so startup dialogs
/// (announcement / update) are queued until the intro is gone.
bool gIntroActive = false;
std::vector<std::function<void()>> gIntroQueue;

void afterIntro(std::function<void()> action) {
    if (!gIntroActive) {
        action();
        return;
    }
    gIntroQueue.push_back(std::move(action));
}

void finishIntro() {
    gIntroActive = false;
    std::vector<std::function<void()>> queue;
    queue.swap(gIntroQueue);
    for (auto& action : queue) {
        // Defer one frame: the intro is still being removed from the tree
        // when this runs, and a dialog must be pushed on a clean focus.
        brls::sync([action = std::move(action)] { action(); });
    }
}

/// "Remind me later": keep the announcement unseen for N days.
void snoozeAnnouncement(const Announcement& announcement, int days) {
    auto& config = nxkit::Config::instance();
    config.setString("announce.snoozeId", std::to_string(announcement.id));
    config.setString("announce.snoozeUntil",
                     std::to_string((long long)time(nullptr) +
                                    (long long)days * 86400));
    config.save();
}

/// The dialog only has two buttons, so the delay is picked from a second list.
void showSnoozeMenu(const Announcement& announcement) {
    std::vector<std::string> options = {
        brls::getStr("cloud/announcement/snooze_1d"),
        brls::getStr("cloud/announcement/snooze_3d"),
        brls::getStr("cloud/announcement/snooze_7d")};
    brls::Application::pushActivity(new brls::Activity(new brls::Dropdown(
        brls::getStr("cloud/announcement/later"), options,
        [announcement](int choice) {
            if (choice < 0) return;
            snoozeAnnouncement(announcement, choice == 0 ? 1 : (choice == 1 ? 3 : 7));
        })));
}

/// Announcement dialog: wide label so long paragraphs wrap instead of running
/// off the dialog (the stock text dialog does not constrain its label).
void showAnnouncementDialog(const Announcement& announcement) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* content = new brls::Box(brls::Axis::COLUMN);
    content->setWidth(720);
    content->setPadding(26, 34, 26, 34);
    content->setAlignItems(brls::AlignItems::STRETCH);

    brls::Label* title = new brls::Label();
    title->setText(announcement.title);
    title->setFontSize(22);
    title->setTextColor(theme["cloud/text"]);
    title->setWidthPercentage(100);
    title->setSingleLine(false);
    content->addView(title);

    brls::Label* body = new brls::Label();
    body->setText(announcement.body);
    body->setFontSize(16);
    body->setLineHeight(1.5f);
    body->setTextColor(theme["cloud/text"]);
    body->setWidthPercentage(100);
    body->setSingleLine(false);
    body->setMarginTop(14);
    content->addView(body);

    brls::Dialog* dialog = new brls::Dialog(content);
    dialog->addButton(brls::getStr("cloud/announcement/later"), [announcement] {
        showSnoozeMenu(announcement);
    });
    dialog->addButton(brls::getStr("cloud/announcement/ok"), [announcement] {
        auto& config = nxkit::Config::instance();
        config.setString("announce.lastId", std::to_string(announcement.id));
        config.remove("announce.snoozeId");
        config.remove("announce.snoozeUntil");
        config.save();
    });
    dialog->open();
}

/// Shows the latest published announcement once per device: the last id that
/// was displayed is kept in config.json, so re-opening the app stays quiet.
void checkAnnouncement() {
    fetchAnnouncement([](bool ok, const Announcement& announcement,
                         const std::string& error) {
        (void)error;
        if (!ok || announcement.id == 0 || announcement.title.empty()) return;

        auto& config = nxkit::Config::instance();
        const std::string seen = config.getString("announce.lastId", "0");
        const uint64_t lastId = (uint64_t)std::strtoull(seen.c_str(), nullptr, 10);
        if (announcement.id <= lastId) return;

        // "Remind me later" was picked for this very announcement and the
        // delay has not elapsed yet.
        if (config.getString("announce.snoozeId", "0") ==
            std::to_string(announcement.id)) {
            const uint64_t until = (uint64_t)std::strtoull(
                config.getString("announce.snoozeUntil", "0").c_str(), nullptr,
                10);
            if ((uint64_t)time(nullptr) < until) return;
        }

        brls::sync([announcement] { showAnnouncementDialog(announcement); });
    });
}

}  // namespace

void focusDownloadsTab() {
    if (!gTabs) return;
    // Moves the cursor onto the tab button; the focus event is what swaps the
    // page underneath, so the new content is only there once this returns.
    gTabs->focusTab(kDownloadsTabIndex);
    // The folder picker that started the transfer is popped right after its
    // callback. Its pop restores the old grid's focus, so wait until the tab
    // frame is the top activity again before handing the stick to the list.
    auto tries = std::make_shared<int>(0);
    auto focus = std::make_shared<std::function<void()>>();
    *focus = [tries, focus] {
        if (!gTabs) return;
        auto stack = brls::Application::getActivitiesStack();
        if (stack.empty() || stack.back() != gTabs->getParentActivity()) {
            if ((*tries)++ < 40) brls::sync(*focus);
            return;
        }
        if (auto* page = dynamic_cast<DownloadPage*>(gTabs->getActiveTab()))
            page->focusFirstRow();
    };
    brls::sync(*focus);
}

void refreshProviderBadge() {
    if (!gProviderBadge) return;
    auto provider = DriveManager::instance().current();
    gProviderBadge->setText(provider ? provider->name() : "");
}

void showAppToast(const std::string& text) {
    if (!gToastHost || !gToastLabel) return;
    gToastLabel->setText(text);
    gToastHost->setVisibility(brls::Visibility::VISIBLE);

    // A newer toast must not be hidden by an older timer.
    const int token = ++gToastToken;
    brls::delay(2600, [token] {
        if (token != gToastToken || !gToastHost) return;
        gToastHost->setVisibility(brls::Visibility::GONE);
    });
}

static AutoSidebarItem* addTab(AutoTabFrame* tabs, const std::string& label,
                               const std::string& pageKey,
                               TabViewCreator creator) {
    AutoSidebarItem* item = new AutoSidebarItem();
    // Plain items take the active background colour, so the current section is
    // a single accent pill instead of a heavy tab bar.
    item->setTabStyle(AutoTabBarStyle::PLAIN);
    item->setLabel(label);
    item->setHeight(40);
    item->setCornerRadius(20);
    item->setHighlightCornerRadius(20);
    item->setPadding(0, 22, 0, 22);
    item->setMargins(0, 3, 0, 3);
    // PV: one event per tab activation (the first tab fires during addTab).
    item->getActiveEvent()->subscribe(
        [pageKey](brls::View*) { reportUsage("page", pageKey); });
    tabs->addTab(item, std::move(creator));
    return item;
}

bool recentTabWanted() {
    // 这个每秒问一次，所以只取 bool，不整份拷贝三个库 —— 书架那个就有 120 KB。
    if (RecentStore::instance().hasVideo()) return true;
    if (ListeningStore::instance().hasAlbums()) return true;
    return !BookLibrary::instance().empty();
}

bool favoritesTabWanted() {
    return !FavoritesStore::instance().items().empty();
}

void updateHistoryTabs();

/// 书架标签默认按库里已有书籍显示。全新设备上 books.json 还是空的，书架页
/// 又是按需创建，导致标签永远不出现、也无法触发扫描；这里在后台补一次。
bool gBooksScanStarted = false;

void startInitialBookScan() {
    if (gBooksScanStarted) return;
    if (!BookLibrary::instance().snapshot().empty()) return;
    gBooksScanStarted = true;
    cpr::async([] {
        BookLibrary::instance().rescan();
        brls::sync([] {
            if (*gTabsAlive) updateHistoryTabs();
        });
    });
}

/// 视频 / 专辑 / 书架都会收进「最近」页；三者都没有记录时主标签隐藏。
void updateHistoryTabs() {
    if (!gTabs) return;

    // 先让页面收起空分类的二级标签，再决定主标签是否还有内容。
    if (gRecentPage) gRecentPage->refreshSubtabs();

    if (gRecentTab)
        gRecentTab->setVisibility(recentTabWanted()
                                      ? brls::Visibility::VISIBLE
                                      : brls::Visibility::GONE);

    if (gFavoritesTab)
        gFavoritesTab->setVisibility(favoritesTabWanted()
                                         ? brls::Visibility::VISIBLE
                                         : brls::Visibility::GONE);

    // 历史被清空时当前标签可能刚被隐藏，切到第一个可见标签。
    const int active = gTabs->getActiveIndex();
    AutoSidebarItem* current =
        active >= 0 ? gTabs->getTab((size_t)active) : nullptr;
    if (!current || current->getVisibility() == brls::Visibility::VISIBLE)
        return;
    for (size_t i = 0; i < gTabs->getTabCount(); i++) {
        AutoSidebarItem* candidate = gTabs->getTab(i);
        if (candidate &&
            candidate->getVisibility() == brls::Visibility::VISIBLE) {
            gTabs->focusTab((int)i);
            break;
        }
    }
}

void scheduleHistoryTabRefresh() {
    brls::delay(1000, [] {
        if (!*gTabsAlive) return;
        // 只在主界面轮询，避免在播放器 / 阅读器里悄悄切换标签。
        if (gTabs && brls::Application::getActivitiesStack().size() <= 1)
            updateHistoryTabs();
        scheduleHistoryTabRefresh();
    });
}

void MainActivity::onResume() {
    brls::Activity::onResume();
    // 回来就把防息屏锁拿回去：挂起期间放开过（见 onPause），这把锁是进程级的，
    // 拿回来之后前台才照旧不息屏。
    cloud::keepAwake("foreground");
    TraceLog::instance().add("resume: onResume");
    brls::delay(0, [] { TraceLog::instance().add("resume: first iteration"); });
}

void MainActivity::onPause() {
    brls::Activity::onPause();
    // 挂起时放开防息屏锁。appletSetMediaPlaybackState 是进程级的一个开关，拿着
    // 它挂起等于告诉系统「这人还在播」—— 真机上按 HOME 之后停在 home 页不动、
    // 下载完才恢复，嫌疑就在 suspend/resume 这个窗口上。挂起期间屏幕本来就黑，
    // 锁没有持有者需要它。
    cloud::releaseAwake("foreground");
    TraceLog::instance().add("pause: onPause");
}

MainActivity::~MainActivity() {
    *gTabsAlive = false;
    gTabs = nullptr;
    gRecentTab = nullptr;
    gRecentPage = nullptr;
    gFavoritesTab = nullptr;
}

void MainActivity::startLoopHeartbeat() {
    // 主循环心跳：距上一笔超过 2 秒才记一笔，平时不吵。
    //
    // 「按 home 卡住」那次，输入还在用、定时器也在跑，唯独画面不动 —— 说明循环
    // 活着、卡的是渲染。但这两种在画面上看起来一模一样，日志里得分得开：心跳停
    // = 整条循环停在那一笔里；心跳在走而画面没动 = 只是渲染没刷新。
    brls::Application::getRunLoopEvent()->subscribe([] {
        static std::chrono::steady_clock::time_point last;
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if (last.time_since_epoch().count() == 0 ||
            std::chrono::duration<double>(now - last).count() > 2.0) {
            last = now;
            TraceLog::instance().add("loop: heartbeat");
        }
    });
}

brls::View* MainActivity::createContentView() {
    brls::Theme theme = brls::Application::getTheme();
    *gTabsAlive = true;
    startLoopHeartbeat();

    const bool showSplash =
        nxkit::Config::instance().getBool("ui.boot_splash", true);
    gIntroActive = showSplash;
    gIntroQueue.clear();

    AutoTabFrame* tabs = new AutoTabFrame();
    // Minimal top navigation: the home screen owns the rest of the display.
    tabs->setSideBarPosition(AutoTabBarPosition::TOP);
    // 空的历史标签不会显示，落在第一个有内容的标签上。
    tabs->setDefaultTabIndex(recentTabWanted() ? 0 : 1);
    tabs->setFontSize(17);
    tabs->setBackgroundColor(theme["cloud/bg"]);

    brls::Box* bar = tabs->getSidebar();
    bar->setBackgroundColor(theme["cloud/bg"]);
    bar->setHeight(72);
    bar->setPadding(18, 56, 4, 56);
    bar->setLineColor(theme["cloud/border"]);
    bar->setLineBottom(1);

    tabs->setItemActiveBackgroundColor(theme["brls/accent"]);
    tabs->setItemActiveTextColor(nvgRGB(255, 255, 255));
    tabs->setItemDefaultBackgroundColor(nvgRGBA(0, 0, 0, 0));

    gRecentTab = addTab(tabs, "cloud/tab/recent"_i18n, "recent", [] {
        auto* page = new RecentPage();
        gRecentPage = page;
        return page;
    });
    addTab(tabs, "cloud/tab/files"_i18n, "files",
           [] { return new FileListPage(); });
    gFavoritesTab = addTab(tabs, "cloud/tab/favorites"_i18n, "favorites", [] {
        return new FileListPage(FileListPage::Mode::Favorites);
    });
    addTab(tabs, "cloud/tab/downloads"_i18n, "downloads",
           [] { return new DownloadPage(); });
    addTab(tabs, "cloud/tab/profile"_i18n, "profile",
           [] { return new ProfilePage(); });

    // Active drive badge, right-aligned in the bar. It opens the drive picker,
    // so switching is possible from any tab.
    gProviderBadge = new ProviderBadge();
    tabs->setSidebarTrailingView(gProviderBadge);
    refreshProviderBadge();

    gTabs = tabs;
    updateHistoryTabs();
    startInitialBookScan();
    scheduleHistoryTabRefresh();

    // L / R switch sections from anywhere. The top bar is still reachable by
    // moving up out of the content, but this keeps section switching working
    // even when a page decides to keep the focus inside its own content.
    tabs->registerAction("cloud/tab/prev"_i18n, brls::BUTTON_LB,
                         [tabs](brls::View*) {
                             tabs->focus2LastTab();
                             return true;
                         });
    tabs->registerAction("cloud/tab/next"_i18n, brls::BUTTON_RB,
                         [tabs](brls::View*) {
                             tabs->focus2NextTab();
                             return true;
                         });

    // 启动时静默检查一次新版本，有更新才弹窗提示。
    checkForUpdate([](bool ok, const UpdateInfo& info, const std::string& error) {
        if (!ok || !info.available) return;
        brls::sync([info] {
            brls::delay(1200, [info] {
                afterIntro([info] {
                    presentUpdateResult(info, true, std::string(), false);
                });
            });
        });
    });

    // 自动校准主机时间：配置里可关闭。失败（离线 / 无权限）时保持静默，
    // 只写错误日志，避免开机就弹失败提示。
    if (nxkit::Config::instance().getBool("ui.auto_time_sync", true)) {
        syncInternetTime([](bool applied, int64_t) {
            if (!applied) return;
            brls::sync([] {
                afterIntro([] {
                    showAppToast("cloud/settings/time_synced"_i18n);
                });
            });
        });
    }

    // Usage stats (launch PV + device UV) and the startup announcement. The
    // announcement dialog waits for the intro to end.
    reportUsage("open");
    afterIntro([] { checkAnnouncement(); });

    // The SD card http share is opt-in, but a share the user left on should
    // survive a restart.
    if (nxkit::Config::instance().getBool("share.enabled", false)) {
        std::string error;
        SdShare::instance().start(error);
    }

    // Wrap the tabs so the "now playing" pill can float over every section.
    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setBackgroundColor(theme["cloud/bg"]);
    tabs->setGrow(1);
    root->addView(tabs);

    // Status bar under the tabs: battery / network / clock on the left, a
    // fixed "B back, A confirm" pair on the right. Toggle lives in Settings.
    const bool statusBar =
        nxkit::Config::instance().getBool("ui.status_bar", true);
    if (statusBar) root->addView(new StatusBarView());

    // Toast overlay. Drawn above the pages but below the intro, never focusable
    // so it cannot steal the stick from the list underneath.
    gToastHost = new brls::Box(brls::Axis::ROW);
    gToastHost->setPositionType(brls::PositionType::ABSOLUTE);
    gToastHost->setPositionBottom(statusBar ? 24.0f + 73.0f + 18.0f : 42.0f);
    gToastHost->setWidthPercentage(100);
    gToastHost->setJustifyContent(brls::JustifyContent::CENTER);
    gToastHost->setFocusable(false);
    gToastHost->setVisibility(brls::Visibility::GONE);

    brls::Box* toast = new brls::Box(brls::Axis::ROW);
    toast->setAlignItems(brls::AlignItems::CENTER);
    toast->setPadding(12, 22, 12, 22);
    toast->setCornerRadius(19);
    toast->setBackgroundColor(nvgRGBA(0, 0, 0, 190));
    toast->setFocusable(false);

    gToastLabel = new brls::Label();
    gToastLabel->setFontSize(14);
    gToastLabel->setTextColor(nvgRGB(255, 255, 255));
    toast->addView(gToastLabel);

    gToastHost->addView(toast);
    root->addView(gToastHost);

    // "Now playing" pill + R3 back to the player, shared with the viewers. It
    // sits above the status bar when that one is visible.
    attachNowPlayingOverlay(root, statusBar ? 24.0f + 73.0f : 24.0f);
    // Perf readout floats on the very top edge of the app, one line only.
    attachPerfOverlay(root);

    // Switch-style intro on top of everything; it removes itself once the
    // animation is over and hands focus back to the shell. Can be turned off
    // in Settings.
    if (showSplash) root->addView(new BootSplashView(root, finishIntro));

    return root;
}

}  // namespace cloud
