//
// cloud: bookshelf tab (local ebooks + comics, continue reading, covers).
//

#include "cloud/pages/bookshelf_page.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <borealis/core/cache_helper.hpp>
#include <borealis/core/touch/tap_gesture.hpp>
#include <cpr/async.h>
#include <stb_image.h>

#include "cloud/main_activity.hpp"
#include "cloud/pages/comic_reader.hpp"
#include "cloud/pages/pdf_viewer.hpp"
#include "cloud/pages/sd_file_page.hpp"
#include "cloud/pages/text_reader.hpp"
#include "cloud/ui/loading_spinner.hpp"
#include "cloud/ui/progress_line.hpp"
#include "nxkit/config.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// Roughly 30 characters per line at font 26: enough for the shelf heading.
std::string formatBytes(uint64_t bytes) {
    char buffer[48];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.0f KB", (double)bytes / 1024.0);
    else
        snprintf(buffer, sizeof(buffer), "%llu B",
                 (unsigned long long)bytes);
    return buffer;
}

std::string formatDate(int64_t seconds) {
    if (seconds <= 0) return std::string();
    time_t value = (time_t)seconds;
    struct tm info;
    if (!localtime_r(&value, &info)) return std::string();
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d", &info);
    return buffer;
}

std::string lowerCopy(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)tolower(c); });
    return out;
}

std::string formatLabel(const BookEntry& entry) {
    if (entry.comic) return "cloud/book/format_comic"_i18n;
    if (entry.format == "epub") return "EPUB";
    if (entry.format == "txt") return "TXT";
    if (entry.format == "md" || entry.format == "markdown") return "Markdown";
    if (entry.format == "pdf") return "PDF";
    std::string upper = entry.format;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char c) { return (char)toupper(c); });
    return upper;
}

std::string readingState(const BookEntry& entry) {
    if (entry.progress >= 0.995) return "cloud/book/finished"_i18n;
    if (entry.progress <= 0.001) return "cloud/book/unread"_i18n;
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%d", (int)(entry.progress * 100));
    return brls::getStr("cloud/book/read_percent", buffer);
}

bool isRecent(int64_t seconds) {
    return seconds > 0 && (int64_t)time(nullptr) - seconds < 7 * 24 * 3600;
}

/// NanoVG text wrapping used by the generated covers.
std::vector<std::string> wrapCoverText(NVGcontext* vg, const std::string& text,
                                       float size, float maxWidth,
                                       int maxLines) {
    std::vector<std::string> lines;
    std::string line;
    bool truncated = false;
    nvgFontSize(vg, size);
    for (size_t i = 0; i < text.size();) {
        size_t length = 1;
        const unsigned char lead = (unsigned char)text[i];
        if (lead >= 0xF0)
            length = 4;
        else if (lead >= 0xE0)
            length = 3;
        else if (lead >= 0xC0)
            length = 2;

        const std::string next = line + text.substr(i, length);
        float bounds[4];
        nvgTextBounds(vg, 0, 0, next.c_str(), nullptr, bounds);
        if (bounds[2] - bounds[0] > maxWidth && !line.empty()) {
            lines.push_back(line);
            line.clear();
            if ((int)lines.size() >= maxLines) {
                truncated = true;
                break;
            }
            continue;
        }
        line = next;
        i += length;
    }
    if (!line.empty() && (int)lines.size() < maxLines) lines.push_back(line);
    if (lines.empty()) lines.push_back("?");
    if (truncated && !lines.empty()) lines.back() += "…";
    return lines;
}

/// Generated cover for books without an extractable picture: a coloured
/// gradient, a spine, the title and a format badge.
class CoverArtView : public brls::View {
public:
    CoverArtView(std::string title, std::string format)
        : text(std::move(title)), format(std::move(format)) {
        this->setFocusable(false);
        uint32_t hash = 2166136261u;
        for (unsigned char c : this->text) {
            hash ^= c;
            hash *= 16777619u;
        }
        this->palette = (int)(hash % 6);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        nvgFontFaceId(vg, brls::Application::getDefaultFont());

        struct Palette {
            NVGcolor top;
            NVGcolor bottom;
        };
        static const Palette palettes[] = {
            {nvgRGB(64, 92, 138), nvgRGB(28, 40, 66)},
            {nvgRGB(130, 92, 58), nvgRGB(62, 40, 30)},
            {nvgRGB(62, 118, 96), nvgRGB(24, 54, 44)},
            {nvgRGB(116, 66, 108), nvgRGB(50, 28, 48)},
            {nvgRGB(132, 76, 62), nvgRGB(58, 32, 30)},
            {nvgRGB(76, 86, 118), nvgRGB(32, 36, 56)},
        };
        const Palette& palette = palettes[this->palette];

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 10.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, x, y, x, y + height,
                                          palette.top, palette.bottom));
        nvgFill(vg);

        // Book spine and a soft highlight, so the rectangle reads as a cover.
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width * 0.07f, height);
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 48));
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, x + width * 0.95f, y + height * 0.12f, width * 0.5f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 10));
        nvgFill(vg);

        if (width < 80) {
            // Tiny thumbnail (continue-reading card): first two characters.
            std::string glyphs;
            for (size_t i = 0; i < this->text.size() && glyphs.size() < 9;) {
                size_t length = 1;
                const unsigned char lead = (unsigned char)this->text[i];
                if (lead >= 0xF0)
                    length = 4;
                else if (lead >= 0xE0)
                    length = 3;
                else if (lead >= 0xC0)
                    length = 2;
                glyphs += this->text.substr(i, length);
                i += length;
                if (glyphs.size() >= 6) break;
            }
            nvgFontSize(vg, std::max(10.0f, width * 0.26f));
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 230));
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgText(vg, x + width * 0.53f, y + height * 0.5f, glyphs.c_str(),
                    nullptr);
            return;
        }

        const float fontSize = std::min(22.0f, width * 0.14f);
        const float lineHeight = fontSize * 1.4f;
        // draw() runs at 60 fps; wrapping the title re-measures every glyph, so
        // cache the result until the cell is laid out at a different width.
        if (this->cachedWidth != width) {
            this->cachedWidth = width;
            this->cachedLines = wrapCoverText(vg, this->text, fontSize,
                                              width - 34.0f, 4);
            const float badgeFont = std::max(10.0f, width * 0.075f);
            nvgFontSize(vg, badgeFont);
            float badgeBounds[4];
            nvgTextBounds(vg, 0, 0, this->format.c_str(), nullptr,
                          badgeBounds);
            this->cachedBadgeWidth = badgeBounds[2] - badgeBounds[0];
        }
        const std::vector<std::string>& lines = this->cachedLines;
        float startY = y + height * 0.5f -
                       (lines.size() - 1) * lineHeight * 0.5f;
        nvgFontSize(vg, fontSize);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 235));
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        for (size_t i = 0; i < lines.size(); i++)
            nvgText(vg, x + width * 0.53f, startY + i * lineHeight,
                    lines[i].c_str(), nullptr);

        // Format badge at the bottom.
        nvgFontSize(vg, std::max(10.0f, width * 0.075f));
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        float badgeSize = std::max(10.0f, width * 0.075f);
        const float textWidth = this->cachedBadgeWidth;
        const float padding = 7.0f;
        const float badgeX = x + width * 0.12f;
        const float badgeY = y + height - 22.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, badgeX, badgeY - badgeSize * 0.75f,
                       textWidth + padding * 2, badgeSize * 1.5f,
                       badgeSize * 0.75f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 34));
        nvgFill(vg);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 220));
        nvgText(vg, badgeX + padding, badgeY, this->format.c_str(), nullptr);
    }

private:
    std::string text;
    std::string format;
    int palette = 0;
    float cachedWidth = -1.0f;
    std::vector<std::string> cachedLines;
    float cachedBadgeWidth = 0.0f;
};

/// Common base for shelf entries so the page can restore focus by book path.
class ShelfTile : public brls::Box {
public:
    const std::string& bookPath() const { return this->path; }

protected:
    std::string path;
};

void applyTileStyle(brls::Box* tile) {
    brls::Theme theme = brls::Application::getTheme();
    const bool focused = tile->isFocused();
    tile->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                     : theme["cloud/surface"]);
    tile->setBorderColor(theme["brls/accent"]);
    tile->setBorderThickness(focused ? 2.0f : 0.0f);
}

/// Reads and decodes a local cover away from the UI thread. The texture is
/// cached by path, so later shelf rebuilds only pay for a cache lookup.
/// `alive` guards the image pointer when the shelf is rebuilt mid-decode.
void loadCoverAsync(brls::Image* image, std::string path,
                    std::shared_ptr<bool> alive) {
    const int cached = brls::TextureCache::instance().getCache(path);
    if (cached > 0) {
        image->setFreeTexture(false);
        image->innerSetImage(cached);
        return;
    }
    cpr::async([image, path = std::move(path), alive] {
        int width = 0;
        int height = 0;
        int channels = 0;
        stbi_uc* pixels = stbi_load(path.c_str(), &width, &height, &channels, 4);
        if (!pixels) return;
        brls::sync([image, path, alive, pixels, width, height] {
            if (!*alive) {
                stbi_image_free(pixels);
                return;
            }
            int texture = brls::TextureCache::instance().getCache(path);
            if (texture <= 0) {
                texture = nvgCreateImageRGBA(brls::Application::getNVGContext(),
                                             width, height, 0, pixels);
                if (texture > 0) {
                    brls::TextureCache::instance().addCache(path, texture);
                    // Count the image we are about to attach so the LRU cannot
                    // evict a texture that is still on screen.
                    brls::TextureCache::instance().getCache(path);
                }
            }
            stbi_image_free(pixels);
            if (texture > 0) {
                image->setFreeTexture(false);
                image->innerSetImage(texture);
            }
        });
    });
}

/// One cover in the grid: picture, title, author / progress and a thin bar.
class BookCell : public ShelfTile {
public:
    BookCell(const BookEntry& entry, std::function<void()> onOpen,
             std::function<void()> onMenu)
        : onOpen(std::move(onOpen)), onMenu(std::move(onMenu)) {
        this->path = entry.path;

        brls::Theme theme = brls::Application::getTheme();
        this->setAxis(brls::Axis::COLUMN);
        this->setWidthPercentage(25);
        this->setPadding(10, 14, 14, 14);
        this->setCornerRadius(18);
        this->setHighlightCornerRadius(18);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setFocusable(true);

        brls::Box* cover = new brls::Box();
        cover->setWidth(148);
        cover->setHeight(198);
        cover->setCornerRadius(10);
        cover->setClipsToBounds(true);
        this->addView(cover);

        if (!entry.coverPath.empty()) {
            brls::Image* image = new brls::Image();
            image->setWidth(148);
            image->setHeight(198);
            image->setScalingType(brls::ImageScalingType::FILL);
            loadCoverAsync(image, entry.coverPath, this->alive);
            cover->addView(image);
        } else {
            CoverArtView* art = new CoverArtView(entry.title, formatLabel(entry));
            art->setWidth(148);
            art->setHeight(198);
            cover->addView(art);
        }

        std::string badge;
        if (entry.progress >= 0.995)
            badge = "cloud/book/finished"_i18n;
        else if (entry.progress <= 0.001 && isRecent(entry.addedAt))
            badge = "cloud/book/new"_i18n;
        if (!badge.empty()) {
            brls::Box* pill = new brls::Box(brls::Axis::ROW);
            pill->setAlignItems(brls::AlignItems::CENTER);
            pill->setPadding(2, 8, 2, 8);
            pill->setCornerRadius(9);
            pill->setBackgroundColor(nvgRGBA(0, 0, 0, 150));
            pill->setPositionType(brls::PositionType::ABSOLUTE);
            pill->setPositionTop(8);
            pill->setPositionRight(8);
            brls::Label* pillLabel = new brls::Label();
            pillLabel->setText(badge);
            pillLabel->setFontSize(11);
            pillLabel->setTextColor(nvgRGBA(255, 255, 255, 235));
            pill->addView(pillLabel);
            cover->addView(pill);
        }

        this->titleLabel = new brls::Label();
        this->titleLabel->setText(entry.title);
        this->titleLabel->setFontSize(15);
        this->titleLabel->setTextColor(theme["cloud/text"]);
        this->titleLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        this->titleLabel->setSingleLine(true);
        this->titleLabel->setHeight(22);
        this->titleLabel->setMarginTop(10);
        this->addView(this->titleLabel);

        std::string meta = entry.author.empty() ? formatLabel(entry)
                                                : entry.author;
        meta += "  ·  " + readingState(entry);
        this->metaLabel = new brls::Label();
        this->metaLabel->setText(meta);
        this->metaLabel->setFontSize(11);
        this->metaLabel->setTextColor(theme["cloud/text_secondary"]);
        this->metaLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
        this->metaLabel->setSingleLine(true);
        this->metaLabel->setHeight(16);
        this->metaLabel->setMarginTop(2);
        this->addView(this->metaLabel);

        this->bar = new ProgressLine();
        this->bar->setHeight(3);
        this->bar->setMarginTop(8);
        this->bar->setProgress((float)entry.progress);
        this->addView(this->bar);

        this->registerAction(
            "cloud/book/open"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onOpen) this->onOpen();
                return true;
            });
        this->registerAction(
            "cloud/book/menu"_i18n, brls::BUTTON_X,
            [this](brls::View*) {
                if (this->onMenu) this->onMenu();
                return true;
            });
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        applyTileStyle(this);
    }

    ~BookCell() override { *this->alive = false; }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        applyTileStyle(this);
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        applyTileStyle(this);
    }

private:
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    brls::Label* titleLabel = nullptr;
    brls::Label* metaLabel = nullptr;
    ProgressLine* bar = nullptr;
    std::function<void()> onOpen;
    std::function<void()> onMenu;
};

/// Filter chip (全部 / 在读 / 未读 / 漫画) and button-style chips.
class FilterChip : public brls::Box {
public:
    FilterChip(std::string text, std::function<void()> onPress,
               bool filled = false)
        : filled(filled), onPress(std::move(onPress)) {
        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(34);
        this->setPadding(0, 16, 0, 16);
        this->setCornerRadius(17);
        this->setHighlightCornerRadius(17);
        this->setMarginRight(10);
        this->setFocusable(true);
        this->setHideHighlight(true);

        this->label = new brls::Label();
        this->label->setText(text);
        this->label->setFontSize(13);
        this->addView(this->label);

        this->registerAction(
            "cloud/book/open"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onPress) this->onPress();
                return true;
            });
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        this->refreshStyle();
    }

    void setText(const std::string& text) {
        if (this->label) this->label->setText(text);
    }

    void setActive(bool value) {
        this->active = value;
        this->refreshStyle();
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
        if (this->onFocus) this->onFocus();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

    /// Lets the shelf remember which chip to return to on UP.
    std::function<void()> onFocus;

private:
    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        if (this->active) {
            this->setBackgroundColor(theme["brls/accent"]);
            this->label->setTextColor(nvgRGBA(0, 0, 0, 230));
            this->setBorderThickness(0);
            return;
        }
        const bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : (this->filled
                                                ? theme["cloud/surface_alt"]
                                                : theme["cloud/surface"]));
        this->label->setTextColor(focused ? theme["cloud/text"]
                                          : theme["cloud/text_secondary"]);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    brls::Label* label = nullptr;
    std::function<void()> onPress;
    bool active = false;
    bool filled = false;
};

/// Flat pill used by the empty state.
class ActionPill : public brls::Box {
public:
    ActionPill(std::string text, std::function<void()> onPress)
        : onPress(std::move(onPress)) {
        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(44);
        this->setPadding(0, 26, 0, 26);
        this->setCornerRadius(22);
        this->setHighlightCornerRadius(22);
        this->setFocusable(true);
        this->setHideHighlight(true);

        brls::Label* label = new brls::Label();
        label->setText(text);
        label->setFontSize(15);
        label->setTextColor(nvgRGBA(0, 0, 0, 235));
        this->addView(label);

        this->registerAction(
            "cloud/book/open"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onPress) this->onPress();
                return true;
            });
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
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
        this->setBackgroundColor(theme["brls/accent"]);
        this->setBorderColor(nvgRGBA(255, 255, 255, 220));
        this->setBorderThickness(this->isFocused() ? 2.0f : 0.0f);
    }

    std::function<void()> onPress;
};

/// ScrollingFrame that lets UP leave the shelf from its top row instead of
/// being consumed by natural scrolling. The stock implementation returns the
/// frame itself while the content is scrolled, which made the filter chips
/// above the list unreachable from the grid.
class ShelfScroll : public brls::ScrollingFrame {
public:
    brls::View* getNextFocus(brls::FocusDirection direction,
                             brls::View* currentView) override {
        if (direction == brls::FocusDirection::UP && this->onLeaveUp) {
            if (brls::View* target = this->onLeaveUp()) return target;
        }
        return brls::ScrollingFrame::getNextFocus(direction, currentView);
    }

    std::function<brls::View*()> onLeaveUp;
};

}  // namespace

BookshelfPage::BookshelfPage() {
    brls::Theme theme = brls::Application::getTheme();
    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    this->setPadding(8, 48, 4, 48);
    this->setBackgroundColor(theme["cloud/bg"]);

    // The shelf no longer has filter chips or a sort menu; ignore values left
    // in the config by older builds so a stale filter cannot hide books.
    this->filter = Filter::All;
    this->sort = Sort::Recent;

    this->buildUi();
    this->startScan();
}

BookshelfPage::~BookshelfPage() {
    *this->alive = false;
}

void BookshelfPage::buildUi() {
    auto* shelfScroll = new ShelfScroll();
    shelfScroll->onLeaveUp = [this]() -> brls::View* {
        return this->upTarget;
    };
    this->scroll = shelfScroll;
    this->scroll->setGrow(1);
    // Match the video grid: the scrolling frame itself is not focusable, and
    // focus always moves to the next cell while the frame scrolls to follow
    // it. Leaving the frame focusable let the stick land on the container,
    // where up/down only nudged the scroll instead of selecting a row.
    this->scroll->setFocusable(false);
    this->scroll->setScrollingBehavior(brls::ScrollingBehavior::CENTERED);
    this->addView(this->scroll);

    this->listBox = new brls::Box(brls::Axis::COLUMN);
    this->listBox->setWidthPercentage(100);
    this->listBox->setPaddingTop(4);
    this->listBox->setPaddingBottom(40);
    this->scroll->setContentView(this->listBox);

    this->spinner = new LoadingSpinner();
    this->spinner->setCaption("cloud/book/scanning"_i18n);
    this->spinner->setPositionType(brls::PositionType::ABSOLUTE);
    this->spinner->setPositionLeftPercentage(50);
    this->spinner->setPositionTopPercentage(50);
    this->spinner->setTranslationX(-42);
    this->spinner->setTranslationY(-42);
    this->addView(this->spinner);

    this->registerAction(
        "cloud/book/refresh"_i18n, brls::BUTTON_START,
        [this](brls::View*) {
            this->startScan();
            return true;
        });

    // Progress changes made by the readers are picked up while the shelf is
    // visible: cheap revision polling avoids rebuilding on every page turn.
    this->tick();
}

void BookshelfPage::tick() {
    brls::delay(1200, [this, alive = this->alive] {
        if (!*alive) return;
        const uint64_t revision = BookLibrary::instance().revision();
        if (revision != this->seenRevision) {
            auto stack = brls::Application::getActivitiesStack();
            // Only consume the revision when the shelf actually rebuilds. The
            // readers write progress / lastReadAt while their activity is on
            // top; marking it seen then made the shelf ignore the change until
            // the next restart, so a freshly finished book never appeared.
            if (this->getParent() != nullptr && stack.size() <= 1) {
                this->seenRevision = revision;
                this->applyItems(BookLibrary::instance().snapshot());
            }
        }
        this->tick();
    });
}

void BookshelfPage::buildHeader() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* titleRow = new brls::Box(brls::Axis::ROW);
    titleRow->setAlignItems(brls::AlignItems::CENTER);
    titleRow->setMarginBottom(10);
    this->addView(titleRow);

    brls::Label* title = new brls::Label();
    title->setText("cloud/book/title"_i18n);
    title->setFontSize(26);
    title->setTextColor(theme["cloud/text"]);
    title->setGrow(1);
    titleRow->addView(title);

    this->summaryLabel = new brls::Label();
    this->summaryLabel->setFontSize(13);
    this->summaryLabel->setTextColor(theme["cloud/text_secondary"]);
    titleRow->addView(this->summaryLabel);

    this->chipRow = new brls::Box(brls::Axis::ROW);
    this->chipRow->setAlignItems(brls::AlignItems::CENTER);
    this->chipRow->setMarginBottom(8);
    this->addView(this->chipRow);

    struct ChipDef {
        std::string key;
        Filter filter;
    };
    const ChipDef definitions[] = {
        {"cloud/book/filter_all"_i18n, Filter::All},
        {"cloud/book/filter_reading"_i18n, Filter::Reading},
        {"cloud/book/filter_unread"_i18n, Filter::Unread},
        {"cloud/book/filter_comic"_i18n, Filter::Comic},
    };
    for (const ChipDef& definition : definitions) {
        FilterChip* chip = new FilterChip(
            definition.key, [this, value = definition.filter] {
                this->setFilter(value);
            });
        chip->setActive(this->filter == definition.filter);
        chip->onFocus = [this, chip] { this->lastChip = chip; };
        this->chipRow->addView(chip);
        this->chips.push_back(chip);
    }

    brls::Box* spacer = new brls::Box();
    spacer->setGrow(1);
    this->chipRow->addView(spacer);

    FilterChip* search =
        new FilterChip("cloud/book/search"_i18n, [this] { this->promptSearch(); },
                       true);
    search->onFocus = [this, search] { this->lastChip = search; };
    this->chipRow->addView(search);

    FilterChip* sortChip = new FilterChip(std::string(), [this] {
        this->showSortMenu();
    }, true);
    sortChip->onFocus = [this, sortChip] { this->lastChip = sortChip; };
    this->chipRow->addView(sortChip);
    this->sortChip = sortChip;
    this->updateSortChip();

    this->chipRow->registerAction("", brls::BUTTON_X, [this](brls::View*) {
        this->promptSearch();
        return true;
    }, true);
}

void BookshelfPage::updateSortChip() {
    FilterChip* chip = dynamic_cast<FilterChip*>(this->sortChip);
    if (!chip) return;
    static const std::string keys[] = {"cloud/book/sort_recent"_i18n,
                                       "cloud/book/sort_added"_i18n,
                                       "cloud/book/sort_title"_i18n,
                                       "cloud/book/sort_progress"_i18n};
    const int index = std::min(3, std::max(0, (int)this->sort));
    chip->setText(brls::getStr("cloud/book/sort", keys[index]));
}

void BookshelfPage::startScan() {
    if (this->scanning) return;
    this->scanning = true;
    if (this->spinner) this->spinner->setVisibility(brls::Visibility::VISIBLE);
    if (this->summaryLabel)
        this->summaryLabel->setText("cloud/book/scanning"_i18n);

    cpr::async([this, alive = this->alive] {
        BookLibrary::instance().rescan();
        std::vector<BookEntry> books = BookLibrary::instance().snapshot();
        brls::sync([this, alive, books = std::move(books)]() mutable {
            if (!*alive) return;
            this->scanning = false;
            this->scanned = true;
            this->seenRevision = BookLibrary::instance().revision();
            if (this->spinner)
                this->spinner->setVisibility(brls::Visibility::GONE);
            this->applyItems(std::move(books));
        });
    });
}

void BookshelfPage::applyItems(std::vector<BookEntry> items) {
    this->all = std::move(items);
    this->rebuild();
}

void BookshelfPage::setFilter(Filter filter) {
    if (this->filter == filter) return;
    this->filter = filter;
    nxkit::Config::instance().setInt("books.filter", (int)filter);
    nxkit::Config::instance().save();
    for (size_t i = 0; i < this->chips.size(); i++)
        if (FilterChip* chip = dynamic_cast<FilterChip*>(this->chips[i]))
            chip->setActive((int)filter == (int)i);
    this->rebuild();
}

void BookshelfPage::showSortMenu() {
    std::vector<std::string> options = {
        "cloud/book/sort_recent"_i18n, "cloud/book/sort_added"_i18n,
        "cloud/book/sort_title"_i18n, "cloud/book/sort_progress"_i18n};
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/book/sort"_i18n, options,
        [this](int selected) {
            if (selected < 0 || selected == (int)this->sort) return;
            this->sort = (Sort)selected;
            nxkit::Config::instance().setInt("books.sort", selected);
            nxkit::Config::instance().save();
            this->updateSortChip();
            this->rebuild();
        },
        (int)this->sort);
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void BookshelfPage::updateSummary(size_t visibleCount) {
    if (!this->summaryLabel) return;
    if (this->processingQuery) {
        this->summaryLabel->setText(brls::getStr(
            "cloud/book/search_result", this->query, (int)visibleCount));
        return;
    }
    this->summaryLabel->setText(
        brls::getStr("cloud/book/count", (int)this->all.size()));
}

void BookshelfPage::promptSearch() {
    brls::Application::getImeManager()->openForText(
        [this, alive = this->alive](std::string text) {
            if (!*alive) return;
            this->query = text;
            this->processingQuery = !text.empty();
            this->rebuild();
        },
        "cloud/book/search"_i18n, "", 40, this->query);
}

std::vector<BookEntry> BookshelfPage::visibleItems() const {
    std::vector<BookEntry> items;
    const std::string needle = lowerCopy(this->query);
    for (const BookEntry& entry : this->all) {
        if (entry.hidden) continue;
        if (this->filter == Filter::Reading &&
            !(entry.progress > 0.001 && entry.progress < 0.995))
            continue;
        if (this->filter == Filter::Unread && entry.progress > 0.001) continue;
        if (this->filter == Filter::Comic && !entry.comic) continue;
        if (!needle.empty()) {
            const std::string haystack =
                lowerCopy(entry.title + " " + entry.author);
            if (haystack.find(needle) == std::string::npos) continue;
        }
        items.push_back(entry);
    }
    this->sortItems(&items);
    return items;
}

void BookshelfPage::sortItems(std::vector<BookEntry>* items) const {
    switch (this->sort) {
        case Sort::Recent:
            std::sort(items->begin(), items->end(),
                      [](const BookEntry& a, const BookEntry& b) {
                          if (a.lastReadAt != b.lastReadAt)
                              return a.lastReadAt > b.lastReadAt;
                          return a.addedAt > b.addedAt;
                      });
            break;
        case Sort::Added:
            std::sort(items->begin(), items->end(),
                      [](const BookEntry& a, const BookEntry& b) {
                          return a.addedAt > b.addedAt;
                      });
            break;
        case Sort::Title:
            std::sort(items->begin(), items->end(),
                      [](const BookEntry& a, const BookEntry& b) {
                          return a.title < b.title;
                      });
            break;
        case Sort::Progress:
            std::sort(items->begin(), items->end(),
                      [](const BookEntry& a, const BookEntry& b) {
                          return a.progress > b.progress;
                      });
            break;
    }
}

brls::View* BookshelfPage::makeSectionTitle(const std::string& title) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Label* label = new brls::Label();
    label->setText(title);
    label->setFontSize(17);
    label->setTextColor(theme["cloud/text"]);
    label->setMarginTop(14);
    label->setMarginBottom(10);
    return label;
}

brls::View* BookshelfPage::makeBookCell(const BookEntry& entry) {
    return new BookCell(
        entry, [this, entry] { this->openBook(entry); },
        [this, entry] { this->showBookMenu(entry); });
}

brls::View* BookshelfPage::makeEmptyState() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* box = new brls::Box(brls::Axis::COLUMN);
    box->setGrow(1);
    box->setAlignItems(brls::AlignItems::CENTER);
    box->setJustifyContent(brls::JustifyContent::CENTER);
    box->setPadding(40, 60, 60, 60);

    bool searching = !this->query.empty();
    brls::Label* title = new brls::Label();
    title->setText(searching ? "cloud/book/search_empty"_i18n
                             : "cloud/book/empty_title"_i18n);
    title->setFontSize(21);
    title->setTextColor(theme["cloud/text"]);
    box->addView(title);

    brls::Label* hint = new brls::Label();
    hint->setText(searching ? brls::getStr("cloud/book/search_empty_hint",
                                           this->query)
                            : "cloud/book/empty_hint"_i18n);
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    hint->setWidth(640);
    hint->setMarginTop(14);
    box->addView(hint);

    if (!searching) {
        brls::Label* folder = new brls::Label();
        folder->setText(BookLibrary::booksDirectory());
        folder->setFontSize(13);
        folder->setTextColor(theme["cloud/text_secondary"]);
        folder->setMarginTop(12);
        box->addView(folder);

        ActionPill* open = new ActionPill("cloud/book/empty_open_sd"_i18n,
                                         [] { brls::Application::pushActivity(
                                                  new SdFilePage()); });
        if (this->upTarget)
            open->setCustomNavigationRoute(brls::FocusDirection::UP,
                                           this->upTarget);
        open->setMarginTop(22);
        box->addView(open);
    }
    return box;
}

void BookshelfPage::routeTopRowUp(const std::vector<brls::View*>& tiles) {
    if (!this->upTarget) return;
    for (brls::View* tile : tiles) {
        if (tile)
            tile->setCustomNavigationRoute(brls::FocusDirection::UP,
                                           this->upTarget);
    }
}

brls::View* BookshelfPage::getDefaultFocus() {
    // A stale scroll offset (left over from the last visit or from a rebuild
    // with more rows) put the first row above the viewport, and the stock
    // scrolling frame then handed focus to the second row. Scroll back to the
    // top so the first row is fully visible and always the entry point.
    if (this->scroll) this->scroll->setContentOffsetY(0, false);
    if (this->firstTile && this->firstTile->getParent())
        return this->firstTile;
    return brls::Box::getDefaultFocus();
}

void BookshelfPage::rebuild() {
    if (!this->listBox) return;

    std::string focusPath;
    bool focusInList = false;
    bool focusInChips = false;
    brls::View* focused = brls::Application::getCurrentFocus();
    for (brls::View* view = focused; view; view = view->getParent()) {
        if (view == this->listBox) {
            focusInList = true;
            break;
        }
        if (view == this->chipRow) {
            focusInChips = true;
            break;
        }
    }
    if (ShelfTile* tile = dynamic_cast<ShelfTile*>(focused))
        focusPath = tile->bookPath();

    this->listBox->setLastFocusedView(nullptr);
    this->listBox->clearViews();
    this->firstTile = nullptr;

    std::vector<BookEntry> items = this->visibleItems();
    this->updateSummary(items.size());

    std::vector<ShelfTile*> tiles;
    bool topRowAssigned = false;
    auto markTopRow = [this, &topRowAssigned](
                          const std::vector<brls::View*>& rowTiles) {
        if (topRowAssigned || rowTiles.empty()) return;
        this->routeTopRowUp(rowTiles);
        topRowAssigned = true;
    };

    brls::View* emptyState = nullptr;
    if (items.empty()) {
        emptyState = this->makeEmptyState();
        this->listBox->addView(emptyState);
    } else {
        const size_t columns = 4;
        for (size_t start = 0; start < items.size(); start += columns) {
            brls::Box* row = new brls::Box(brls::Axis::ROW);
            row->setWidthPercentage(100);
            const size_t end = std::min(items.size(), start + columns);
            std::vector<brls::View*> rowTiles;
            for (size_t i = start; i < end; i++) {
                brls::View* cell = this->makeBookCell(items[i]);
                if (ShelfTile* tile = dynamic_cast<ShelfTile*>(cell))
                    tiles.push_back(tile);
                rowTiles.push_back(cell);
                row->addView(cell);
            }
            // Invisible spacers keep the last row's cells the same width.
            for (size_t i = end - start; i < columns; i++) {
                brls::Box* filler = new brls::Box();
                filler->setWidthPercentage(25);
                filler->setFocusable(false);
                row->addView(filler);
            }
            this->listBox->addView(row);
            markTopRow(rowTiles);
        }
        if (!tiles.empty()) this->firstTile = tiles.front();
    }

    // Restore focus only when the list owned it. The scan finishes
    // asynchronously, and rebuilding used to steal focus from the tab bar or the
    // chips straight into the first book, which made the chips feel
    // unreachable. A chip that was just activated also keeps focus, so picking
    // a filter does not bounce the cursor back into the list.
    if (focusInChips) return;
    if (!focusInList) return;
    ShelfTile* target = nullptr;
    if (!focusPath.empty()) {
        for (ShelfTile* tile : tiles)
            if (tile->bookPath() == focusPath) {
                target = tile;
                break;
            }
    }
    if (!target && !tiles.empty()) target = tiles.front();
    if (target) {
        brls::Application::giveFocus(target);
    } else if (!this->chips.empty()) {
        brls::Application::giveFocus(this->chips.front());
    }
}

void BookshelfPage::openBook(const BookEntry& entry) {
    if (entry.comic) {
        brls::Application::pushActivity(
            new brls::Activity(new ComicReaderPage(entry.path)));
        return;
    }
    if (entry.format == "pdf") {
        brls::Application::pushActivity(
            new brls::Activity(new PdfViewerPage(entry.path)));
        return;
    }
    if (entry.format == "epub" || entry.format == "txt" ||
        entry.format == "md" || entry.format == "markdown") {
        brls::Application::pushActivity(
            new brls::Activity(new TextReaderPage(entry.path)));
        return;
    }
    showAppToast("cloud/book/unsupported"_i18n);
}

void BookshelfPage::showBookMenu(const BookEntry& entry) {
    std::vector<std::string> options;
    enum class Action { Open, Details, Restart, Finish, Remove };
    std::vector<Action> actions;

    actions.push_back(Action::Open);
    options.push_back(entry.progress > 0.001
                          ? "cloud/book/resume"_i18n
                          : "cloud/book/open"_i18n);
    actions.push_back(Action::Details);
    options.push_back("cloud/book/details"_i18n);
    if (entry.progress > 0.001 && entry.progress < 0.995) {
        actions.push_back(Action::Restart);
        options.push_back("cloud/book/restart"_i18n);
    }
    if (entry.progress < 0.995) {
        actions.push_back(Action::Finish);
        options.push_back("cloud/book/mark_finished"_i18n);
    }
    actions.push_back(Action::Remove);
    options.push_back("cloud/book/remove"_i18n);

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/book/menu"_i18n, options, [this, entry, actions](int selected) {
            if (selected < 0 || selected >= (int)actions.size()) return;
            switch (actions[selected]) {
                case Action::Open:
                    this->openBook(entry);
                    break;
                case Action::Details:
                    this->showDetails(entry);
                    break;
                case Action::Restart:
                    BookLibrary::instance().resetProgress(entry.path);
                    this->openBook(entry);
                    break;
                case Action::Finish:
                    BookLibrary::instance().markFinished(entry.path);
                    this->applyItems(BookLibrary::instance().snapshot());
                    break;
                case Action::Remove:
                    BookLibrary::instance().hide(entry.path);
                    this->applyItems(BookLibrary::instance().snapshot());
                    showAppToast("cloud/book/removed"_i18n);
                    break;
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void BookshelfPage::showDetails(const BookEntry& entry) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* content = new brls::Box(brls::Axis::COLUMN);
    content->setWidth(560);

    brls::Label* title = new brls::Label();
    title->setText(entry.title);
    title->setFontSize(19);
    title->setTextColor(theme["cloud/text"]);
    title->setMarginBottom(10);
    content->addView(title);

    auto addRow = [&content, &theme](const std::string& name,
                                     const std::string& value) {
        brls::Box* row = new brls::Box(brls::Axis::ROW);
        row->setMarginTop(6);
        brls::Label* key = new brls::Label();
        key->setText(name);
        key->setFontSize(13);
        key->setTextColor(theme["cloud/text_secondary"]);
        key->setWidth(90);
        row->addView(key);
        brls::Label* text = new brls::Label();
        text->setText(value);
        text->setFontSize(13);
        text->setTextColor(theme["cloud/text"]);
        text->setGrow(1);
        row->addView(text);
        content->addView(row);
    };

    addRow("cloud/book/detail_author"_i18n,
           entry.author.empty() ? "cloud/book/unknown_author"_i18n
                                : entry.author);
    addRow("cloud/book/detail_format"_i18n, formatLabel(entry));
    addRow("cloud/book/detail_size"_i18n, formatBytes(entry.size));
    addRow("cloud/book/detail_progress"_i18n, readingState(entry));
    if (entry.addedAt > 0)
        addRow("cloud/book/detail_added"_i18n, formatDate(entry.addedAt));
    if (entry.lastReadAt > 0)
        addRow("cloud/book/detail_last_read"_i18n,
               formatDate(entry.lastReadAt));
    addRow("cloud/book/detail_path"_i18n, entry.path);

    brls::Dialog* dialog = new brls::Dialog(content);
    dialog->addButton("cloud/book/resume"_i18n, [this, entry, dialog] {
        dialog->close();
        this->openBook(entry);
    });
    dialog->addButton("cloud/book/close"_i18n, [dialog] { dialog->close(); });
    dialog->open();
}

}  // namespace cloud
