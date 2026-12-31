//
// cloud: account card + provider actions page.
//

#include "cloud/pages/profile_page.hpp"

#include <algorithm>
#include <vector>

#include <borealis/core/touch/tap_gesture.hpp>
#include <cpr/async.h>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/main_activity.hpp"
#include "cloud/pages/info_page.hpp"
#include "cloud/pages/local_file_picker.hpp"
#include "cloud/pages/login_page.hpp"
#include "cloud/pages/settings_page.hpp"
#include "cloud/pages/smb_login_view.hpp"
#include "cloud/pages/tip_page.hpp"
#include "cloud/pages/tv_page.hpp"
#include "cloud/ui/cover_image_view.hpp"
#include "cloud/ui/popup.hpp"
#include "cloud/util/iptv_source.hpp"
#include "cloud/util/logo_cache.hpp"
#include "cloud/util/sd_share.hpp"
#include "cloud/util/trace_log.hpp"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

/// The profile page that exists right now (the tab frame keeps one per tab and
/// creates it on first visit). Something outside the page can change what the
/// live TV card shows — the LAN share saves the playlist source from a phone —
/// and the card is the only thing that has to hear about it.
ProfilePage* gLiveProfile = nullptr;

std::string formatBytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else {
        snprintf(buf, sizeof(buf), "%.0f MB",
                 (double)bytes / (1024.0 * 1024.0));
    }
    return buf;
}

/// First UTF-8 character of `text`, used as the avatar initial.
std::string firstCharacter(const std::string& text) {
    if (text.empty()) return "?";
    size_t end = 1;
    while (end < text.size() && (text[end] & 0xC0) == 0x80) end++;
    return text.substr(0, end);
}

/// Pushes the share form as a standalone page: used to add a first share when
/// the drive does not exist yet, or to add another one from the account list.
void openSmbForm(const std::string& connectionId = "") {
    brls::Box* page = new brls::Box(brls::Axis::COLUMN);
    page->setGrow(1);
    page->setAlignItems(brls::AlignItems::CENTER);
    page->setJustifyContent(brls::JustifyContent::CENTER);
    page->addView(new SmbLoginView(connectionId));
    brls::Application::pushActivity(new brls::Activity(page));
}

}  // namespace

/// Storage usage bar: faint rounded track with an accent fill.
class StorageBar : public brls::View {
public:
    void setProgress(float value) {
        float next = std::min(1.0f, std::max(0.0f, value));
        if (next == this->progress) return;
        this->progress = next;
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();
        float radius = height / 2.0f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, radius);
        nvgFillColor(vg, this->a(theme["cloud/border"]));
        nvgFill(vg);

        if (this->progress <= 0) return;

        // Keep the fill at least as wide as it is tall so the rounded cap
        // stays well formed for tiny usage values.
        float fillWidth = std::max(height, width * this->progress);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, fillWidth, height, radius);
        nvgFillColor(vg, this->a(theme["brls/accent"]));
        nvgFill(vg);
    }

private:
    float progress = 0;
};

/// Circular remote avatar. Draws nothing until the image bytes arrive, so the
/// accent circle and initial behind it remain visible as a fallback.
class AvatarView : public brls::View {
public:
    void setImageData(const std::string& bytes) {
        this->bytes = bytes;
        this->failed = false;
        this->stale = true;
        this->invalidate();
    }

    void clear() {
        if (this->bytes.empty() && this->texture == 0) return;
        this->bytes.clear();
        this->stale = false;
        this->failed = false;
        this->texture = 0;
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0 || this->bytes.empty()) return;

        if (this->stale) {
            this->stale = false;
            this->texture =
                nvgCreateImageMem(vg, 0,
                                  reinterpret_cast<unsigned char*>(
                                      &this->bytes[0]),
                                  (int)this->bytes.size());
            if (this->texture <= 0) {
                this->failed = true;
                return;
            }
            nvgImageSize(vg, this->texture, &this->imageWidth,
                         &this->imageHeight);
        }
        if (this->failed || this->texture <= 0 || this->imageWidth <= 0 ||
            this->imageHeight <= 0)
            return;

        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;
        float radius = std::min(width, height) * 0.5f;

        // Aspect-fill the square image inside the circle.
        float scale = std::max((radius * 2.0f) / this->imageWidth,
                               (radius * 2.0f) / this->imageHeight);
        float drawWidth = this->imageWidth * scale;
        float drawHeight = this->imageHeight * scale;

        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, radius);
        nvgFillPaint(vg, nvgImagePattern(vg, cx - drawWidth / 2.0f,
                                        cy - drawHeight / 2.0f, drawWidth,
                                        drawHeight, 0.0f, this->texture, 1.0f));
        nvgFill(vg);
    }

private:
    std::string bytes;
    int texture = 0;
    int imageWidth = 0;
    int imageHeight = 0;
    bool stale = false;
    bool failed = false;
};

/// Two opposite arrows (a "swap" glyph) drawn with NanoVG: no icon font
/// involved, so it always renders.
class SwapArrowsView : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();

        const float midY = y + height * 0.5f;
        const float gap = height * 0.22f;
        const float inset = width * 0.10f;
        const float left = x + inset;
        const float right = x + width - inset;
        const float head = 3.6f;

        nvgStrokeColor(vg, this->a(theme["cloud/text_secondary"]));
        nvgStrokeWidth(vg, 2.0f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);

        // Top line with the arrow head on the right: →
        nvgBeginPath(vg);
        nvgMoveTo(vg, left, midY - gap);
        nvgLineTo(vg, right, midY - gap);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, right - head, midY - gap - head);
        nvgLineTo(vg, right, midY - gap);
        nvgLineTo(vg, right - head, midY - gap + head);
        nvgStroke(vg);

        // Bottom line with the arrow head on the left: ←
        nvgBeginPath(vg);
        nvgMoveTo(vg, left, midY + gap);
        nvgLineTo(vg, right, midY + gap);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, left + head, midY + gap - head);
        nvgLineTo(vg, left, midY + gap);
        nvgLineTo(vg, left + head, midY + gap + head);
        nvgStroke(vg);
    }
};

/// 入口卡上的电视图标：一块屏幕加个底座。NanoVG 画的 —— 内置字体没有 emoji
/// 字形，别处画的图标也都是这么来的。
class TvGlyphView : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        const float screenH = height * 0.68f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, screenH, 5);
        nvgStrokeColor(vg, nvgRGB(255, 255, 255));
        nvgStrokeWidth(vg, 2.6f);
        nvgLineJoin(vg, NVG_ROUND);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgMoveTo(vg, x + width * 0.5f, y + screenH);
        nvgLineTo(vg, x + width * 0.5f, y + height * 0.84f);
        nvgMoveTo(vg, x + width * 0.26f, y + height * 0.93f);
        nvgLineTo(vg, x + width * 0.74f, y + height * 0.93f);
        nvgStrokeColor(vg, nvgRGB(255, 255, 255));
        nvgStrokeWidth(vg, 2.6f);
        nvgLineCap(vg, NVG_ROUND);
        nvgStroke(vg);
    }
};

/// 最近看过的一块台：台标 + 台名 + 分组，A 键直接进这个台。`groupLabel` 要在
/// 初始化列表里赋值 —— 构造体里用到它画第二行字。
class RecentTile : public brls::Box {
public:
    RecentTile(const std::string& name, const std::string& logo,
               const std::string& group, std::function<void()> callback)
        : groupLabel(group), callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(76);
        this->setPadding(0, 14, 0, 14);
        this->setGrow(1);
        this->setShrink(1);
        this->setCornerRadius(14);
        this->setHighlightCornerRadius(14);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        // 台标框：取不到图就留一块同尺寸的淡底，三块瓦片才不会一高一矮。
        brls::Box* logoBox = new brls::Box(brls::Axis::ROW);
        logoBox->setDimensions(44, 44);
        logoBox->setAlignItems(brls::AlignItems::CENTER);
        logoBox->setJustifyContent(brls::JustifyContent::CENTER);
        logoBox->setCornerRadius(10);
        logoBox->setBackgroundColor(theme["cloud/surface_alt"]);
        logoBox->setMarginRight(12);
        if (!logo.empty()) {
            CoverImageView* image = new CoverImageView();
            image->setDimensions(40, 40);
            // 台标是透明底的图形，裁剪填满会切掉两边，得整张缩进框里。
            image->setContain(true);
            const std::string cached = readCachedLogo(logo);
            if (!cached.empty()) {
                image->setImageData(cached);
            } else {
                // 台标是异步取的：卡片随时可能因为历史 / 补位变化被重建，这张
                // 图连同它所在的瓦片会被一起释放，回调再往 image 上写就是往已
                // 释放的内存里写（崩在几帧之后就查不出是谁了）。
                fetchLogo(logo, [image, alive = this->alive](
                                    const std::string& bytes) {
                    if (!*alive) return;
                    image->setImageData(bytes);
                });
            }
            logoBox->addView(image);
        }
        this->addView(logoBox);

        brls::Box* texts = new brls::Box(brls::Axis::COLUMN);
        texts->setGrow(1);
        texts->setShrink(1);

        brls::Label* nameLabel = new brls::Label();
        nameLabel->setText(name);
        nameLabel->setFontSize(16);
        nameLabel->setTextColor(theme["cloud/text"]);
        nameLabel->setHeight(21);
        nameLabel->setSingleLine(true);
        texts->addView(nameLabel);

        brls::Label* groupLine = new brls::Label();
        groupLine->setText(groupLabel);
        groupLine->setFontSize(13);
        groupLine->setTextColor(theme["cloud/text_secondary"]);
        groupLine->setHeight(17);
        groupLine->setMarginTop(2);
        groupLine->setSingleLine(true);
        texts->addView(groupLine);

        this->addView(texts);

        this->registerAction("cloud/tv/watch"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->callback) this->callback();
                                 return true;
                             });
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        this->refreshStyle();
    }

    ~RecentTile() override { *this->alive = false; }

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

    std::string groupLabel;
    std::function<void()> callback;
    /// 被释放时置 false：台标的异步回调据此判断还能不能碰这块瓦片。
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

/// 「看电视」入口卡：图标 + 标题 + 上次看的台 + 胶囊按钮，下面一条分隔线和最近
/// 看过的三个台。整张卡就是那一个焦点目标 —— 圈画在卡的边框上，跟右栏的
/// 功能介绍 / 操作指南 / 关于三块瓦片一个样式。
class TvEntryCard : public brls::Box {
public:
    TvEntryCard(const std::vector<TvRecentChannel>& recent,
                std::function<void()> callback)
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();
        const NVGcolor accent = theme["brls/accent"];

        this->setAxis(brls::Axis::COLUMN);
        this->setPadding(18, 28, 18, 28);
        this->setCornerRadius(20);
        this->setHighlightCornerRadius(20);
        this->setBorderColor(accent);
        this->setBorderThickness(0);
        this->setFocusable(true);

        // --- 入口行 ---------------------------------------------------------
        brls::Box* header = new brls::Box(brls::Axis::ROW);
        header->setAlignItems(brls::AlignItems::CENTER);

        brls::Box* icon = new brls::Box(brls::Axis::ROW);
        icon->setDimensions(64, 64);
        icon->setAlignItems(brls::AlignItems::CENTER);
        icon->setJustifyContent(brls::JustifyContent::CENTER);
        icon->setCornerRadius(16);
        icon->setBackgroundColor(accent);
        icon->setMarginRight(20);

        TvGlyphView* glyph = new TvGlyphView();
        glyph->setDimensions(30, 28);
        icon->addView(glyph);

        // 红点压在图标右上角：直播的那一点红。
        brls::Box* dot = new brls::Box(brls::Axis::ROW);
        dot->setPositionType(brls::PositionType::ABSOLUTE);
        dot->setPositionTop(-3);
        dot->setPositionRight(-3);
        dot->setDimensions(13, 13);
        dot->setCornerRadius(7);
        dot->setBackgroundColor(nvgRGB(255, 59, 48));
        icon->addView(dot);
        header->addView(icon);

        brls::Box* texts = new brls::Box(brls::Axis::COLUMN);
        texts->setGrow(1);
        texts->setShrink(1);

        brls::Label* titleLabel = new brls::Label();
        titleLabel->setText("cloud/tv/watch"_i18n);
        titleLabel->setFontSize(26);
        titleLabel->setTextColor(theme["cloud/text"]);
        titleLabel->setHeight(32);
        titleLabel->setSingleLine(true);
        texts->addView(titleLabel);

        brls::Label* subtitle = new brls::Label();
        subtitle->setText(recent.empty()
                              ? brls::getStr("cloud/tv/pick_first")
                              : brls::getStr("cloud/tv/last_watch_as",
                                             recent.front().name));
        subtitle->setFontSize(14);
        subtitle->setTextColor(theme["cloud/text_secondary"]);
        subtitle->setHeight(19);
        subtitle->setMarginTop(4);
        subtitle->setSingleLine(true);
        texts->addView(subtitle);

        header->addView(texts);

        // 胶囊按钮：平时是淡灰底深字，聚焦才变成实心 accent。
        this->cta = new brls::Box(brls::Axis::ROW);
        this->cta->setAlignItems(brls::AlignItems::CENTER);
        this->cta->setJustifyContent(brls::JustifyContent::CENTER);
        this->cta->setHeight(40);
        this->cta->setPadding(0, 20, 0, 20);
        this->cta->setMarginLeft(16);
        this->cta->setCornerRadius(20);
        this->ctaText = new brls::Label();
        // 按钮上写清楚按下去要干什么：没源时先要源，有源了直接进 / 接着看。
        this->ctaText->setText(iptvSource().empty()
                                   ? "cloud/tv/cta_source"_i18n
                                   : (recent.empty()
                                          ? "cloud/tv/cta_enter"_i18n
                                          : "cloud/tv/cta_resume"_i18n));
        this->ctaText->setFontSize(14);
        this->ctaText->setHeight(18);
        this->cta->addView(this->ctaText);
        header->addView(this->cta);

        this->addView(header);

        // --- 最近看过的台 -----------------------------------------------------
        if (!recent.empty()) {
            // 整张卡被 entryRow 的 STRETCH 拉到跟右栏一样高。这一层弹簧吃掉多出
            // 来的空间，把分隔线与瓦片压到卡片底部 —— 否则那些空间全堆在标题
            // 下面，看着像下半张卡是空的。
            brls::Box* spring = new brls::Box(brls::Axis::ROW);
            spring->setGrow(1);
            spring->setShrink(1);
            this->addView(spring);

            brls::Box* divider = new brls::Box(brls::Axis::ROW);
            divider->setHeight(1);
            divider->setBackgroundColor(theme["cloud/border"]);
            divider->setMarginTop(14);
            divider->setMarginBottom(12);
            this->addView(divider);

            brls::Box* tiles = new brls::Box(brls::Axis::ROW);
            std::vector<RecentTile*> created;
            size_t shown = 0;
            for (const TvRecentChannel& item : recent) {
                if (shown == 3) break;
                RecentTile* tile = new RecentTile(
                    item.name, item.logo, item.group,
                    [this, name = item.name, logo = item.logo] {
                        if (this->openRecent) this->openRecent(name, logo);
                    });
                if (++shown < std::min<size_t>(3, recent.size()))
                    tile->setMarginRight(12);
                tiles->addView(tile);
                created.push_back(tile);
            }
            this->addView(tiles);

            // 瓦片跟卡片分属不同的父节点，borealis 的「父节点 children 下标
            // 邻接」跨容器就断链，所以每一条边都显式接上。
            for (RecentTile* tile : created)
                tile->setCustomNavigationRoute(brls::FocusDirection::UP, this);
            if (!created.empty())
                this->setCustomNavigationRoute(brls::FocusDirection::DOWN,
                                               created[0]);
        }

        this->registerAction("cloud/tv/watch"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->callback) this->callback();
                                 return true;
                             });
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        this->refreshStyle();
    }

    /// 最近看过的某块瓦片被按下时交给页面的动作（设成上次看的台再进去）。
    std::function<void(const std::string&, const std::string&)> openRecent;

    void onFocusGained() override {
        brls::Box::onFocusGained();
        TraceLog::instance().add("card: focused");
        this->refreshStyle();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

private:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        // 卡面自己画：borealis 默认的 highlight 是半透明一层，压在圆角卡上很脏。
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 20);
        nvgFillColor(vg, theme["cloud/surface"]);
        nvgFill(vg);
        nvgStrokeColor(vg, focused ? theme["brls/accent"]
                                   : theme["cloud/border"]);
        nvgStrokeWidth(vg, focused ? 2.0f : 1.0f);
        nvgStroke(vg);
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

    /// 聚焦时胶囊按钮变成实心 accent、字变白（spec 的 focused 态）。
    void refreshStyle() {
        if (!this->cta || !this->ctaText) return;
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        this->cta->setBackgroundColor(
            focused ? theme["brls/accent"] : nvgRGBA(0, 0, 0, 15));
        this->ctaText->setTextColor(
            focused ? nvgRGB(255, 255, 255) : theme["cloud/text"]);
    }

    brls::Box* cta = nullptr;
    brls::Label* ctaText = nullptr;
    std::function<void()> callback;
};

/// Flat action row: label on the left, chevron on the right.
class ActionTile : public brls::Box {
public:
    ActionTile(const std::string& title, std::function<void()> callback,
               const std::string& detail = "")
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 64 : 72);
        this->setPadding(0, 24, 0, 24);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Box* texts = new brls::Box(brls::Axis::COLUMN);
        texts->setGrow(1);
        texts->setAlignItems(brls::AlignItems::FLEX_START);
        texts->setJustifyContent(brls::JustifyContent::CENTER);

        this->title = new brls::Label();
        this->title->setText(title);
        this->title->setFontSize(18);
        this->title->setTextColor(theme["cloud/text"]);
        this->title->setHeight(24);
        texts->addView(this->title);

        // Optional second line: says what the row actually contains, so a
        // bundled entry ("settings") does not need a separate screen to be
        // discovered.
        if (!detail.empty()) {
            brls::Label* hint = new brls::Label();
            hint->setText(detail);
            hint->setFontSize(13);
            hint->setTextColor(theme["cloud/text_secondary"]);
            hint->setHeight(18);
            hint->setMarginTop(2);
            texts->addView(hint);
        }

        this->addView(texts);

        this->chevron = new brls::Label();
        this->chevron->setText("›");
        this->chevron->setFontSize(22);
        this->chevron->setTextColor(theme["cloud/text_secondary"]);
        this->chevron->setHeight(24);
        this->chevron->setMarginLeft(16);
        this->addView(this->chevron);

        this->registerAction("cloud/profile/open"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->callback) this->callback();
                                 return true;
                             });
        // Controller actions and touch are dispatched separately, so the row
        // needs a tap recognizer before a finger tap can fire the same action.
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        this->refreshStyle();
    }

    void setTitle(const std::string& text) {
        if (!this->title) return;
        this->title->setText(text);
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
        bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    brls::Label* title = nullptr;
    brls::Label* chevron = nullptr;
    std::function<void()> callback;
};

ProfilePage::ProfilePage() {
    brls::Theme theme = brls::Application::getTheme();
    gLiveProfile = this;
    this->setAxis(brls::Axis::COLUMN);
    this->setPadding(16, 48, 16, 48);
    this->setBackgroundColor(theme["cloud/bg"]);

    // 这一页的内容比屏幕高：账号卡（带容量条）、动作行、设置行，加上最后那行
    // 入口卡，加起来 600 px 出头。间距已经收到一页装得下，但右栏那三块瓦片与
    // 入口卡的高度不由这一页决定 —— 真挤下去时还得能滚，所以留着 scroller。
    brls::ScrollingFrame* scroller = new brls::ScrollingFrame();
    scroller->setGrow(1);
    scroller->setHideHighlight(true);
    this->content = new brls::Box(brls::Axis::COLUMN);
    this->content->setPaddingRight(6);
    this->content->setAlignItems(brls::AlignItems::STRETCH);
    scroller->setContentView(this->content);
    this->addView(scroller);

    this->build();
    this->driveGeneration = DriveManager::instance().generation();
    // Popping a login page back onto this tab does not fire willAppear, so the
    // card also follows the drive generation and reloads as soon as a login
    // flips the account state.
    this->driveSubscription = brls::Application::getRunLoopEvent()->subscribe(
        [this, alive = this->alive] {
            if (!*alive) return;
            auto& manager = DriveManager::instance();
            if (manager.generation() == this->driveGeneration) return;
            this->driveGeneration = manager.generation();
            this->reload();
        });
    this->refreshAccount();
}

ProfilePage::~ProfilePage() {
    if (gLiveProfile == this) gLiveProfile = nullptr;
    *this->alive = false;
    brls::Application::getRunLoopEvent()->unsubscribe(this->driveSubscription);
}

void refreshLiveTvCard() {
    TraceLog::instance().add("profile: refresh live TV card");
    if (gLiveProfile) gLiveProfile->rebuildTvCard();
}

void ProfilePage::build() {
    brls::Theme theme = brls::Application::getTheme();

    // --- Account card -------------------------------------------------------
    // The active drive is shown by the badge in the tab bar, so the card can
    // start right at the top of the page.
    brls::Box* card = new brls::Box(brls::Axis::COLUMN);
    card->setPadding(20, 30, 20, 30);
    card->setCornerRadius(24);
    card->setBackgroundColor(theme["cloud/surface"]);

    brls::Box* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setAlignItems(brls::AlignItems::CENTER);

    brls::Box* avatar = new brls::Box(brls::Axis::COLUMN);
    avatar->setDimensions(76, 76);
    avatar->setCornerRadius(38);
    avatar->setAlignItems(brls::AlignItems::CENTER);
    avatar->setJustifyContent(brls::JustifyContent::CENTER);
    avatar->setBackgroundColor(theme["brls/accent"]);
    avatar->setMarginRight(24);

    this->avatarLabel = new brls::Label();
    this->avatarLabel->setFontSize(30);
    this->avatarLabel->setTextColor(nvgRGB(255, 255, 255));
    this->avatarLabel->setHeight(36);
    this->avatarLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    avatar->addView(this->avatarLabel);

    // Remote avatar drawn on top of the accent circle / initial fallback.
    this->avatarView = new AvatarView();
    this->avatarView->setPositionType(brls::PositionType::ABSOLUTE);
    this->avatarView->setPositionTop(0);
    this->avatarView->setPositionLeft(0);
    this->avatarView->setDimensions(76, 76);
    avatar->addView(this->avatarView);
    headerRow->addView(avatar);

    brls::Box* nameColumn = new brls::Box(brls::Axis::COLUMN);
    nameColumn->setGrow(1);

    this->nicknameLabel = new brls::Label();
    this->nicknameLabel->setFontSize(28);
    this->nicknameLabel->setTextColor(theme["cloud/text"]);
    this->nicknameLabel->setHeight(34);
    this->nicknameLabel->setSingleLine(true);
    nameColumn->addView(this->nicknameLabel);

    this->memberLabel = new brls::Label();
    this->memberLabel->setFontSize(14);
    this->memberLabel->setTextColor(theme["cloud/text_secondary"]);
    this->memberLabel->setHeight(18);
    this->memberLabel->setMarginTop(4);
    this->memberLabel->setSingleLine(true);
    nameColumn->addView(this->memberLabel);

    headerRow->addView(nameColumn);

    // Drive switcher: icon in the top-right corner of the account card.
    this->switchButton = new brls::Box(brls::Axis::ROW);
    this->switchButton->setAlignItems(brls::AlignItems::CENTER);
    this->switchButton->setJustifyContent(brls::JustifyContent::CENTER);
    this->switchButton->setDimensions(40, 40);
    this->switchButton->setMarginLeft(12);
    this->switchButton->setCornerRadius(20);
    this->switchButton->setHighlightCornerRadius(20);
    this->switchButton->setBackgroundColor(theme["cloud/surface_alt"]);
    this->switchButton->setFocusable(true);

    SwapArrowsView* arrows = new SwapArrowsView();
    arrows->setDimensions(22, 18);
    this->switchButton->addView(arrows);

    this->switchButton->registerAction(
        "cloud/profile/switch"_i18n, brls::BUTTON_A, [this](brls::View*) {
            this->openProviderMenu();
            return true;
        });
    this->switchButton->registerClickAction([this](brls::View*) {
        this->openProviderMenu();
        return true;
    });
    this->switchButton->addGestureRecognizer(
        new brls::TapGestureRecognizer(this->switchButton));
    headerRow->addView(this->switchButton);

    card->addView(headerRow);

    // Storage usage block, hidden while signed out or before capacity loads.
    this->capacityBox = new brls::Box(brls::Axis::COLUMN);
    this->capacityBox->setMarginTop(14);

    brls::Box* capacityRow = new brls::Box(brls::Axis::ROW);
    capacityRow->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* capacityTitle = new brls::Label();
    capacityTitle->setText("cloud/profile/capacity"_i18n);
    capacityTitle->setFontSize(14);
    capacityTitle->setTextColor(theme["cloud/text_secondary"]);
    capacityTitle->setHeight(18);
    capacityTitle->setGrow(1);
    capacityRow->addView(capacityTitle);

    this->capacityValue = new brls::Label();
    this->capacityValue->setFontSize(14);
    this->capacityValue->setTextColor(theme["cloud/text_secondary"]);
    this->capacityValue->setHeight(18);
    capacityRow->addView(this->capacityValue);
    this->capacityBox->addView(capacityRow);

    this->capacityBar = new StorageBar();
    this->capacityBar->setHeight(8);
    this->capacityBar->setMarginTop(8);
    this->capacityBar->setWidthPercentage(100);
    this->capacityBox->addView(this->capacityBar);

    card->addView(this->capacityBox);
    this->content->addView(card);

    // --- Actions ------------------------------------------------------------
    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setMarginTop(12);

    this->refreshTile =
        new ActionTile("cloud/profile/refresh"_i18n, [this] { this->refreshAccount(); });
    this->refreshTile->setWidth(0);
    this->refreshTile->setGrow(1);
    // The gap rides on the refresh tile instead of a spacer view: while signed
    // out the refresh tile is hidden, and a spacer would leave the login button
    // visibly inset from the right edge.
    this->refreshTile->setMarginRight(16);
    actions->addView(this->refreshTile);

    this->switchTile =
        new ActionTile("cloud/profile/switch_account"_i18n,
                       [this] { this->openAccountPicker(); });
    this->switchTile->setWidth(0);
    this->switchTile->setGrow(1);
    this->switchTile->setMarginRight(16);
    actions->addView(this->switchTile);

    this->accountTile =
        new ActionTile("cloud/profile/logout"_i18n, [this] {
            if (this->loggedIn)
                this->logout();
            else
                this->openLogin();
        });
    this->accountTile->setWidth(0);
    this->accountTile->setGrow(1);
    actions->addView(this->accountTile);

    this->content->addView(actions);

    // --- Settings -----------------------------------------------------------
    // Cache cleaning, update check and the home-menu shortcut moved into the
    // settings page, together with the playback options.
    brls::Box* settingsRow = new brls::Box(brls::Axis::ROW);
    settingsRow->setMarginTop(10);

    ActionTile* settingsTile = new ActionTile(
        "cloud/profile/settings"_i18n,
        [] { brls::Application::pushActivity(new SettingsPage()); },
        "cloud/profile/settings_detail"_i18n);
    settingsTile->setWidth(0);
    settingsTile->setGrow(1);
    settingsRow->addView(settingsTile);
    this->content->addView(settingsRow);

    // --- Live TV entry + info column ----------------------------------------
    // 这一行是「我的」的收尾：左边半屏宽是看电视的入口卡（整节从设置页挪过来
    // 的，它藏得太深了），右边竖着排功能介绍 / 操作指南 / 关于三个按钮。
    //
    // alignItems 用 STRETCH：两边上下边缘对齐，右栏三块瓦片撑到多高，入口卡就
    // 多高。卡片内部靠一层弹簧把分隔线与最近观看压到底部，多出来的空间留在
    // 标题下面 —— 没有最近观看时（罕见，补位会填上）卡片中间会空着。
    brls::Box* entryRow = new brls::Box(brls::Axis::ROW);
    entryRow->setMarginTop(12);
    entryRow->setAlignItems(brls::AlignItems::STRETCH);
    this->entryRow = entryRow;
    this->rebuildTvCard();

    brls::Box* infoColumn = new brls::Box(brls::Axis::COLUMN);
    // 与看电视卡对称：宽度归零、grow 平分，各占入口行的一半。缺 setWidth(0) 的话，
    // 右栏会带着它内容的自然宽度起步，grow 分到的一样多，于是总比卡片宽 ——
    // 「各占一半」就只剩卡片那半边是对的。
    infoColumn->setWidth(0);
    infoColumn->setGrow(1);
    infoColumn->setShrink(0);

    // 打赏排在第一格（原先是功能介绍的位置）。它比另外三格更该被看见：付费在站
    // 外完成，这一格是唯一的入口。
    ActionTile* tipTile = new ActionTile(
        "cloud/profile/tip"_i18n,
        [] { brls::Application::pushActivity(new TipPage()); },
        "cloud/profile/tip_detail"_i18n);
    tipTile->setMarginBottom(10);
    infoColumn->addView(tipTile);

    // 功能介绍与操作指南是「看一眼就够了」的两格，并排各占一半，省一行高度。
    brls::Box* infoPair = new brls::Box(brls::Axis::ROW);
    infoPair->setMarginBottom(10);

    // 并排两格要各占一半，就得同时关掉收缩：borealis 的行布局先按 shrink 压小
    // 内容，grow 再分剩余空间 —— 只给 grow 的话两格会被压成各自文字那么宽。
    // 间距走 infoPair 自己的 padding，不给子 view 设 margin：margin 会参与
    // 焦点导航的区域计算，多出来的那 10px 会让「功能介绍」单独成一个区。
    infoPair->setPaddingRight(10);
    ActionTile* featuresTile =
        new ActionTile("cloud/profile/features"_i18n, [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::Features));
        });
    featuresTile->setWidth(0);
    featuresTile->setGrow(1);
    featuresTile->setShrink(0);
    infoPair->addView(featuresTile);

    ActionTile* controlsTile =
        new ActionTile("cloud/profile/controls"_i18n, [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::Controls));
        });
    controlsTile->setWidth(0);
    controlsTile->setGrow(1);
    controlsTile->setShrink(0);
    infoPair->addView(controlsTile);

    // 并排两格之间左右互访走显式路由。默认路由本来也能走，但显式更稳 —— 尤其
    // 下面 wireCardFocus 会给「每行最左」的格子把 LEFT 指到看电视卡，若不显式接
    // 上 controlsTile→featuresTile，controlsTile 会被那条覆盖，按左键直接从「操作
    // 指南」跳到卡片，跳过「功能介绍」。
    featuresTile->setCustomNavigationRoute(brls::FocusDirection::RIGHT,
                                           controlsTile);
    controlsTile->setCustomNavigationRoute(brls::FocusDirection::LEFT,
                                           featuresTile);

    infoColumn->addView(infoPair);

    ActionTile* aboutTile =
        new ActionTile("cloud/profile/about"_i18n, [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::About));
        });
    infoColumn->addView(aboutTile);

    entryRow->addView(infoColumn);
    this->content->addView(entryRow);
    // 只有「每一行最左」的格子把 LEFT 指到看电视卡；controlsTile 的 LEFT 已经在上
    // 面显式接回 featuresTile，不能再进这份名单，否则 wireCardFocus 会把它覆盖掉。
    this->rightTiles = {tipTile, featuresTile, aboutTile};
    this->wireCardFocus();
}

/// 卡片和右栏之间的左右键路由。卡片会被重建（历史 / 补位变化），每建好一张
/// 都要把「每行最左」的格子（打赏 / 功能介绍 / 关于）的 LEFT 重新指向它 —— 否
/// 则旧指针悬空。操作指南那一格不在名单里，它的 LEFT 走显式路由回功能介绍。
void ProfilePage::wireCardFocus() {
    if (!this->tvCard) return;
    for (brls::View* tile : this->rightTiles)
        tile->setCustomNavigationRoute(brls::FocusDirection::LEFT,
                                       this->tvCard);
    if (!this->rightTiles.empty())
        this->tvCard->setCustomNavigationRoute(brls::FocusDirection::RIGHT,
                                               this->rightTiles[0]);
}

void ProfilePage::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    TraceLog::instance().add("profile: willAppear");
    // 看电视回来以后，上次看的台变了 —— 卡片得跟着换。
    TraceLog::instance().add("profile: rebuild card");
    this->rebuildTvCard();
    TraceLog::instance().add("profile: card rebuilt");
    this->refreshAccount();
    TraceLog::instance().add("profile: account refreshed");
}

void ProfilePage::refreshAccount() {
    auto provider = DriveManager::instance().current();
    if (!provider) return;

    this->loggedIn = provider->isLoggedIn();
    this->applyAccount();

    if (!this->loggedIn) return;

    // Ignore taps while a request is already in flight.
    if (this->refreshing) return;
    this->refreshing = true;
    const uint64_t request = ++this->accountRequest;
    this->refreshTile->setTitle("cloud/profile/refreshing"_i18n);

    // A provider whose request never completes must not leave the card stuck on
    // "refreshing" forever: a stalled request has no reply to reset it.
    brls::delay(25000, [this, alive = this->alive, request] {
        if (!*alive || this->accountRequest != request) return;
        this->refreshing = false;
        this->refreshTile->setTitle("cloud/profile/refresh"_i18n);
    });

    provider->accountInfo(
        [this, alive = this->alive, request](const AccountInfo& info,
                                             const std::string& error) {
            brls::sync([this, alive, request, info, error] {
                if (!*alive || this->accountRequest != request) return;
                this->refreshing = false;
                this->refreshTile->setTitle("cloud/profile/refresh"_i18n);
                if (error.empty()) {
                    this->account = info;
                } else if (isAuthError(error)) {
                    // The saved cookie/token is no longer accepted: drop back
                    // to the signed-out card and point at the login action.
                    this->loggedIn = false;
                    this->account = AccountInfo();
                    brls::Application::notify(
                        "cloud/login/session_expired"_i18n);
                } else {
                    brls::Application::notify(error);
                }
                this->applyAccount();
            });
        });
}

void ProfilePage::applyAccount() {
    auto& manager = DriveManager::instance();
    auto provider = manager.current();
    if (!provider) return;

    brls::Theme theme = brls::Application::getTheme();

    bool multipleProviders = manager.providers().size() > 1;
    this->switchButton->setVisibility(multipleProviders
                                          ? brls::Visibility::VISIBLE
                                          : brls::Visibility::GONE);
    const bool isSmb = provider->kind() == "smb";

    if (!this->loggedIn) {
        this->avatarLabel->setText("?");
        this->loadAvatar(std::string());
        this->nicknameLabel->setText("cloud/profile/guest"_i18n);
        this->nicknameLabel->setTextColor(theme["cloud/text_secondary"]);
        // The saved account keeps the login button tied to a concrete entry,
        // which matters once a type holds several accounts.
        this->memberLabel->setText(brls::getStr("cloud/profile/current_account",
                                                this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
        this->capacityBox->setVisibility(brls::Visibility::GONE);
        this->refreshTile->setVisibility(brls::Visibility::GONE);
        this->accountTile->setTitle(provider->kind() == "smb"
                                        ? "cloud/smb/configure"_i18n
                                    : provider->kind() == "fnos"
                                        ? "cloud/fnos/configure"_i18n
                                    : provider->kind() == "webdav"
                                        ? "cloud/webdav/configure"_i18n
                                    : provider->kind() == "jellyfin"
                                        ? "cloud/jellyfin/configure"_i18n
                                        : "cloud/profile/login"_i18n);
        return;
    }

    std::string nickname = this->account.nickname.empty()
                               ? "cloud/profile/unknown"_i18n
                               : this->account.nickname;
    this->avatarLabel->setText(firstCharacter(nickname));
    this->loadAvatar(this->account.avatarUrl);
    this->nicknameLabel->setText(nickname);
    this->nicknameLabel->setTextColor(theme["cloud/text"]);

    // Name the saved account after its nickname, so a switch list with several
    // accounts of one service stays readable. Only the default name is
    // replaced: a numbered or user named entry keeps what it has.
    if (!isSmb && !this->account.nickname.empty()) {
        const Connection saved =
            ConnectionStore::instance().find(provider->connectionId());
        if (saved.valid() && saved.name == provider->name())
            ConnectionStore::instance().rename(saved.id,
                                               this->account.nickname);
    }

    if (isSmb) {
        // Shares are accounts: the subtitle names the saved account the
        // sign-in / sign-out button acts on.
        this->memberLabel->setText(
            brls::getStr("cloud/profile/current_account", this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else if (!this->account.memberType.empty()) {
        this->memberLabel->setText(this->account.memberType);
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else if (this->accountLabel() != nickname) {
        // Several accounts of one service: name the active one, unless it is
        // already the nickname above.
        this->memberLabel->setText(
            brls::getStr("cloud/profile/current_account", this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else {
        this->memberLabel->setVisibility(brls::Visibility::GONE);
    }

    if (this->account.totalCapacity > 0) {
        double used = (double)this->account.usedCapacity;
        double total = (double)this->account.totalCapacity;
        this->capacityValue->setText(formatBytes(this->account.usedCapacity) +
                                     " / " + formatBytes(this->account.totalCapacity));
        this->capacityBar->setProgress((float)(used / total));
        this->capacityBox->setVisibility(brls::Visibility::VISIBLE);
    } else {
        this->capacityBox->setVisibility(brls::Visibility::GONE);
    }

    // Refreshing only re-reads quota / profile data, which shares do not have.
    this->refreshTile->setVisibility(isSmb ? brls::Visibility::GONE
                                           : brls::Visibility::VISIBLE);
    this->accountTile->setTitle("cloud/profile/logout"_i18n);
}

std::string ProfilePage::accountLabel() const {
    auto provider = DriveManager::instance().current();
    if (!provider) return std::string();
    const Connection saved =
        ConnectionStore::instance().find(provider->connectionId());
    return saved.valid() ? saved.name : provider->name();
}

void ProfilePage::loadAvatar(const std::string& rawUrl) {
    std::string url = rawUrl;
    if (url.rfind("//", 0) == 0) url = "https:" + url;
    if (url == this->avatarUrl) return;
    this->avatarUrl = url;
    if (this->avatarView) this->avatarView->clear();
    if (url.empty()) return;

    cpr::async([this, alive = this->alive, url] {
        nxkit::HttpClient client;
        client.setTimeout(15000);
        nxkit::HttpResult result = client.get(url);
        brls::sync([this, alive, url, ok = result.ok,
                    body = result.body] {
            if (!*alive || url != this->avatarUrl) return;
            if (!ok || body.empty() || !this->avatarView) return;
            this->avatarView->setImageData(body);
        });
    });
}

void ProfilePage::openLogin() {
    brls::Application::pushActivity(new LoginPage());
}

void ProfilePage::openTvPage() {
    TraceLog::instance().add("profile: open tv page");
    // 还没设源就先要一个：入口按钮这时候写的就是「设置频道源」，弹三选一。
    if (iptvSource().empty()) {
        this->openSourceMenu();
        return;
    }
    brls::Application::pushActivity(new TvPage());
}

/// 卡片要画的最近看过的台。历史是这一版才有的键，老配置里只有 tv_last_channel。
std::vector<TvRecentChannel> ProfilePage::watchedHistory() const {
    std::vector<TvRecentChannel> recent;
    const nlohmann::json& root = nxkit::Config::instance().data();
    if (root.contains("player") && root["player"].contains("tv_recent")) {
        for (const nlohmann::json& item : root["player"]["tv_recent"]) {
            if (!item.is_object()) continue;
            TvRecentChannel entry;
            entry.name = item.value("n", std::string());
            entry.logo = item.value("l", std::string());
            entry.group = item.value("g", std::string());
            if (!entry.name.empty()) recent.push_back(entry);
        }
    }
    return recent;
}

/// 卡片的内容（最近看过的台、副标题、按钮文案）都是构造时定死的，变了就重建。
void ProfilePage::rebuildTvCard() {
    if (!this->entryRow) return;
    const std::vector<TvRecentChannel> recent = this->watchedHistory();
    this->buildTvCard(recent);
    // 历史不满三块就拿播放列表的头几个台补位：半张空卡比多画几块难看得多。
    if (recent.size() < 3) this->fetchSuggestedChannels();
}

void ProfilePage::buildTvCard(const std::vector<TvRecentChannel>& recent) {
    if (!this->entryRow) return;

    // 内容指纹：一样就别重建（willAppear 每次进这一页都会跑）。频道源也算在
    // 里面 —— 按钮文案取决于有没有源，设完源回来卡片得跟着改口。
    std::string fingerprint = iptvSource() + "\n";
    for (const auto& item : recent)
        fingerprint += item.name + "|" + item.logo + "|" + item.group + ";";
    if (this->tvCard && fingerprint == this->cardFingerprint) return;
    this->cardFingerprint = fingerprint;

    // 焦点原来在旧卡片里吗？在的话重建完要还回去，否则按键就没了着落。
    bool focusInCard = false;
    for (brls::View* view = brls::Application::getCurrentFocus(); view;
         view = view->getParent()) {
        if (view == this->tvCard) {
            focusInCard = true;
            break;
        }
    }

    if (this->tvCard) {
        // removeView 会立刻释放旧卡片，而卡片里的瓦片可能正拿着焦点。摘掉之前先
        // 把两处引用清干净：currentFocus（按键时要在它身上查导航路由）和
        // entryRow 的 lastFocusedView（getDefaultFocus 会解引用它）。留着悬空
        // 指针，下一次按键或换焦点就崩在已销毁的 View 上。
        TraceLog::instance().add("card: tearing the old one down");
        // 只有焦点真在旧卡片里才需要摘：先无条件清掉的话，焦点原本停在别处
        // （比如标签栏）就会变成「无人持有焦点」，而 borealis 的
        // setInputType(GAMEPAD) 会直接解引用 currentFocus —— 下一次按键就崩。
        if (focusInCard) brls::Application::clearFocus();
        this->entryRow->setLastFocusedView(nullptr);
        this->entryRow->removeView(this->tvCard);
    }
    TvEntryCard* card = new TvEntryCard(recent, [this] {
        this->openTvPage();
    });
    card->openRecent = [this](const std::string& name,
                              const std::string& logo) {
        this->openRecentChannel(name, logo);
    };
    card->setWidth(0);
    card->setGrow(1);
    card->setMarginRight(16);
    // 先把新卡片存进成员再连线：wireCardFocus 读的就是这个成员，晚一步它就还
    // 指着刚被释放的旧卡片。
    this->tvCard = card;
    // 卡片和右栏之间也断链（entryRow 的两个子节点都是 COLUMN，左右键在它们
    // 身上轴不匹配），同样显式接上。
    this->wireCardFocus();
    this->entryRow->addView(card, 0);
    TraceLog::instance().add("card: new card attached");
    // 焦点原来在旧卡片里就还给新卡片。无条件抢会把每次进这一页的焦点都拽到
    // 卡片上 —— 用户多半停在标签栏或者上一行的按钮上。
    if (focusInCard) brls::Application::giveFocus(card);
}

/// 播放列表里的前几个台，补进卡片当快捷入口。列表是内存缓存的，第二次以后
/// 是同步就能拿到的量级。
void ProfilePage::fetchSuggestedChannels() {
    if (this->suggesting) return;
    this->suggesting = true;
    cpr::async([this, alive = this->alive] {
        IptvSnapshot snapshot;
        try {
            snapshot = iptvSnapshot(false);
        } catch (...) {
            snapshot.error = "suggested";
        }
        std::vector<TvRecentChannel> picked;
        for (const IptvChannel& channel : snapshot.channels) {
            if (picked.size() == 3) break;
            if (channel.name.empty() || channel.urls.empty()) continue;
            picked.push_back({channel.name, channel.logo,
                              stripEmoji(channel.group)});
        }
        brls::sync([this, alive, picked] {
            if (!*alive) return;
            this->suggesting = false;
            std::vector<TvRecentChannel> recent = this->watchedHistory();
            for (const auto& item : picked) {
                if (recent.size() >= 3) break;
                bool duplicate = false;
                for (const auto& have : recent)
                    if (have.name == item.name) duplicate = true;
                if (!duplicate) recent.push_back(item);
            }
            this->buildTvCard(recent);
        });
    });
}

/// 点最近看过的某一块瓦片：把它设成"上次看的台"再进看电视页 —— TvPage 起播时
/// 就是照着这个键找回那个台的。
void ProfilePage::openRecentChannel(const std::string& name,
                                    const std::string& logo) {
    TraceLog::instance().add("profile: open recent " + name);
    auto& config = nxkit::Config::instance();
    config.setString("player.tv_last_channel", name);
    config.setString("player.tv_last_logo", logo);
    config.save();
    brls::Application::pushActivity(new TvPage());
}

/// 频道源三选一：SD 卡导入 / 自己输地址 / 局域网共享。以前只有「按 A 要源」
/// 一条路，SD 卡里现成的 m3u 和手机扫码这两条路都看不见。
///
/// 用 Dropdown（跟「选择网盘」同一个弹窗）：三个选项都是"选一项然后开下一层"，
/// 没有谁更危险，卡片弹窗反而多一层视觉。
void ProfilePage::openSourceMenu() {
    TraceLog::instance().add("profile: open source menu");
    const std::vector<std::string> options = {
        "cloud/tv/menu_from_card"_i18n, "cloud/tv/menu_type"_i18n,
        "cloud/tv/menu_lan"_i18n};

    // Dropdown 先跑选中回调再退栈，在回调里推新界面会把 dropdown 自己替换掉，
    // 所以回调只记选择，动作放到退栈之后的 dismiss 回调里。
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/settings/tv_source"_i18n, options,
        [choice](int picked) { *choice = picked; }, 0, [this, choice](int) {
            switch (*choice) {
                case 0:
                    brls::Application::pushActivity(new LocalFilePickerPage(
                        [this](const std::vector<std::string>& paths) {
                            if (paths.empty()) return;
                            iptvSetSource(paths[0]);
                            this->rebuildTvCard();
                        },
                        std::string("sdmc:/"), brls::getStr("cloud/tv/import"),
                        std::string(), true));
                    break;
                case 1:
                    this->openTvSource();
                    break;
                case 2: {
                    const std::string url = SdShare::instance().url();
                    if (url.empty()) {
                        brls::Application::notify(
                            "cloud/settings/share_disabled"_i18n);
                        break;
                    }
                    presentShareInfo(url);
                    break;
                }
                default:
                    break;
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

/// 频道源：输一个 m3u 的 URL，或者 sdmc: 路径。存完卡片上的副标题跟着变；
/// 本来是空的就顺手把看电视页推出去，省得再点一次。
void ProfilePage::openTvSource() {
    const bool wasEmpty = iptvSource().empty();
    brls::Application::getImeManager()->openForText(
        [this, wasEmpty](std::string typed) {
            // iptvSetSource() trims and drops the cached playlist, so the next
            // open fetches the new list.
            iptvSetSource(typed);
            const std::string saved = iptvSource();
            brls::sync([this, saved, wasEmpty] {
                // 源变了卡片本身不变（它只显示上次看的台），但没源时点卡片就是
                // 为了要源，存完直接进去。
                if (wasEmpty && !saved.empty())
                    brls::Application::pushActivity(new TvPage());
            });
        },
        brls::getStr("cloud/settings/tv_source"),
        brls::getStr("cloud/tv/source_hint"), 512, iptvSource());
}

void ProfilePage::logout() {
    auto provider = DriveManager::instance().current();
    if (!provider) return;

    // The SMB share / WebDAV / 飞牛 / Jellyfin account has no QR step: signing
    // out means configuring the connection again, so it must not talk about
    // scanning a code.
    std::string confirm = provider->kind() == "smb"
                              ? "cloud/smb/logout_confirm"_i18n
                          : provider->kind() == "fnos"
                              ? "cloud/fnos/logout_confirm"_i18n
                          : provider->kind() == "webdav"
                              ? "cloud/webdav/logout_confirm"_i18n
                          : provider->kind() == "jellyfin"
                              ? "cloud/jellyfin/logout_confirm"_i18n
                              : "cloud/profile/logout_confirm"_i18n;
    brls::Dialog* dialog = new brls::Dialog(confirm);
    dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
    dialog->addButton("cloud/profile/logout"_i18n, [this]() {
        auto current = DriveManager::instance().current();
        if (!current) return;
        current->logout();
        this->loggedIn = false;
        this->refreshing = false;
        this->account = AccountInfo();
        this->applyAccount();
        brls::Application::notify("cloud/profile/logged_out"_i18n);
    });
    dialog->setCancelable(true);
    dialog->open();
}

void showProviderPicker(std::function<void()> onChanged) {
    auto& manager = DriveManager::instance();
    if (manager.providers().size() <= 1) return;

    // One entry per drive type: saved SMB shares are accounts of "smb" and are
    // picked from the account list instead of cluttering this menu.
    static const char* kinds[] = {"quark", "aliyun", "115", "baidu",
                                  "189",   "smb",    "webdav", "fnos",
                                  "jellyfin"};
    std::vector<std::string> names;
    std::vector<std::shared_ptr<DriveProvider>> targets;
    auto current = manager.current();
    int selected = 0;

    for (const char* kind : kinds) {
        auto provider = manager.findKind(kind);
        if (!provider && std::string(kind) != "smb") continue;
        // The SMB entry keeps its type name even when the share itself has a
        // custom connection name.
        names.push_back(std::string(kind) == "smb" ? "网络邻居(smb)"
                                                   : provider->name());
        targets.push_back(provider);
        if (current && current->kind() == kind)
            selected = (int)names.size() - 1;
    }

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/profile/provider"_i18n, names,
        [targets, onChanged](int choice) {
            if (choice < 0 || choice >= (int)targets.size()) return;
            auto target = targets[choice];
            if (!target) return;
            auto& mgr = DriveManager::instance();
            if (mgr.current() && mgr.current()->id() == target->id()) return;
            mgr.setCurrent(target->id());
            refreshProviderBadge();
            if (onChanged) onChanged();
        },
        selected,
        [targets](int choice) {
            // Pushing from the selection callback would replace the dropdown
            // activity instead of popping it, so the form opens here.
            if (choice < 0 || choice >= (int)targets.size()) return;
            if (targets[choice]) return;
            openSmbForm();
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void ProfilePage::openAccountPicker() {
    auto& manager = DriveManager::instance();
    auto current = manager.current();
    if (!current) return;

    const std::string kind = current->kind();
    const std::string currentId = current->connectionId();

    std::vector<std::string> names;
    // Connection id per row; the "add account" row below has none.
    std::vector<std::string> ids;
    int selected = 0;

    const std::string notLoggedIn = "cloud/profile/not_logged_in"_i18n;
    for (const auto& connection : ConnectionStore::instance().byProvider(kind)) {
        auto provider = manager.find(kind + ":" + connection.id);
        // The sign-in state is part of the row, so switching to a signed-out
        // account is not a surprise.
        const bool signedIn = provider && provider->isLoggedIn();

        std::string label = connection.name;
        if (kind == "smb") {
            // A browse connection stores no share: label it with the server
            // instead of the share name it was created from.
            const SmbConfig saved =
                ConnectionStore::instance().smbConfig(connection.id);
            if (saved.share.empty() && !saved.server.empty())
                label = saved.server;
        } else if (connection.id == currentId && this->loggedIn &&
                   !this->account.nickname.empty()) {
            label = this->account.nickname;
        }
        if (!signedIn) label += notLoggedIn;

        names.push_back(label);
        ids.push_back(connection.id);
        if (connection.id == currentId) selected = (int)names.size() - 1;
    }
    names.push_back("cloud/profile/add_account"_i18n);

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/profile/switch_account"_i18n, names,
        [ids, kind](int choice) {
            if (choice < 0 || choice >= (int)ids.size()) return;
            auto& mgr = DriveManager::instance();
            const std::string target = kind + ":" + ids[choice];
            if (mgr.current() && mgr.current()->id() == target) return;
            mgr.setCurrent(target);
            refreshProviderBadge();
        },
        selected,
        [this, alive = this->alive, current, ids, kind](int choice) {
            if (!*alive) return;
            if (choice != (int)ids.size()) return;
            // A share brings its own form; the other drives get a fresh account
            // so signing in never overwrites the one already saved.
            if (kind == "smb") {
                openSmbForm();
                return;
            }
            auto& mgr = DriveManager::instance();
            const std::string previousId =
                current ? current->id() : std::string();
            const Connection created = ConnectionStore::instance().add(
                kind, current ? current->name() : kind);
            mgr.reloadConnections();
            mgr.setCurrent(kind + ":" + created.id);
            refreshProviderBadge();
            brls::Application::pushActivity(new LoginPage(true, previousId));
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void ProfilePage::openProviderMenu() {
    showProviderPicker([this, alive = this->alive] {
        if (!*alive) return;
        this->account = AccountInfo();
        this->refreshAccount();
    });
}

void ProfilePage::reload() {
    this->account = AccountInfo();
    this->refreshing = false;
    this->refreshAccount();
}

}  // namespace cloud
