//
// cloud: in-app "Live TV" page (channels of the configured IPTV playlist).
//

#include "cloud/pages/tv_page.hpp"

#include <cctype>
#include <functional>
#include <map>
#include <thread>
#include <utility>
#include <vector>

#include "cloud/drive/drive_provider.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/live_lines.hpp"
#include "cpr/async.h"

using namespace brls::literals;

namespace cloud {

namespace {

/// A playlist entry that only reports when the file was generated ("更新时间"
/// group, or a bare "2026-12-03 05:15:27" name) is not a channel.
bool isPseudoChannel(const IptvChannel& channel) {
    if (channel.group.find("更新时间") != std::string::npos) return true;
    if (channel.name == "更新时间") return true;
    size_t cursor = 0;
    for (int part = 0; part < 3; part++) {
        const size_t begin = cursor;
        while (cursor < channel.name.size() &&
               std::isdigit((unsigned char)channel.name[cursor]) != 0)
            cursor++;
        const size_t digits = cursor - begin;
        if (part == 0 ? digits != 4 : (digits < 1 || digits > 2)) return false;
        if (part < 2) {
            if (cursor >= channel.name.size() || channel.name[cursor] != '-')
                return false;
            cursor++;
        }
    }
    return true;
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

/// Flat, focusable row: title, optional detail and a chevron.
class TvRow : public brls::Box {
public:
    TvRow(const std::string& title, const std::string& detail,
          std::function<void()> callback)
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 54 : 62);
        this->setPadding(0, 18, 0, 18);
        this->setMarginBottom(8);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
        text->setShrink(0);
        text->setJustifyContent(brls::JustifyContent::CENTER);

        brls::Label* name = new brls::Label();
        name->setText(title);
        name->setFontSize(17);
        name->setTextColor(theme["cloud/text"]);
        name->setHeight(22);
        name->setSingleLine(true);
        text->addView(name);

        if (!detail.empty()) {
            brls::Label* sub = new brls::Label();
            sub->setText(detail);
            sub->setFontSize(13);
            sub->setTextColor(theme["cloud/text_secondary"]);
            sub->setHeight(17);
            sub->setMarginTop(3);
            sub->setSingleLine(true);
            text->addView(sub);
        }
        this->addView(text);

        brls::Label* chevron = new brls::Label();
        chevron->setText("›");
        chevron->setFontSize(22);
        chevron->setTextColor(theme["cloud/text_secondary"]);
        chevron->setHeight(24);
        chevron->setMarginLeft(12);
        this->addView(chevron);

        this->registerAction("", brls::BUTTON_A, [this](brls::View*) {
            if (this->callback) this->callback();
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

private:
    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::function<void()> callback;
};

brls::View* sectionLabel(const std::string& text) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Label* label = new brls::Label();
    label->setText(text);
    label->setFontSize(14);
    label->setTextColor(theme["cloud/text_secondary"]);
    label->setHeight(20);
    label->setMarginTop(14);
    label->setMarginLeft(6);
    return label;
}

brls::View* divider() {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* line = new brls::Box();
    line->setHeight(1);
    line->setMarginLeft(6);
    line->setMarginRight(6);
    line->setMarginTop(6);
    line->setMarginBottom(8);
    line->setBackgroundColor(theme["cloud/border"]);
    return line;
}

std::string errorText(const std::string& error) {
    if (error == "cloud/tv/err_nosource")
        return brls::getStr("cloud/settings/tv_source_unset");
    return error;
}

}  // namespace

TvPage::~TvPage() { *this->alive = false; }

brls::View* TvPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(24, 48, 20, 48);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/section_tv"_i18n);
    title->setFontSize(26);
    title->setTextColor(theme["cloud/text"]);
    title->setHeight(34);
    root->addView(title);

    this->subtitleLabel = new brls::Label();
    this->subtitleLabel->setText(iptvSource());
    this->subtitleLabel->setFontSize(13);
    this->subtitleLabel->setTextColor(theme["cloud/text_secondary"]);
    this->subtitleLabel->setHeight(18);
    this->subtitleLabel->setMarginTop(4);
    this->subtitleLabel->setSingleLine(true);
    root->addView(this->subtitleLabel);

    // Re-fetches the playlist, bypassing the cached copy.
    TvRow* refreshRow = new TvRow("cloud/tv/refresh"_i18n, "", [this] {
        this->load(true);
    });
    refreshRow->setMarginTop(12);
    root->addView(refreshRow);

    this->statusLabel = new brls::Label();
    this->statusLabel->setText("cloud/tv/loading"_i18n);
    this->statusLabel->setFontSize(15);
    this->statusLabel->setTextColor(theme["cloud/text_secondary"]);
    this->statusLabel->setHeight(22);
    this->statusLabel->setMarginTop(12);
    this->statusLabel->setMarginLeft(4);
    root->addView(this->statusLabel);

    this->scrollFrame = new brls::ScrollingFrame();
    this->scrollFrame->setGrow(1);
    this->scrollFrame->setMarginTop(8);

    this->listBox = new brls::Box(brls::Axis::COLUMN);
    this->listBox->setGrow(1);
    this->scrollFrame->setContentView(this->listBox);
    root->addView(this->scrollFrame);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    // The work happens off the UI thread, so the page paints right away with
    // the "loading" line instead of freezing on the http request.
    this->load(false);
    attachNowPlayingOverlay(root);
    return root;
}

void TvPage::load(bool forceRefresh) {
    if (this->loading) return;
    this->loading = true;
    this->statusLabel->setText("cloud/tv/loading"_i18n);
    this->statusLabel->setVisibility(brls::Visibility::VISIBLE);

    auto alive = this->alive;
    cpr::async([this, alive, forceRefresh] {
        const IptvSnapshot snapshot = iptvSnapshot(forceRefresh);
        brls::sync([this, alive, snapshot] {
            if (!*alive) return;
            this->loading = false;
            this->rebuild(snapshot);
        });
    });
}

void TvPage::rebuild(const IptvSnapshot& snapshot) {
    std::string subtitle = snapshot.source;
    if (!snapshot.updatedAt.empty()) {
        if (!subtitle.empty()) subtitle += "  ·  ";
        subtitle += snapshot.updatedAt;
    }
    this->subtitleLabel->setText(subtitle);

    // The rows below are about to be freed. Hand the focus back first: a box
    // that keeps a pointer to a deleted child (last focused view) crashes as
    // soon as the next frame asks it for the focus chain.
    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();

    auto retryRow = [this] {
        return new TvRow("cloud/tv/retry"_i18n, "", [this] { this->load(true); });
    };

    if (!snapshot.error.empty()) {
        this->statusLabel->setText(errorText(snapshot.error));
        this->statusLabel->setVisibility(brls::Visibility::VISIBLE);
        TvRow* retry = retryRow();
        this->listBox->addView(retry);
        brls::sync([retry] { brls::Application::giveFocus(retry); });
        return;
    }

    // Groups keep the order in which they first appear, like the share page.
    std::vector<std::string> groups;
    std::vector<std::vector<size_t>> members;
    std::map<std::string, size_t> groupIndex;
    size_t visible = 0;
    for (size_t i = 0; i < snapshot.channels.size(); i++) {
        if (isPseudoChannel(snapshot.channels[i])) continue;
        visible++;
        const std::string& group = snapshot.channels[i].group;
        auto found = groupIndex.find(group);
        if (found == groupIndex.end()) {
            groupIndex[group] = groups.size();
            groups.push_back(group);
            members.push_back(std::vector<size_t>{i});
        } else {
            members[found->second].push_back(i);
        }
    }

    if (visible == 0) {
        this->statusLabel->setText("cloud/tv/empty"_i18n);
        this->statusLabel->setVisibility(brls::Visibility::VISIBLE);
        TvRow* retry = retryRow();
        this->listBox->addView(retry);
        brls::sync([retry] { brls::Application::giveFocus(retry); });
        return;
    }

    this->statusLabel->setVisibility(brls::Visibility::GONE);

    brls::View* first = nullptr;
    for (const std::string& group : groups) {
        const size_t index = groupIndex[group];
        if (members[index].empty()) continue;
        this->listBox->addView(sectionLabel(
            group.empty() ? brls::getStr("cloud/tv/ungrouped") : group));
        this->listBox->addView(divider());
        for (size_t channelIndex : members[index]) {
            const IptvChannel& channel = snapshot.channels[channelIndex];
            TvRow* row = new TvRow(
                channel.name,
                brls::getStr("cloud/tv/lines", channel.urls.size()),
                [this, channel] { this->openChannel(channel); });
            this->listBox->addView(row);
            if (!first) first = row;
        }
    }

    if (first) brls::sync([first] { brls::Application::giveFocus(first); });
}

void TvPage::openChannel(const IptvChannel& channel) {
    if (channel.urls.empty()) return;
    if (channel.urls.size() == 1) {
        this->play(channel.name, channel.urls.front(), channel.urls, 0);
        return;
    }

    const std::string name = channel.name;
    const std::vector<std::string> urls = channel.urls;
    // Mirrors of one channel regularly differ by an order of magnitude in
    // throughput, so measure them before showing the sheet and open it on the
    // fastest one instead of always offering line 1.
    brls::Application::notify("cloud/player/loading"_i18n);
    std::thread([this, alive = this->alive, name, urls] {
        const std::vector<double> speeds = probeLiveLines(urls);
        brls::sync([this, alive, name, urls, speeds] {
            if (!*alive) return;
            this->showLineSheet(name, urls, speeds);
        });
    }).detach();
}

void TvPage::showLineSheet(const std::string& name,
                           const std::vector<std::string>& urls,
                           const std::vector<double>& speeds) {
    std::vector<std::string> options;
    options.reserve(urls.size());
    size_t fastest = 0;
    for (size_t i = 0; i < urls.size(); i++) {
        std::string label = "线路" + std::to_string(i + 1);
        if (i < speeds.size()) {
            if (speeds[i] <= 0) {
                label += "  ·  无响应";
            } else {
                label += "  ·  " + std::to_string((int)speeds[i]) + "KB/s";
                if (speeds[i] > speeds[fastest]) fastest = i;
            }
        }
        options.push_back(label);
    }

    auto playChoice = [this, name, urls](int choice) {
        if (choice < 0 || (size_t)choice >= urls.size()) return;
        const std::string url = urls[(size_t)choice];
        brls::sync([this, name, url, urls, choice] {
            this->play(name, url, urls, (size_t)choice);
        });
    };
    brls::Application::pushActivity(new brls::Activity(new brls::Dropdown(
        name, options, [](int) {}, (int)fastest, playChoice)));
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
    auto* page = new PlayerPage(provider, std::move(playlist), 0, false);
    page->setLiveLines(lines, index);
    brls::Application::pushActivity(new brls::Activity(page));
}

}  // namespace cloud
