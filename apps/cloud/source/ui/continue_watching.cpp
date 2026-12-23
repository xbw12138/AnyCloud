//
// cloud: "继续观看" row on the Recent tab.
//

#include "cloud/ui/continue_watching.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <mutex>
#include <unordered_map>

#include "cpr/async.h"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/playback_store.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/ui/cover_image_view.hpp"
#include "nxkit/http_client.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

constexpr float kCardWidth = 228;
constexpr float kCoverHeight = 128;  // 16:9
constexpr float kStripHeight = kCoverHeight + 70;
constexpr size_t kMaxCards = 8;
/// 离结尾不到这个秒数就不算「继续观看」了。
constexpr double kNearEndSeconds = 45;

/// 封面下载缓存：这一行每次刷新都会重建卡片，没有缓存的话来回翻页会反复拉图。
class CoverCache {
public:
    static CoverCache& instance() {
        static CoverCache cache;
        return cache;
    }

    bool get(const std::string& url, std::string* out) {
        std::lock_guard<std::mutex> lock(this->mutex);
        auto it = this->items.find(url);
        if (it == this->items.end()) return false;
        *out = it->second;
        return true;
    }

    void put(const std::string& url, const std::string& bytes) {
        if (bytes.size() < 64) return;
        std::lock_guard<std::mutex> lock(this->mutex);
        if (this->items.size() >= 32) this->items.clear();
        this->items[url] = bytes;
    }

private:
    std::mutex mutex;
    std::unordered_map<std::string, std::string> items;
};

/// 没有封面时用的底色：按文件名散列出一个深色，保证白字可读。
NVGcolor colorForName(const std::string& name) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : name) hash = (hash ^ c) * 16777619u;
    return nvgRGB((unsigned char)(38 + (hash & 0x3f)),
                  (unsigned char)(44 + ((hash >> 8) & 0x3f)),
                  (unsigned char)(52 + ((hash >> 16) & 0x3f)));
}

/// "还剩 23 分钟"，时长未知时返回空串。
std::string remainingText(const ResumeItem& item) {
    if (item.duration <= 0) return std::string();
    const int minutes = (int)std::ceil(
        std::max(0.0, item.duration - item.position) / 60.0);
    if (minutes < 1) return "cloud/continue/less_minute"_i18n;
    return brls::getStr("cloud/continue/left", minutes);
}

}  // namespace

std::vector<ResumeItem> gatherResumeItems(size_t limit) {
    std::vector<ResumeItem> items;
    if (limit == 0) return items;
    for (const RecentItem& recent : RecentStore::instance().items()) {
        if (recent.file.isDir) continue;
        if (recent.file.mediaKind() != MediaKind::Video) continue;
        const double position =
            PlaybackStore::instance().position(recent.file.id);
        if (position <= 0) continue;
        const double duration =
            PlaybackStore::instance().duration(recent.file.id);
        if (duration > 0 && duration - position < kNearEndSeconds) continue;

        ResumeItem item;
        item.file = recent.file;
        item.position = position;
        item.duration = duration;
        item.openedAt = recent.openedAt;
        items.push_back(std::move(item));
        if (items.size() >= limit) break;
    }
    return items;
}

/// 一张续播卡片：封面（没有就深色占位 + 播放图标）、标题、进度条、剩余时间。
class ContinueWatchingRow::Card : public brls::Box {
public:
    Card(const ResumeItem& item, std::function<void()> onActivate)
        : item(item), onActivate(std::move(onActivate)) {
        brls::Theme theme = brls::Application::getTheme();
        this->setAxis(brls::Axis::COLUMN);
        this->setWidth(kCardWidth);
        this->setMarginRight(14);
        this->setFocusable(true);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBackgroundColor(theme["cloud/surface"]);
        this->setClipsToBounds(true);

        this->cover = new brls::Box(brls::Axis::ROW);
        this->cover->setWidthPercentage(100);
        this->cover->setHeight(kCoverHeight);
        this->cover->setClipsToBounds(true);
        this->cover->setJustifyContent(brls::JustifyContent::CENTER);
        this->cover->setAlignItems(brls::AlignItems::CENTER);
        this->cover->setBackgroundColor(colorForName(item.file.name));
        this->addView(this->cover);

        this->glyph = new brls::Label();
        this->glyph->setText("▶");
        this->glyph->setFontSize(28);
        this->glyph->setTextColor(nvgRGBA(255, 255, 255, 120));
        this->cover->addView(this->glyph);

        this->image = new CoverImageView();
        this->image->setWidthPercentage(100);
        this->image->setHeight(kCoverHeight);
        this->image->setCornerRadii(16, 16, 0, 0);
        this->image->setVisibility(brls::Visibility::GONE);
        this->cover->addView(this->image);

        // 进度条压在封面底边，一眼能看出看到哪儿了。
        this->progressTrack = new brls::Box();
        this->progressTrack->setPositionType(brls::PositionType::ABSOLUTE);
        this->progressTrack->setPositionBottom(0);
        this->progressTrack->setPositionLeft(0);
        this->progressTrack->setWidthPercentage(100);
        this->progressTrack->setHeight(4);
        this->progressTrack->setBackgroundColor(nvgRGBA(255, 255, 255, 46));
        this->cover->addView(this->progressTrack);

        this->progressFill = new brls::Box();
        this->progressFill->setHeight(4);
        this->progressFill->setBackgroundColor(theme["brls/accent"]);
        float ratio = 0;
        if (item.duration > 0)
            ratio = (float)std::clamp(item.position / item.duration, 0.0, 1.0);
        this->progressFill->setWidthPercentage(ratio * 100);
        this->progressTrack->addView(this->progressFill);

        brls::Box* textBox = new brls::Box(brls::Axis::COLUMN);
        textBox->setPadding(8, 11, 10, 11);
        this->addView(textBox);

        brls::Label* title = new brls::Label();
        title->setText(item.file.name);
        title->setFontSize(14);
        title->setSingleLine(true);
        title->setAnimated(true);
        title->setTextColor(theme["cloud/text"]);
        textBox->addView(title);

        brls::Label* meta = new brls::Label();
        std::string text = remainingText(item);
        if (!item.file.provider.empty()) {
            if (!text.empty()) text += " · ";
            text += item.file.provider;
        }
        meta->setText(text);
        meta->setFontSize(11);
        meta->setMarginTop(3);
        meta->setSingleLine(true);
        meta->setTextColor(theme["cloud/text_secondary"]);
        textBox->addView(meta);

        this->registerAction("hints/ok"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->onActivate) this->onActivate();
                                 return true;
                             });
        this->refreshStyle();
    }

    ~Card() override { *this->alive = false; }

    /// 异步拉封面；`headers` 是该网盘要求的鉴权头。
    void loadCover(const std::string& headers) {
        const std::string url = this->item.file.thumb;
        if (url.empty()) return;

        std::string cached;
        if (CoverCache::instance().get(url, &cached)) {
            this->showCover(cached);
            return;
        }

        auto alive = this->alive;
        cpr::async([this, alive, url, headers] {
            std::string body;
            try {
                nxkit::HttpClient client;
                if (!headers.empty()) client.setHeaderBlock(headers);
                client.setTimeout(15000);
                nxkit::HttpResult result = client.get(url);
                if (result.ok) body = std::move(result.body);
            } catch (const std::exception&) {
            }
            if (body.empty()) return;
            CoverCache::instance().put(url, body);
            brls::sync([this, alive, body] {
                if (!*alive) return;
                this->showCover(body);
            });
        });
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
    void showCover(const std::string& bytes) {
        if (!this->image) return;
        if (!this->image->setImageData(bytes)) return;
        this->image->setVisibility(brls::Visibility::VISIBLE);
    }

    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        this->setBorderThickness(focused ? 2.0f : 0.0f);
        this->setBorderColor(theme["brls/accent"]);
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                        : theme["cloud/surface"]);
    }

    ResumeItem item;
    std::function<void()> onActivate;
    brls::Box* cover = nullptr;
    brls::Label* glyph = nullptr;
    CoverImageView* image = nullptr;
    brls::Box* progressTrack = nullptr;
    brls::Box* progressFill = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

ContinueWatchingRow::ContinueWatchingRow() {
    brls::Theme theme = brls::Application::getTheme();
    this->setAxis(brls::Axis::COLUMN);
    this->setWidthPercentage(100);
    this->setPadding(2, 48, 6, 48);

    this->title = new brls::Label();
    this->title->setText("cloud/continue/title"_i18n);
    this->title->setFontSize(18);
    this->title->setTextColor(theme["cloud/text"]);
    this->title->setMarginBottom(10);
    this->addView(this->title);

    this->scroller = new brls::HScrollingFrame();
    this->scroller->setWidthPercentage(100);
    this->scroller->setHeight(kStripHeight);
    this->scroller->setScrollingIndicatorVisible(false);
    this->strip = new brls::Box(brls::Axis::ROW);
    this->strip->setAlignItems(brls::AlignItems::FLEX_START);
    this->strip->setHeight(kStripHeight);
    this->scroller->setContentView(this->strip);
    this->addView(this->scroller);

    this->setActive(false);
}

void ContinueWatchingRow::refresh() {
    for (brls::View* view : this->cards) {
        if (this->strip && view->getParent() == this->strip)
            this->strip->removeView(view, false);
        delete view;
    }
    this->cards.clear();
    if (this->scroller) this->scroller->setContentOffsetX(0, false);

    const std::vector<ResumeItem> items = gatherResumeItems(kMaxCards);
    if (items.empty()) {
        this->setActive(false);
        return;
    }

    this->setActive(true);
    for (const ResumeItem& item : items) {
        auto* card = new Card(item, [this, item] { this->play(item); });
        this->strip->addView(card);
        this->cards.push_back(card);

        std::string headers;
        std::shared_ptr<DriveProvider> drive;
        if (!item.file.providerId.empty())
            drive = DriveManager::instance().find(item.file.providerId);
        if (!drive) drive = DriveManager::instance().current();
        if (drive) headers = drive->thumbnailHeaders();
        card->loadCover(headers);
    }
}

void ContinueWatchingRow::setActive(bool active) {
    this->setVisibility(active ? brls::Visibility::VISIBLE
                              : brls::Visibility::GONE);
    if (this->scroller) {
        this->scroller->setVisibility(active ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
    }
    for (brls::View* card : this->cards) card->setFocusable(active);
}

void ContinueWatchingRow::play(const ResumeItem& item) {
    std::shared_ptr<DriveProvider> drive;
    if (!item.file.providerId.empty())
        drive = DriveManager::instance().find(item.file.providerId);
    if (!drive) drive = DriveManager::instance().current();
    if (!drive) {
        brls::Application::notify("cloud/recent/provider_missing"_i18n);
        return;
    }

    std::vector<DriveFile> playlist{item.file};
    brls::Application::pushActivity(
        new brls::Activity(new PlayerPage(drive, std::move(playlist), 0, false)));
}

}  // namespace cloud
