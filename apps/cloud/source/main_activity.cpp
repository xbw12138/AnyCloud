//
// cloud: main activity with the file browser and profile tabs.
//

#include "cloud/main_activity.hpp"

#include <cstdlib>
#include <ctime>
#include <functional>
#include <vector>

#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/music_session.hpp"
#include "cloud/pages/downloads_page.hpp"
#include "cloud/pages/file_list_page.hpp"
#include "cloud/pages/profile_page.hpp"
#include "cloud/ui/boot_splash.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/ui/status_bar.hpp"
#include "cloud/update_check.hpp"
#include "cloud/util/analytics.hpp"
#include "cloud/util/announcement.hpp"
#include "cloud/util/sd_share.hpp"
#include "cloud/util/time_sync.hpp"
#include "nxkit/config.hpp"
#include "nxkit/ui/auto_tab_frame.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

constexpr int kDownloadsTabIndex = 2;

AutoTabFrame* gTabs = nullptr;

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
    // Then hand the stick to the list itself. Popping the folder picker right
    // after the download starts restores the cursor to the folder it came from,
    // which left the transfers page open with the selection still up in the
    // file grid; deferring one frame puts us after that restore.
    brls::sync([] {
        if (!gTabs) return;
        if (auto* page = dynamic_cast<DownloadPage*>(gTabs->getActiveTab()))
            page->focusFirstRow();
    });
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

static void addTab(AutoTabFrame* tabs, const std::string& label,
                   const std::string& pageKey, TabViewCreator creator) {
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
}

brls::View* MainActivity::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    const bool showSplash =
        nxkit::Config::instance().getBool("ui.boot_splash", true);
    gIntroActive = showSplash;
    gIntroQueue.clear();

    AutoTabFrame* tabs = new AutoTabFrame();
    // Minimal top navigation: the home screen owns the rest of the display.
    tabs->setSideBarPosition(AutoTabBarPosition::TOP);
    // Land on the recent page (TV home) when the app opens.
    tabs->setDefaultTabIndex(0);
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

    addTab(tabs, "cloud/tab/recent"_i18n, "recent", [] {
        return new FileListPage(FileListPage::Mode::Recent);
    });
    addTab(tabs, "cloud/tab/files"_i18n, "files",
           [] { return new FileListPage(); });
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

    // Switch-style intro on top of everything; it removes itself once the
    // animation is over and hands focus back to the shell. Can be turned off
    // in Settings.
    if (showSplash) root->addView(new BootSplashView(root, finishIntro));

    return root;
}

}  // namespace cloud
