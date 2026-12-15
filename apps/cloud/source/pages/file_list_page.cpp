//
// cloud: file browser page (list, navigate, file operations).
//

#include "cloud/pages/file_list_page.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <unistd.h>
#include <unordered_map>

#ifdef CLOUD_HAS_WEBP
#include <webp/decode.h>
#endif

#include "cpr/async.h"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/local_provider.hpp"
#include "cloud/drive/playback_store.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/drive/download_manager.hpp"
#include "cloud/drive/favorites_store.hpp"
#include "cloud/main_activity.hpp"
#include "cloud/pages/image_viewer.hpp"
#include "cloud/pages/comic_reader.hpp"
#include "cloud/pages/pdf_viewer.hpp"
#include "cloud/pages/text_reader.hpp"
#include "cloud/pages/local_dir_page.hpp"
#include "cloud/pages/local_file_picker.hpp"
#include "cloud/pages/login_page.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/ui/cloud_empty_view.hpp"
#include "cloud/ui/popup.hpp"
#include "cloud/util/book_library.hpp"
#include "cloud/util/media_order.hpp"
#include "cloud/util/video_meta.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/http_log.hpp"
#include "nxkit/paths.hpp"
#include "nxkit/ui/recycling_grid.hpp"

using namespace brls::literals;

namespace cloud {

// Material Icons codepoints, rendered by borealis' icon fallback font.
static const char* kIconViewList  = "\uE8EF";  // view_list
static const char* kIconViewGrid  = "\uE8F0";  // view_module
static const char* kIconNewFolder = "\uE2C7";  // create_new_folder
static const char* kIconUpload    = "\uE2C6";  // file_upload
static const char* kIconRefresh   = "\uE5D5";  // refresh
static const char* kIconSearch    = "\uE8B6";  // search

static void listLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fclose(file);
}

static const int kPageSize = 50;

namespace {

/// Relative label used by the recent timeline.
std::string listeningWhen(int64_t seconds) {
    if (seconds <= 0) return std::string();
    const int64_t now = (int64_t)time(nullptr);
    if (now < seconds) return std::string();
    struct tm todayInfo;
    struct tm thenInfo;
    time_t nowTime = (time_t)now;
    time_t thenTime = (time_t)seconds;
    localtime_r(&nowTime, &todayInfo);
    localtime_r(&thenTime, &thenInfo);
    if (todayInfo.tm_year == thenInfo.tm_year &&
        todayInfo.tm_yday == thenInfo.tm_yday)
        return "cloud/book/listen_today"_i18n;
    const int64_t days = (now - seconds) / 86400;
    if (todayInfo.tm_year == thenInfo.tm_year &&
        todayInfo.tm_yday - thenInfo.tm_yday == 1)
        return "cloud/book/listen_yesterday"_i18n;
    if (days < 7 && days > 0)
        return brls::getStr("cloud/book/listen_days_ago", (int)days);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d", &thenInfo);
    return buffer;
}

NVGcolor albumCoverColor(const std::string& name) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : name) {
        hash ^= c;
        hash *= 16777619u;
    }
    static const NVGcolor colors[] = {
        nvgRGB(64, 92, 138),  nvgRGB(130, 92, 58), nvgRGB(62, 118, 96),
        nvgRGB(116, 66, 108), nvgRGB(132, 76, 62), nvgRGB(76, 86, 118),
    };
    return colors[hash % 6];
}

/// First few UTF-8 characters of an album name, used as cover glyphs.
std::string coverGlyphs(const std::string& text) {
    std::string glyphs;
    for (size_t i = 0; i < text.size() && glyphs.size() < 9;) {
        size_t length = 1;
        const unsigned char lead = (unsigned char)text[i];
        if (lead >= 0xF0)
            length = 4;
        else if (lead >= 0xE0)
            length = 3;
        else if (lead >= 0xC0)
            length = 2;
        glyphs += text.substr(i, length);
        i += length;
        if (glyphs.size() >= 6) break;
    }
    return glyphs.empty() ? "♪" : glyphs;
}

}  // namespace

// Tile height: 124px poster cover plus two lines of text.
static const float kGridRowHeight = 196;
// Single column row height.
static const float kListRowHeight  = 96;
// The home timeline interleaves videos and albums, so it holds more entries
// than the old video-only wall.
static const size_t kHomeMaxItems = 30;

/// Cover image drawn with rounded corners. brls::Image cannot follow the
/// card's radii, which would let the cover bleed over the tile corners.
class CoverImageView : public brls::View {
public:
    ~CoverImageView() override {
        // Do not invalidate here: the parent may already be gone.
        if (this->texture > 0) {
            if (NVGcontext* vg = brls::Application::getNVGContext())
                nvgDeleteImage(vg, this->texture);
        }
    }

    void setCornerRadii(float top, float bottom) {
        this->setCornerRadii(top, top, bottom, bottom);
    }

    void setCornerRadii(float topLeft, float topRight, float bottomRight,
                        float bottomLeft) {
        if (this->radiusTL == topLeft && this->radiusTR == topRight &&
            this->radiusBR == bottomRight && this->radiusBL == bottomLeft)
            return;
        this->radiusTL = topLeft;
        this->radiusTR = topRight;
        this->radiusBR = bottomRight;
        this->radiusBL = bottomLeft;
        this->invalidate();
    }

    void clearImage() {
        if (this->texture <= 0) return;
        if (NVGcontext* vg = brls::Application::getNVGContext())
            nvgDeleteImage(vg, this->texture);
        this->texture = 0;
        this->invalidate();
    }

    bool setImageData(const std::string& bytes) {
        if (bytes.empty()) return false;
        NVGcontext* vg = brls::Application::getNVGContext();
        if (!vg) return false;
        this->clearImage();
        int texture = 0;
#ifdef CLOUD_HAS_WEBP
        // Quark hands out WebP covers, which the bundled stb_image rejects.
        if (bytes.size() > 12 && bytes.compare(0, 4, "RIFF") == 0 &&
            bytes.compare(8, 4, "WEBP") == 0) {
            int width = 0;
            int height = 0;
            uint8_t* pixels = WebPDecodeRGBA(
                reinterpret_cast<const uint8_t*>(bytes.data()),
                bytes.size(), &width, &height);
            if (pixels) {
                texture = nvgCreateImageRGBA(vg, width, height, 0, pixels);
                WebPFree(pixels);
            }
        }
#endif
        if (texture <= 0)
            texture = nvgCreateImageMem(vg, 0, (unsigned char*)bytes.data(),
                                        (int)bytes.size());
        if (texture <= 0) return false;
        this->texture = texture;
        this->invalidate();
        return true;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (this->texture <= 0 || width <= 0 || height <= 0) return;
        int imageWidth = 0;
        int imageHeight = 0;
        nvgImageSize(vg, this->texture, &imageWidth, &imageHeight);
        if (imageWidth <= 0 || imageHeight <= 0) return;
        // Cover fit: scale up and crop the overflow around the center.
        float scale = std::max(width / (float)imageWidth,
                               height / (float)imageHeight);
        float drawWidth = imageWidth * scale;
        float drawHeight = imageHeight * scale;
        float ox = x + (width - drawWidth) * 0.5f;
        float oy = y + (height - drawHeight) * 0.5f;

        nvgBeginPath(vg);
        nvgRoundedRectVarying(vg, x, y, width, height, this->radiusTL,
                              this->radiusTR, this->radiusBR, this->radiusBL);
        nvgFillPaint(vg, nvgImagePattern(vg, ox, oy, drawWidth, drawHeight, 0,
                                         this->texture, 1.0f));
        nvgFill(vg);
    }

private:
    int texture = 0;
    float radiusTL = 0;
    float radiusTR = 0;
    float radiusBR = 0;
    float radiusBL = 0;
};

/// Encoded bytes of a local cover file, kept in memory so scrolling the album
/// wall does not re-read the SD card on every cell rebind.
const std::string& localCoverBytes(const std::string& path) {
    static std::unordered_map<std::string, std::string> cache;
    auto it = cache.find(path);
    if (it != cache.end()) return it->second;
    std::string bytes;
    if (FILE* file = fopen(path.c_str(), "rb")) {
        char buffer[16384];
        size_t read = 0;
        while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0)
            bytes.append(buffer, read);
        fclose(file);
    }
    return cache.emplace(path, std::move(bytes)).first->second;
}

/// One entry of the unified Recent timeline: a video file, an album or a book.
struct RecentTimelineItem {
    bool album = false;
    bool book = false;
    DriveFile file;
    size_t albumIndex = 0;
    size_t bookIndex = 0;
    int64_t when = 0;
    std::string key;
};

/// Album tile of the recent wall. Uses the same poster proportions as the
/// video tiles so the two kinds sit side by side without looking bolted on.
class RecentAlbumCell : public RecyclingGridItem {
public:
    explicit RecentAlbumCell(FileListPage* page) : page(page) {
        brls::Theme theme = brls::Application::getTheme();
        this->setFocusable(true);
        this->setAxis(brls::Axis::COLUMN);
        this->setAlignItems(brls::AlignItems::FLEX_START);
        this->setPadding(0);
        this->setCornerRadius(18);
        this->setHighlightCornerRadius(18);
        this->setBackgroundColor(theme["cloud/surface"]);

        // Poster cover: flat colored sleeve with the album initials.
        this->cover = new brls::Box(brls::Axis::ROW);
        this->cover->setWidthPercentage(100);
        this->cover->setHeight(124);
        this->cover->setCornerRadius(18);
        this->cover->setClipsToBounds(true);
        this->cover->setJustifyContent(brls::JustifyContent::CENTER);
        this->cover->setAlignItems(brls::AlignItems::CENTER);
        this->addView(this->cover);

        // Scraped artwork fills the sleeve; without it the coloured glyph
        // below stays as the generated cover. Drawn with rounded top corners
        // so it follows the card instead of squaring it off.
        this->image = new CoverImageView();
        this->image->setWidthPercentage(100);
        this->image->setHeight(124);
        this->image->setCornerRadii(18, 0);
        this->image->setVisibility(brls::Visibility::GONE);
        this->cover->addView(this->image);

        this->glyph = new brls::Label();
        this->glyph->setFontSize(34);
        this->glyph->setTextColor(nvgRGBA(255, 255, 255, 236));
        this->cover->addView(this->glyph);

        // Small "album" chip so a colored sleeve never reads as a broken
        // video thumbnail.
        this->chip = new brls::Box(brls::Axis::ROW);
        this->chip->setPositionType(brls::PositionType::ABSOLUTE);
        this->chip->setPositionTop(8);
        this->chip->setPositionLeft(8);
        this->chip->setAlignItems(brls::AlignItems::CENTER);
        this->chip->setHeight(20);
        this->chip->setPadding(0, 8, 0, 8);
        this->chip->setCornerRadius(10);
        this->chip->setBackgroundColor(nvgRGBA(0, 0, 0, 140));
        this->cover->addView(this->chip);

        this->chipLabel = new brls::Label();
        this->chipLabel->setText("cloud/book/album"_i18n);
        this->chipLabel->setFontSize(11);
        this->chipLabel->setHeight(15);
        this->chipLabel->setTextColor(nvgRGB(255, 255, 255));
        this->chip->addView(this->chipLabel);

        // A quiet music note in the corner, like a sleeve imprint.
        brls::Label* note = new brls::Label();
        note->setPositionType(brls::PositionType::ABSOLUTE);
        note->setPositionBottom(10);
        note->setPositionRight(12);
        note->setText("♪");
        note->setFontSize(20);
        note->setTextColor(nvgRGBA(255, 255, 255, 130));
        this->cover->addView(note);

        this->textBox = new brls::Box(brls::Axis::COLUMN);
        this->textBox->setPadding(12, 16, 14, 16);
        this->addView(this->textBox);

        this->title = new brls::Label();
        this->title->setFontSize(18);
        this->title->setSingleLine(true);
        this->title->setAnimated(true);
        this->title->setTextColor(theme["cloud/text"]);
        this->textBox->addView(this->title);

        this->meta = new brls::Label();
        this->meta->setFontSize(12);
        this->meta->setMarginTop(3);
        this->meta->setSingleLine(true);
        this->meta->setTextColor(theme["cloud/text_secondary"]);
        this->textBox->addView(this->meta);

        this->registerAction(
            "cloud/files/more"_i18n, brls::BUTTON_X,
            [this](brls::View*) -> bool {
                this->page->showItemActions(this->getIndex());
                return true;
            },
            false);
    }

    void setAlbum(const ListeningAlbum& album) {
        this->title->setText(album.name);
        bool painted = false;
        if (!album.coverPath.empty() &&
            access(album.coverPath.c_str(), R_OK) == 0) {
            const std::string& bytes = localCoverBytes(album.coverPath);
            painted = !bytes.empty() && this->image->setImageData(bytes);
        }
        if (painted) {
            this->image->setVisibility(brls::Visibility::VISIBLE);
            this->glyph->setVisibility(brls::Visibility::GONE);
            this->cover->setBackgroundColor(nvgRGBA(0, 0, 0, 0));
        } else {
            this->image->clearImage();
            this->image->setVisibility(brls::Visibility::GONE);
            this->glyph->setVisibility(brls::Visibility::VISIBLE);
            this->cover->setBackgroundColor(albumCoverColor(album.name));
            this->glyph->setText(coverGlyphs(album.name));
        }

        std::string meta =
            brls::getStr("cloud/book/album_tracks", (int)album.tracks.size());
        const std::string when = listeningWhen(album.lastPlayedAt);
        if (!when.empty()) meta += "  ·  " + when;
        if (!album.provider.empty()) meta += "  ·  " + album.provider;
        this->meta->setText(meta);
        this->refreshFocusStyle();
    }

    void onFocusGained() override {
        RecyclingGridItem::onFocusGained();
        this->refreshFocusStyle();
        this->page->noteCellFocus(this->getIndex());
    }

    void onFocusLost() override {
        RecyclingGridItem::onFocusLost();
        this->refreshFocusStyle();
    }

    static RecyclingGridItem* create(FileListPage* page) {
        return new RecentAlbumCell(page);
    }

private:
    void refreshFocusStyle() {
        brls::Theme theme = brls::Application::getTheme();
        bool selected = this->isFocused();
        this->setBackgroundColor(selected ? theme["cloud/surface_alt"]
                                          : theme["cloud/surface"]);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(selected ? 2.0f : 0.0f);
    }

    FileListPage* page;
    brls::Box* cover = nullptr;
    CoverImageView* image = nullptr;
    brls::Label* glyph = nullptr;
    brls::Box* chip = nullptr;
    brls::Label* chipLabel = nullptr;
    brls::Box* textBox = nullptr;
    brls::Label* title = nullptr;
    brls::Label* meta = nullptr;
};

/// Recently read book tile. Shares the poster proportions of videos and albums
/// so the three kinds read as one wall instead of two stacked designs.
class RecentBookCell : public RecyclingGridItem {
public:
    explicit RecentBookCell(FileListPage* page) : page(page) {
        brls::Theme theme = brls::Application::getTheme();
        this->setFocusable(true);
        this->setAxis(brls::Axis::COLUMN);
        this->setAlignItems(brls::AlignItems::FLEX_START);
        this->setPadding(0);
        this->setCornerRadius(18);
        this->setHighlightCornerRadius(18);
        this->setBackgroundColor(theme["cloud/surface"]);

        this->cover = new brls::Box(brls::Axis::ROW);
        this->cover->setWidthPercentage(100);
        this->cover->setHeight(124);
        this->cover->setCornerRadius(18);
        this->cover->setClipsToBounds(true);
        this->cover->setJustifyContent(brls::JustifyContent::CENTER);
        this->cover->setAlignItems(brls::AlignItems::CENTER);
        this->addView(this->cover);

        this->image = new brls::Image();
        this->image->setWidthPercentage(100);
        this->image->setHeight(124);
        this->image->setScalingType(brls::ImageScalingType::FILL);
        this->image->setVisibility(brls::Visibility::GONE);
        this->cover->addView(this->image);

        this->glyph = new brls::Label();
        this->glyph->setFontSize(34);
        this->glyph->setTextColor(nvgRGBA(255, 255, 255, 236));
        this->cover->addView(this->glyph);

        this->chip = new brls::Box(brls::Axis::ROW);
        this->chip->setPositionType(brls::PositionType::ABSOLUTE);
        this->chip->setPositionTop(8);
        this->chip->setPositionLeft(8);
        this->chip->setAlignItems(brls::AlignItems::CENTER);
        this->chip->setHeight(20);
        this->chip->setPadding(0, 8, 0, 8);
        this->chip->setCornerRadius(10);
        this->chip->setBackgroundColor(nvgRGBA(0, 0, 0, 140));
        this->cover->addView(this->chip);

        this->chipLabel = new brls::Label();
        this->chipLabel->setText("cloud/recent/book_badge"_i18n);
        this->chipLabel->setFontSize(11);
        this->chipLabel->setHeight(15);
        this->chipLabel->setTextColor(nvgRGB(255, 255, 255));
        this->chip->addView(this->chipLabel);

        // Thin reading-progress bar pinned to the bottom of the cover.
        this->progress = new brls::Box(brls::Axis::ROW);
        this->progress->setPositionType(brls::PositionType::ABSOLUTE);
        this->progress->setPositionBottom(0);
        this->progress->setPositionLeft(0);
        this->progress->setWidthPercentage(100);
        this->progress->setHeight(4);
        this->progress->setBackgroundColor(nvgRGBA(255, 255, 255, 45));
        this->progress->setVisibility(brls::Visibility::GONE);
        this->cover->addView(this->progress);

        this->progressFill = new brls::Box();
        this->progressFill->setHeight(4);
        this->progressFill->setBackgroundColor(theme["brls/accent"]);
        this->progress->addView(this->progressFill);

        this->textBox = new brls::Box(brls::Axis::COLUMN);
        this->textBox->setPadding(12, 16, 14, 16);
        this->addView(this->textBox);

        this->title = new brls::Label();
        this->title->setFontSize(18);
        this->title->setSingleLine(true);
        this->title->setTextColor(theme["cloud/text"]);
        this->textBox->addView(this->title);

        this->meta = new brls::Label();
        this->meta->setFontSize(12);
        this->meta->setMarginTop(3);
        this->meta->setSingleLine(true);
        this->meta->setTextColor(theme["cloud/text_secondary"]);
        this->textBox->addView(this->meta);

        this->registerAction(
            "cloud/files/more"_i18n, brls::BUTTON_X,
            [this](brls::View*) -> bool {
                this->page->showItemActions(this->getIndex());
                return true;
            },
            false);
    }

    void setBook(const BookEntry& book) {
        this->title->setText(book.title);
        if (!book.coverPath.empty()) {
            this->image->setImageFromFile(book.coverPath);
            this->image->setVisibility(brls::Visibility::VISIBLE);
            this->glyph->setVisibility(brls::Visibility::GONE);
            this->cover->setBackgroundColor(nvgRGBA(0, 0, 0, 0));
        } else {
            this->image->setVisibility(brls::Visibility::GONE);
            this->glyph->setVisibility(brls::Visibility::VISIBLE);
            this->cover->setBackgroundColor(albumCoverColor(book.title));
            this->glyph->setText(coverGlyphs(book.title));
        }

        std::string state;
        if (book.progress >= 0.995)
            state = "cloud/book/finished"_i18n;
        else if (book.progress <= 0.001)
            state = "cloud/book/unread"_i18n;
        else
            state = brls::getStr("cloud/book/read_percent",
                                 (int)(book.progress * 100 + 0.5));
        const std::string when = listeningWhen(book.lastReadAt);
        if (!when.empty()) state += "  ·  " + when;
        this->meta->setText(state);

        const float ratio =
            (float)std::clamp(book.progress, 0.0, 1.0);
        this->progressFill->setWidthPercentage(ratio * 100);
        this->progress->setVisibility(ratio > 0.001
                                          ? brls::Visibility::VISIBLE
                                          : brls::Visibility::GONE);
        this->refreshFocusStyle();
    }

    void onFocusGained() override {
        RecyclingGridItem::onFocusGained();
        this->refreshFocusStyle();
        this->page->noteCellFocus(this->getIndex());
    }

    void onFocusLost() override {
        RecyclingGridItem::onFocusLost();
        this->refreshFocusStyle();
    }

    static RecyclingGridItem* create(FileListPage* page) {
        return new RecentBookCell(page);
    }

private:
    void refreshFocusStyle() {
        brls::Theme theme = brls::Application::getTheme();
        bool selected = this->isFocused();
        this->setBackgroundColor(selected ? theme["cloud/surface_alt"]
                                          : theme["cloud/surface"]);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(selected ? 2.0f : 0.0f);
    }

    FileListPage* page;
    brls::Box* cover = nullptr;
    brls::Image* image = nullptr;
    brls::Label* glyph = nullptr;
    brls::Box* chip = nullptr;
    brls::Label* chipLabel = nullptr;
    brls::Box* progress = nullptr;
    brls::Box* progressFill = nullptr;
    brls::Box* textBox = nullptr;
    brls::Label* title = nullptr;
    brls::Label* meta = nullptr;
};

static std::string lowerName(const std::string& name) {
    std::string value = name;
    std::transform(value.begin(), value.end(), value.begin(), ::tolower);
    return value;
}

/// Display name of the drive a recent entry came from. Resolving it against
/// the current connections keeps the label in sync with renames and reports
/// shares that were removed instead of showing a stale name.
static std::string providerDisplayName(const DriveFile& file) {
    if (file.providerId.empty()) return file.provider;
    if (auto provider = DriveManager::instance().find(file.providerId))
        return provider->name();
    // LAN push / local files are not registered drives.
    if (file.providerId.rfind("smb", 0) != 0) return file.provider;
    return "cloud/recent/connection_missing"_i18n;
}

/// macOS / Windows metadata files that every network share carries. They look
/// like media by extension but are resource forks: playing one fails with
/// "unrecognized file format", so they are kept out of the listing.
static bool isSystemJunk(const std::string& name) {
    if (name.size() >= 2 && name[0] == '.' && name[1] == '_') return true;
    const std::string lower = lowerName(name);
    return lower == ".ds_store" || lower == "desktop.ini" ||
           lower == "thumbs.db" || lower == "ehthumbs.db";
}

static std::string formatSize(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = (double)bytes;
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        unit++;
    }
    char buf[64];
    if (unit == 0)
        snprintf(buf, sizeof(buf), "%d B", (int)bytes);
    else
        snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]);
    return buf;
}

static std::string formatDate(int64_t ms) {
    if (ms <= 0) return "";
    time_t sec = (time_t)(ms / 1000);
    struct tm tmv {};
    localtime_r(&sec, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tmv);
    return buf;
}

static std::string typeTagOf(const DriveFile& file) {
    if (file.isDir) return "cloud/files/type/dir"_i18n;
    switch (file.mediaKind()) {
        case MediaKind::Video: return "cloud/files/type/video"_i18n;
        case MediaKind::Audio: return "cloud/files/type/audio"_i18n;
        case MediaKind::Image: return "cloud/files/type/image"_i18n;
        default: return "cloud/files/type/other"_i18n;
    }
}

// -----------------------------------------------------------------------------
// Row visuals
// -----------------------------------------------------------------------------

static NVGcolor typeColor(bool isDir, MediaKind kind) {
    if (isDir) return nvgRGB(0, 166, 118);
    switch (kind) {
        case MediaKind::Video: return nvgRGB(255, 132, 76);
        case MediaKind::Audio: return nvgRGB(150, 120, 255);
        case MediaKind::Image: return nvgRGB(64, 150, 255);
        default: return nvgRGB(140, 150, 162);
    }
}

/// Washed-out type colour used behind the badge in grid cards.
static NVGcolor typeTint(bool isDir, MediaKind kind) {
    NVGcolor color = typeColor(isDir, kind);
    return nvgRGBAf(color.r, color.g, color.b, 0.16f);
}

/// Solid rounded square with a white glyph for the file type.
class FileTypeBadge : public brls::View {
public:
    void setKind(bool dir, MediaKind value) {
        this->isDir = dir;
        this->kind = value;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 12);
        nvgFillColor(vg, this->a(typeColor(this->isDir, this->kind)));
        nvgFill(vg);

        NVGcolor glyph = this->RGBA(255, 255, 255, 235);
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;

        if (this->isDir) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - 9, cy - 4, 18, 12, 2.5f);
            nvgStrokeColor(vg, glyph);
            nvgStrokeWidth(vg, 1.8f);
            nvgStroke(vg);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - 9, cy - 9, 9, 6, 1.5f);
            nvgFillColor(vg, glyph);
            nvgFill(vg);
            return;
        }

        switch (this->kind) {
            case MediaKind::Video:
                nvgBeginPath(vg);
                nvgMoveTo(vg, cx - 5, cy - 8);
                nvgLineTo(vg, cx - 5, cy + 8);
                nvgLineTo(vg, cx + 8, cy);
                nvgClosePath(vg);
                nvgFillColor(vg, glyph);
                nvgFill(vg);
                break;

            case MediaKind::Audio:
                nvgBeginPath(vg);
                nvgCircle(vg, cx - 3, cy + 6, 3.6f);
                nvgFillColor(vg, glyph);
                nvgFill(vg);
                nvgBeginPath(vg);
                nvgRect(vg, cx - 0.5f, cy - 8, 2.2f, 14);
                nvgFillColor(vg, glyph);
                nvgFill(vg);
                break;

            case MediaKind::Image:
                nvgBeginPath(vg);
                nvgRoundedRect(vg, cx - 9, cy - 8, 18, 16, 2.5f);
                nvgStrokeColor(vg, glyph);
                nvgStrokeWidth(vg, 1.8f);
                nvgStroke(vg);
                nvgBeginPath(vg);
                nvgCircle(vg, cx - 4, cy - 3, 1.8f);
                nvgFillColor(vg, glyph);
                nvgFill(vg);
                nvgBeginPath(vg);
                nvgMoveTo(vg, cx - 8, cy + 6);
                nvgLineTo(vg, cx - 1, cy);
                nvgLineTo(vg, cx + 8, cy + 6);
                nvgStrokeColor(vg, glyph);
                nvgStrokeWidth(vg, 1.8f);
                nvgStroke(vg);
                break;

            default:
                nvgBeginPath(vg);
                nvgRoundedRect(vg, cx - 7, cy - 9, 14, 18, 2.5f);
                nvgStrokeColor(vg, glyph);
                nvgStrokeWidth(vg, 1.8f);
                nvgStroke(vg);
                nvgBeginPath(vg);
                nvgMoveTo(vg, cx - 3, cy - 2);
                nvgLineTo(vg, cx + 3, cy - 2);
                nvgMoveTo(vg, cx - 3, cy + 2);
                nvgLineTo(vg, cx + 3, cy + 2);
                nvgStrokeColor(vg, glyph);
                nvgStrokeWidth(vg, 1.5f);
                nvgStroke(vg);
                break;
        }
    }

private:
    bool isDir = false;
    MediaKind kind = MediaKind::None;
};

/// Small accent chevron shown at the end of directory rows.
class ChevronView : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 4, cy - 8);
        nvgLineTo(vg, cx + 4, cy);
        nvgLineTo(vg, cx - 4, cy + 8);
        nvgStrokeColor(vg, this->a(brls::Application::getTheme()["brls/accent"]));
        nvgStrokeWidth(vg, 2.2f);
        nvgStroke(vg);
    }
};

/// True when the bytes look like an image the texture loader can decode.
static bool looksLikeImage(const std::string& body) {
    if (body.size() <= 12) return false;
    return (body[0] == (char)0xFF && body[1] == (char)0xD8) ||
           (body[0] == (char)0x89 && body[1] == 'P') ||
           (body.compare(0, 4, "RIFF") == 0 && body.compare(8, 4, "WEBP") == 0);
}

/// Cache file name for a cover url. Providers re-sign thumbnail urls on every
/// listing (Aliyun puts an expiry and a signature in the query), so the
/// volatile parameters are dropped before hashing: without that the cached
/// cover would be useless as soon as the url is regenerated.
static std::string thumbCacheKey(const std::string& url) {
    // Aliyun thumbnails live on hosts like cn-beijing-data.aliyundrive.net and
    // carry STS credentials; every parameter that changes between two listings
    // of the same folder must be ignored, the rest (file identity, transform)
    // has to stay.
    static const char* kVolatile[] = {
        "expires",          "ossaccesskeyid",        "signature",
        "x-oss-signature",  "x-oss-signature-version", "x-oss-access-key-id",
        "x-oss-credential", "x-oss-date",            "x-oss-expires",
        "security-token",   "auth_key",              "token"};
    std::string base = url;
    std::string query;
    size_t mark = url.find('?');
    if (mark != std::string::npos) {
        base = url.substr(0, mark);
        query = url.substr(mark + 1);
    }
    std::string kept;
    size_t start = 0;
    while (start < query.size()) {
        size_t amp = query.find('&', start);
        std::string pair = query.substr(
            start, amp == std::string::npos ? std::string::npos : amp - start);
        std::string name = pair.substr(0, pair.find('='));
        std::transform(name.begin(), name.end(), name.begin(), ::tolower);
        bool drop = false;
        for (const char* volatileName : kVolatile)
            if (name == volatileName) drop = true;
        if (!drop && !pair.empty()) kept += kept.empty() ? pair : "&" + pair;
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    std::string key = kept.empty() ? base : base + "?" + kept;
    // FNV-1a: stable across runs and short enough for a file name.
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : key) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buf[24];
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)hash);
    return buf;
}

/// Downloaded cover images, kept as encoded bytes so recycled cells can show
/// them again without a second request, plus a copy under the data directory
/// so covers survive a restart.
class ThumbCache {
public:
    static ThumbCache& instance() {
        static ThumbCache cache;
        return cache;
    }

    /// In-memory hit. Cheap enough for the UI thread.
    bool get(const std::string& url, std::string* out) {
        std::lock_guard<std::mutex> lock(this->mutex);
        auto it = this->items.find(url);
        if (it == this->items.end()) return false;
        *out = it->second;
        return true;
    }

    /// Memory first, then the on-card copy. Reads a file, so worker threads
    /// only.
    bool getCached(const std::string& url, std::string* out) {
        if (this->get(url, out)) return true;
        std::string bytes;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            this->prepareDiskLocked();
            std::ifstream input(this->pathFor(url), std::ios::binary);
            if (!input.is_open()) return false;
            bytes.assign(std::istreambuf_iterator<char>(input),
                         std::istreambuf_iterator<char>());
        }
        if (!looksLikeImage(bytes)) return false;
        this->remember(url, bytes);
        *out = std::move(bytes);
        return true;
    }

    /// Keeps a downloaded cover for the next run. Only real images are stored.
    void put(const std::string& url, const std::string& bytes) {
        if (!looksLikeImage(bytes)) return;
        this->remember(url, bytes);

        std::string path;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            this->prepareDiskLocked();
            path = this->pathFor(url);
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        if (!output.is_open()) return;
        output.write(bytes.data(), (std::streamsize)bytes.size());
    }

private:
    void remember(const std::string& url, const std::string& bytes) {
        std::lock_guard<std::mutex> lock(this->mutex);
        // Browsing a huge folder should not grow this forever; dropping the
        // whole cache only costs a few re-downloads.
        if (this->items.size() >= 64) this->items.clear();
        this->items[url] = bytes;
    }

    std::string pathFor(const std::string& url) const {
        return nxkit::dataPath(kDirectory) + thumbCacheKey(url) + ".img";
    }

    void prepareDiskLocked() {
        if (this->diskReady) return;
        this->diskReady = true;
        const std::string directory = nxkit::dataPath(kDirectory);
        nxkit::ensureDirectory(directory);
        // Bounded footprint on the SD card: once the cap is reached the whole
        // directory is dropped, which is cheaper than tracking ages.
        int count = 0;
        if (DIR* dir = opendir(directory.c_str())) {
            while (dirent* entry = readdir(dir)) {
                if (entry->d_name[0] != '.') count++;
            }
            closedir(dir);
        }
        if (count < kMaxFiles) return;
        if (DIR* dir = opendir(directory.c_str())) {
            while (dirent* entry = readdir(dir)) {
                if (entry->d_name[0] == '.') continue;
                unlink((directory + entry->d_name).c_str());
            }
            closedir(dir);
        }
    }

    static constexpr const char* kDirectory = "thumb_cache/";
    static const int kMaxFiles = 400;

    std::mutex mutex;
    std::unordered_map<std::string, std::string> items;
    bool diskReady = false;
};

/// Adds a cover cache decision or a rejected body to the in-app network log.
static void logThumb(const char* method, const std::string& url, bool ok, size_t bytes,
                     const std::string& note, const std::string& snippet = "") {
    nxkit::HttpLogEntry entry;
    entry.time = (int64_t)time(nullptr);
    entry.method = method;
    entry.url = url;
    entry.ok = ok;
    entry.bytes = bytes;
    entry.note = note;
    entry.snippet = snippet;
    nxkit::HttpLog::instance().add(std::move(entry));
}

/// Downloads cover images with a small concurrency cap. A poster wall asks
/// for dozens of images at once and the Switch cannot hold that many TLS
/// sessions, so requests are queued instead of spawning one thread each.
class ThumbQueue {
public:
    struct Job {
        std::string url;
        std::string headers;
    };

    static ThumbQueue& instance() {
        static ThumbQueue queue;
        return queue;
    }

    void submit(const std::string& url, const std::string& headers,
                std::function<void(const std::string&)> callback) {
        std::string cached;
        if (ThumbCache::instance().get(url, &cached)) {
            // Recycled cells ask for the same cover again and again; log each
            // url once so cache hits are visible without flooding the ring.
            bool firstHit = false;
            {
                std::lock_guard<std::mutex> lock(this->mutex);
                if (this->loggedHits.size() > 4000) this->loggedHits.clear();
                firstHit = this->loggedHits.insert(url).second;
            }
            if (firstHit)
                logThumb("CACHE", url, true, cached.size(),
                         "命中内存封面缓存，未发请求");
            callback(cached);
            return;
        }

        std::vector<Job> toStart;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            // Cards that share a poster (a season, a folder's thumbnails)
            // must not each open their own request.
            auto waiting = this->waiting.find(url);
            if (waiting != this->waiting.end()) {
                waiting->second.push_back(std::move(callback));
                return;
            }
            this->waiting.emplace(
                url, std::vector<std::function<void(const std::string&)>>{
                         std::move(callback)});
            this->queue.push_back({url, headers});
            this->takeLocked(&toStart);
        }
        for (auto& job : toStart) this->start(job.url, job.headers);
    }

private:
    /// Moves as many queued jobs as the concurrency cap allows into `jobs`;
    /// the caller starts them once the lock is released.
    void takeLocked(std::vector<Job>* jobs) {
        while (this->active < kMaxActive && !this->queue.empty()) {
            jobs->push_back(std::move(this->queue.front()));
            this->queue.pop_front();
            this->active += 1;
        }
    }

    void start(std::string url, std::string headers) {
        cpr::async([url, headers] {
            std::string cached;
            // A cover kept from an earlier run is served without a request.
            if (ThumbCache::instance().getCached(url, &cached)) {
                logThumb("CACHE", url, true, cached.size(), "命中本地封面缓存，未发请求");
                brls::sync([url, cached] {
                    ThumbQueue::instance().finish(url, cached);
                });
                return;
            }
            std::string body;
            try {
                nxkit::HttpClient client;
                client.setHeaderBlock(headers);
                client.setTimeout(15000);
                nxkit::HttpResult result = client.get(url);
                if (result.ok) body = std::move(result.body);
            } catch (const std::exception&) {
            }
            // Only real images may go into the texture cache: an error body
            // (JSON/XML) would otherwise be silently cached as a "cover".
            if (!body.empty() && !looksLikeImage(body)) {
                std::string snippet = body.substr(0, 160);
                for (char& c : snippet)
                    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
                logThumb("COVER", url, false, body.size(), "响应不是图片，已丢弃", snippet);
                body.clear();
            }
            if (!body.empty()) ThumbCache::instance().put(url, body);
            brls::sync(
                [url, body] { ThumbQueue::instance().finish(url, body); });
        });
    }

    void finish(const std::string& url, const std::string& body) {
        std::vector<std::function<void(const std::string&)>> callbacks;
        std::vector<Job> toStart;
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            auto it = this->waiting.find(url);
            if (it != this->waiting.end()) {
                callbacks = std::move(it->second);
                this->waiting.erase(it);
            }
            this->active -= 1;
            this->takeLocked(&toStart);
        }
        for (auto& callback : callbacks)
            if (callback) callback(body);
        for (auto& job : toStart) this->start(job.url, job.headers);
    }

    static const int kMaxActive = 2;
    std::mutex mutex;
    std::deque<Job> queue;
    std::set<std::string> loggedHits;
    std::unordered_map<std::string,
                       std::vector<std::function<void(const std::string&)>>>
        waiting;
    int active = 0;
};

/// Cover band of the grid card. It paints a soft tint of the file type with
/// rounded top corners matching the card, and hosts the type badge.
class CoverPlate : public brls::Box {
public:
    CoverPlate() : brls::Box(brls::Axis::ROW) {
        this->setJustifyContent(brls::JustifyContent::CENTER);
        this->setAlignItems(brls::AlignItems::CENTER);
    }

    void setTint(NVGcolor color) {
        this->tint = color;
        this->invalidate();
    }

    /// Hidden in list mode, where this view is only an icon slot.
    void setPlateVisible(bool value) {
        this->plateVisible = value;
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (this->plateVisible && width > 0 && height > 0) {
            float radius = this->getCornerRadius();
            nvgBeginPath(vg);
            nvgRoundedRectVarying(vg, x, y, width, height, radius, radius, 0,
                                  0);
            nvgFillColor(vg, this->a(this->tint));
            nvgFill(vg);
        }
        brls::Box::draw(vg, x, y, width, height, style, ctx);
    }

private:
    NVGcolor tint = nvgRGBA(0, 0, 0, 0);
    bool plateVisible = false;
};

// -----------------------------------------------------------------------------
// FileRowCell
// -----------------------------------------------------------------------------

class FileRowCell : public RecyclingGridItem {
public:
    explicit FileRowCell(FileListPage* page)
        : page(page), listMode(page->isListMode()) {
        brls::Theme theme = brls::Application::getTheme();

        this->setFocusable(true);
        this->setBackgroundColor(theme["cloud/surface"]);
        this->setBorderThickness(0);

        // The thumb holds the cover image and the type badge: a plain icon
        // slot in list mode and the tinted cover band of the grid card.
        this->thumb = new CoverPlate();
        this->cover = new CoverImageView();
        // Overlay: the cover sits above the tint plate and below the badge
        // without taking part in the row layout of the plate.
        this->cover->setPositionType(brls::PositionType::ABSOLUTE);
        this->cover->setPositionTop(0);
        this->cover->setPositionLeft(0);
        this->thumb->addView(this->cover);
        this->badge = new FileTypeBadge();
        this->thumb->addView(this->badge);
        this->addView(this->thumb);

        // Which drive the entry came from (recent list only), overlaid on the
        // cover in grid mode and folded into the meta line in list mode.
        this->providerPill = new brls::Box(brls::Axis::ROW);
        this->providerPill->setPositionType(brls::PositionType::ABSOLUTE);
        this->providerPill->setPositionTop(8);
        this->providerPill->setPositionLeft(8);
        this->providerPill->setAlignItems(brls::AlignItems::CENTER);
        this->providerPill->setHeight(20);
        this->providerPill->setPadding(0, 8, 0, 8);
        this->providerPill->setCornerRadius(10);
        this->providerPill->setBackgroundColor(nvgRGBA(0, 0, 0, 150));
        this->providerPill->setVisibility(brls::Visibility::GONE);
        this->providerLabel = new brls::Label();
        this->providerLabel->setFontSize(11);
        this->providerLabel->setTextColor(nvgRGB(255, 255, 255));
        this->providerLabel->setHeight(15);
        this->providerPill->addView(this->providerLabel);
        this->thumb->addView(this->providerPill);

        this->textBox = new brls::Box(brls::Axis::COLUMN);
        this->textBox->setGrow(1);
        this->textBox->setJustifyContent(brls::JustifyContent::CENTER);
        this->addView(this->textBox);

        this->nameLabel = new brls::Label();
        this->nameLabel->setSingleLine(true);
        this->nameLabel->setAnimated(true);
        this->nameLabel->setTextColor(theme["cloud/text"]);
        this->textBox->addView(this->nameLabel);

        this->metaLabel = new brls::Label();
        this->metaLabel->setTextColor(theme["cloud/text_secondary"]);
        this->textBox->addView(this->metaLabel);

        this->chevron = new ChevronView();
        this->addView(this->chevron);

        this->applyLayout();

        // X opens the item actions menu. getIndex() resolves at press time,
        // so reused cells always act on the currently bound item.
        this->registerAction(
            "cloud/files/more"_i18n, brls::BUTTON_X,
            [this](brls::View*) -> bool {
                this->page->showItemActions(this->getIndex());
                return true;
            },
            false);
    }

    /// Switches between the compact grid card and the tall list row.
    void setListMode(bool value) {
        if (this->listMode == value) return;
        this->listMode = value;
        this->applyLayout();
    }

    void setFile(const DriveFile& file) {
        this->badge->setKind(file.isDir, file.mediaKind());
        this->thumb->setTint(typeTint(file.isDir, file.mediaKind()));
        this->nameLabel->setText(file.name);

        const std::string provider = providerDisplayName(file);
        this->providerLabel->setText(provider);
        // Directories carry the pill too on the starred list: the entry says
        // which drive it came from and the browse listing never fills the
        // fields, so this only lights up locally stored entries.
        this->hasProvider = !provider.empty();
        bool showPill = !this->listMode && this->hasProvider;
        this->providerPill->setVisibility(showPill
                                              ? brls::Visibility::VISIBLE
                                              : brls::Visibility::GONE);

        std::string meta = typeTagOf(file);
        if (!file.isDir && file.size > 0)
            meta += "  ·  " + formatSize(file.size);
        std::string date = formatDate(file.updatedAt);
        if (!date.empty()) meta += "  ·  " + date;
        if (this->listMode && !provider.empty())
            meta = provider + "  ·  " + meta;
        this->metaLabel->setText(meta);

        this->chevron->setVisibility(this->listMode && file.isDir
                                         ? brls::Visibility::VISIBLE
                                         : brls::Visibility::GONE);

        this->loadCover(file);
        this->refreshFocusStyle();
    }

    void onFocusGained() override {
        RecyclingGridItem::onFocusGained();
        this->refreshFocusStyle();
        // Reloads (pagination, sorting) re-select the grid's default cell; keep
        // it on the cell the user actually points at.
        this->page->noteCellFocus(this->getIndex());
    }

    void onFocusLost() override {
        RecyclingGridItem::onFocusLost();
        this->refreshFocusStyle();
    }

    static RecyclingGridItem* create(FileListPage* page) {
        return new FileRowCell(page);
    }

    ~FileRowCell() override { *this->alive = false; }

private:
    /// Shows the file's cover thumbnail when the provider exposes one. The
    /// badge stays as the fallback while the image is missing or loading.
    void loadCover(const DriveFile& file) {
        const uint64_t generation = ++this->coverGeneration;
        this->cover->clearImage();
        this->badge->setVisibility(brls::Visibility::VISIBLE);
        if (file.isDir) return;
        if (file.thumb.empty()) {
            // Shares expose no thumbnail, so movies get a scraped poster
            // instead of the generic badge.
            if (file.mediaKind() == MediaKind::Video)
                this->loadScrapedCover(file, generation);
            return;
        }

        const std::string url = file.thumb;
        std::string cached;
        if (ThumbCache::instance().get(url, &cached)) {
            if (!this->applyCover(cached, generation))
                logThumb("COVER", url, false, cached.size(), "图片解码失败，未显示");
            return;
        }
        this->page->loadThumbnail(
            url, file.providerId,
            [this, weak = std::weak_ptr<bool>(this->alive), generation,
             url](const std::string& bytes) {
                auto alive = weak.lock();
                if (!alive || !*alive) return;
                if (!this->applyCover(bytes, generation))
                    logThumb("COVER", url, false, bytes.size(), "图片解码失败，未显示");
            });
    }

    /// Returns false when the bytes could not be turned into a texture; a
    /// stale generation is not a failure.
    bool applyCover(const std::string& bytes, uint64_t generation) {
        if (generation != this->coverGeneration) return true;
        if (!this->cover->setImageData(bytes)) return false;
        this->badge->setVisibility(brls::Visibility::GONE);
        this->invalidate();
        return true;
    }

    /// Poster scraped from the file / folder name and cached on the SD card.
    /// The fetcher hands back encoded bytes, so the cell only uploads a
    /// texture and a recycled cell is harmless.
    void loadScrapedCover(const DriveFile& file, uint64_t generation) {
        cloud::fetchVideoCover(
            file.name, file.parentName,
            [this, weak = std::weak_ptr<bool>(this->alive), generation](
                const std::string& bytes) {
                auto alive = weak.lock();
                if (!alive || !*alive) return;
                if (generation != this->coverGeneration || bytes.empty())
                    return;
                if (this->applyCover(bytes, generation))
                    this->badge->setVisibility(brls::Visibility::GONE);
            });
    }

    void applyLayout() {
        if (this->listMode) {
            // Single column: icon, title and metadata on one line.
            this->setAxis(brls::Axis::ROW);
            this->setAlignItems(brls::AlignItems::CENTER);
            this->setPadding(0, 24, 0, 20);
            this->setCornerRadius(16);
            this->setHighlightCornerRadius(16);

            this->thumb->setPlateVisible(false);
            this->thumb->setCornerRadius(0);
            this->thumb->setDimensions(56, 56);
            this->thumb->setMarginRight(18);
            this->badge->setDimensions(56, 56);
            this->cover->setDimensions(56, 56);
            this->cover->setCornerRadii(12, 12);

            this->textBox->setGrow(1);
            this->textBox->setPadding(0);
            this->nameLabel->setFontSize(21);
            this->metaLabel->setFontSize(14);
            this->metaLabel->setMarginTop(4);

            this->chevron->setVisibility(brls::Visibility::VISIBLE);
            this->chevron->setDimensions(22, 22);
            this->chevron->setMarginLeft(12);
            this->providerPill->setVisibility(brls::Visibility::GONE);
        } else {
            // Poster tile: the cover fills most of the card, text below.
            this->setAxis(brls::Axis::COLUMN);
            this->setAlignItems(brls::AlignItems::FLEX_START);
            this->setPadding(0);
            this->setCornerRadius(18);
            this->setHighlightCornerRadius(18);

            this->thumb->setPlateVisible(true);
            this->thumb->setCornerRadius(18);
            this->thumb->setWidthPercentage(100);
            this->thumb->setHeight(124);
            this->thumb->setMarginRight(0);
            this->badge->setDimensions(44, 44);
            this->cover->setWidthPercentage(100);
            this->cover->setHeight(124);
            this->cover->setCornerRadii(18, 0);

            this->textBox->setGrow(0);
            this->textBox->setPadding(12, 16, 14, 16);
            this->nameLabel->setFontSize(18);
            this->metaLabel->setFontSize(12);
            this->metaLabel->setMarginTop(3);

            this->chevron->setVisibility(brls::Visibility::GONE);
            this->providerPill->setVisibility(
                this->hasProvider ? brls::Visibility::VISIBLE
                                  : brls::Visibility::GONE);
        }
        this->invalidate();
    }

    void refreshFocusStyle() {
        brls::Theme theme = brls::Application::getTheme();
        bool selected = this->isFocused();
        // Flat cards: only the focused one lifts to a lighter surface and
        // gains a thin accent outline.
        this->setBackgroundColor(selected ? theme["cloud/surface_alt"]
                                          : theme["cloud/surface"]);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(selected ? 2.0f : 0.0f);
        this->nameLabel->setTextColor(theme["cloud/text"]);
    }

    FileListPage* page;
    bool listMode = false;
    bool hasProvider = false;
    CoverPlate* thumb = nullptr;
    CoverImageView* cover = nullptr;
    brls::Box* providerPill = nullptr;
    brls::Label* providerLabel = nullptr;
    brls::Box* textBox = nullptr;
    FileTypeBadge* badge = nullptr;
    brls::Label* nameLabel = nullptr;
    brls::Label* metaLabel = nullptr;
    ChevronView* chevron = nullptr;
    uint64_t coverGeneration = 0;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

// -----------------------------------------------------------------------------
// FileListDataSource
// -----------------------------------------------------------------------------

class FileListDataSource : public RecyclingGridDataSource {
public:
    explicit FileListDataSource(FileListPage* page) : page(page) {}

    size_t getItemCount() override { return this->files.size(); }

    RecyclingGridItem* cellForRow(RecyclingGrid* recycler,
                                  size_t index) override {
        auto* cell = (FileRowCell*)recycler->dequeueReusableCell("file");
        cell->setListMode(this->page->isListMode());
        cell->setFile(this->files[index]);
        return cell;
    }

    float heightForRow(RecyclingGrid*, size_t) override {
        return this->page->isListMode() ? kListRowHeight : kGridRowHeight;
    }

    void onItemSelected(RecyclingGrid*, size_t index) override {
        this->page->openItem(index);
    }

    void clearData() override { this->files.clear(); }

    FileListPage* page;
    std::vector<DriveFile> files;
    /// Favorites mode: last rendered list, so re-entering the tab without
    /// any change does not rebuild the grid and steal the focus.
    std::string signature;
};

// -----------------------------------------------------------------------------
// RecentTimelineDataSource
// -----------------------------------------------------------------------------

/// Unified poster wall for the Recent tab: videos reuse FileRowCell, while
/// albums and books use their own sleeves so all three kinds sit together.
class RecentTimelineDataSource : public RecyclingGridDataSource {
public:
    explicit RecentTimelineDataSource(FileListPage* page) : page(page) {}

    size_t getItemCount() override { return this->items.size(); }

    RecyclingGridItem* cellForRow(RecyclingGrid* recycler,
                                  size_t index) override {
        if (index >= this->items.size()) return nullptr;
        const RecentTimelineItem& item = this->items[index];
        if (item.album) {
            auto* cell = (RecentAlbumCell*)recycler->dequeueReusableCell(
                "recent_album");
            if (item.albumIndex < this->albums.size())
                cell->setAlbum(this->albums[item.albumIndex]);
            return cell;
        }
        if (item.book) {
            auto* cell = (RecentBookCell*)recycler->dequeueReusableCell(
                "recent_book");
            if (item.bookIndex < this->books.size())
                cell->setBook(this->books[item.bookIndex]);
            return cell;
        }
        auto* cell = (FileRowCell*)recycler->dequeueReusableCell("file");
        cell->setListMode(false);
        cell->setFile(item.file);
        return cell;
    }

    float heightForRow(RecyclingGrid*, size_t) override {
        return kGridRowHeight;
    }

    void onItemSelected(RecyclingGrid*, size_t index) override {
        this->page->openItem(index);
    }

    void clearData() override {
        this->items.clear();
        this->albums.clear();
        this->books.clear();
        this->videos.clear();
    }

    FileListPage* page;
    std::vector<RecentTimelineItem> items;
    std::vector<ListeningAlbum> albums;
    std::vector<BookEntry> books;
    /// Videos of the timeline, used as the player queue for a video row.
    std::vector<DriveFile> videos;
    std::string signature;
};

/// Music-album wall for the Albums tab: everything played from the shelf,
/// newest first, so the tab works as "continue listening".
class AlbumWallDataSource : public RecyclingGridDataSource {
public:
    explicit AlbumWallDataSource(FileListPage* page) : page(page) {}

    size_t getItemCount() override { return this->albums.size(); }

    RecyclingGridItem* cellForRow(RecyclingGrid* recycler,
                                  size_t index) override {
        if (index >= this->albums.size()) return nullptr;
        auto* cell = (RecentAlbumCell*)recycler->dequeueReusableCell(
            "recent_album");
        cell->setAlbum(this->albums[index]);
        return cell;
    }

    float heightForRow(RecyclingGrid*, size_t) override {
        return kGridRowHeight;
    }

    void onItemSelected(RecyclingGrid*, size_t index) override {
        this->page->openItem(index);
    }

    void clearData() override { this->albums.clear(); }

    FileListPage* page;
    std::vector<ListeningAlbum> albums;
    std::string signature;
};

FileListPage::FileListPage() : mode(Mode::Browse) {
    this->provider = DriveManager::instance().current();
    this->providerGeneration = DriveManager::instance().generation();
    this->pathStack.emplace_back(this->provider->rootId(), "");
    this->setup();
    this->refresh();
}

FileListPage::FileListPage(Mode mode) : mode(mode) {
    this->provider = DriveManager::instance().current();
    this->providerGeneration = DriveManager::instance().generation();
    this->pathStack.emplace_back(this->provider->rootId(), "");
    this->setup();
    this->refresh();
}

FileListPage::FileListPage(
    std::function<void(const std::string& dirId, const std::string& dirName)>
        onPick)
    : mode(Mode::Picker), pickCallback(std::move(onPick)) {
    this->provider = DriveManager::instance().current();
    this->pathStack.emplace_back(this->provider->rootId(), "");
    this->setup();
    this->refresh();
}

FileListPage::~FileListPage() { *this->alive = false; }

void FileListPage::loadThumbnail(
    const std::string& url, const std::string& providerId,
    std::function<void(const std::string&)> callback) {
    // Recent entries can come from any drive: use the headers of the drive
    // the entry belongs to, not the currently active one.
    std::shared_ptr<DriveProvider> source = this->provider;
    if (!providerId.empty()) {
        if (auto resolved = DriveManager::instance().find(providerId))
            source = resolved;
    }
    std::string headers = source ? source->thumbnailHeaders() : std::string();
    auto alive = this->alive;
    ThumbQueue::instance().submit(
        url, headers,
        [alive, callback = std::move(callback)](const std::string& bytes) {
            if (!*alive || bytes.empty()) return;
            callback(bytes);
        });
}

void FileListPage::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    // Recent / album / favorite lists are local, refresh them whenever the
    // tab is shown.
    if (this->mode == Mode::Recent || this->mode == Mode::Albums ||
        (this->mode == Mode::Favorites && !this->favBrowsing)) {
        this->refresh();
        return;
    }
    // Switching the active drive elsewhere leaves this page pointing at the
    // previous provider, so restart at that provider's root.
    auto& manager = DriveManager::instance();
    if ((this->mode == Mode::Browse || this->mode == Mode::Favorites) &&
        manager.generation() != this->providerGeneration) {
        this->providerGeneration = manager.generation();
        this->provider = manager.current();
        // A favorited folder was being browsed: switching drives drops back
        // to the starred list instead of an unrelated provider's root.
        if (this->mode == Mode::Favorites && this->favBrowsing) {
            this->favBrowsing = false;
            // The folder's files rewrote the grid; drop the signature so the
            // starred list redraws instead of skipping via the dedup.
            auto* source = (FileListDataSource*)this->dataSource;
            if (source) source->signature.clear();
        }
        this->pathStack.clear();
        this->pathStack.emplace_back(this->provider->rootId(), "");
        if (this->uploadButton)
            this->uploadButton->setVisibility(
                this->provider->supportsUpload() ? brls::Visibility::VISIBLE
                                                 : brls::Visibility::GONE);
        this->refresh();
        return;
    }
    // The page is built before login, so reload once the account is connected.
    if (this->provider->isLoggedIn() != this->wasLoggedIn) this->refresh();
}

brls::View* FileListPage::getDefaultFocus() {
    if (this->emptyView &&
        this->emptyView->getVisibility() == brls::Visibility::VISIBLE) {
        if (auto* target = this->emptyView->focusTarget()) return target;
    }
    if (this->grid &&
        this->grid->getVisibility() == brls::Visibility::VISIBLE &&
        this->grid->getItemCount() > 0) {
        if (brls::View* target = this->grid->getDefaultFocus()) return target;
    }
    return brls::Box::getDefaultFocus();
}

brls::View* FileListPage::getNextFocus(brls::FocusDirection direction,
                                       brls::View* currentView) {
    bool emptyVisible =
        this->emptyView &&
        this->emptyView->getVisibility() == brls::Visibility::VISIBLE;
    // Up out of the empty state has to land on the toolbar. The hidden grid
    // sits between the two in the child list, and its getDefaultFocus() hands
    // back a cell that is no longer visible, so the focus silently vanished.
    if (direction == brls::FocusDirection::UP && emptyVisible &&
        this->headerFocus && currentView &&
        isFocusWithin(currentView, this->emptyView))
        return this->headerFocus;
    // Coming back down from the toolbar: land on the list, or on the empty
    // state action when there is nothing to list.
    if (direction == brls::FocusDirection::DOWN && this->header &&
        currentView && isFocusWithin(currentView, this->header)) {
        if (this->grid &&
            this->grid->getVisibility() == brls::Visibility::VISIBLE) {
            if (brls::View* cell = this->grid->getDefaultFocus()) return cell;
        }
        if (emptyVisible) {
            if (brls::View* target = this->emptyView->focusTarget())
                return target;
        }
    }
    return brls::Box::getNextFocus(direction, currentView);
}

void FileListPage::setup() {
    this->setAxis(brls::Axis::COLUMN);

    // The recent / album tabs are home-style walls, not file listings.
    if (this->mode == Mode::Recent || this->mode == Mode::Albums) {
        this->buildHome();
        return;
    }

    brls::Theme theme = brls::Application::getTheme();

    brls::Box* header = new brls::Box(brls::Axis::COLUMN);
    this->header = header;
    header->setPadding(14, 40, 10, 40);

    brls::Box* titleRow = new brls::Box(brls::Axis::ROW);
    titleRow->setAlignItems(brls::AlignItems::CENTER);

    // No page title: a small location trail on the left, then the item count
    // and the icon actions on the right.
    this->breadcrumb = new brls::Label();
    this->breadcrumb->setGrow(1);
    this->breadcrumb->setFontSize(16);
    this->breadcrumb->setTextColor(theme["cloud/text_secondary"]);
    this->breadcrumb->setSingleLine(true);
    this->breadcrumb->setAnimated(true);
    this->breadcrumb->setHeight(20);
    titleRow->addView(this->breadcrumb);

    this->subtitleLabel = new brls::Label();
    this->subtitleLabel->setFontSize(13);
    this->subtitleLabel->setTextColor(theme["cloud/text_secondary"]);
    this->subtitleLabel->setSingleLine(true);
    this->subtitleLabel->setHeight(18);
    this->subtitleLabel->setMargins(0, 12, 0, 16);
    titleRow->addView(this->subtitleLabel);

    if (this->mode == Mode::Browse) {
        brls::Button* search = new brls::Button();
        search->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
        search->setFontSize(24);
        search->setMargins(0, 0, 0, 12);
        search->setText(kIconSearch);
        search->registerClickAction([this](brls::View*) {
            this->promptSearch();
            return true;
        });
        titleRow->addView(search);
        this->headerFocus = search;
    }

    this->viewToggle = new brls::Button();
    this->viewToggle->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
    this->viewToggle->setFontSize(24);
    this->viewToggle->setMargins(0, 0, 0, 12);
    this->viewToggle->setText(this->listMode ? kIconViewGrid
                                             : kIconViewList);
    this->viewToggle->registerClickAction([this](brls::View*) {
        this->toggleViewMode();
        return true;
    });
    titleRow->addView(this->viewToggle);
    if (!this->headerFocus) this->headerFocus = this->viewToggle;

    brls::Button* refresh = new brls::Button();
    refresh->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
    refresh->setFontSize(24);
    refresh->setMargins(0, 0, 0, 12);
    refresh->setText(kIconRefresh);
    refresh->registerClickAction([this](brls::View*) {
        this->refresh();
        return true;
    });
    titleRow->addView(refresh);

    // Y is taken by the sort menu now, so creating a folder needs a visible
    // entry point of its own (only meaningful in the real browser).
    if (this->mode == Mode::Browse) {
        // Always built, because the page outlives a drive switch: the icon is
        // only shown for providers that actually implement upload (see
        // willAppear, which re-evaluates it for the new provider).
        brls::Button* upload = new brls::Button();
        this->uploadButton = upload;
        upload->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
        upload->setFontSize(24);
        upload->setMargins(0, 0, 0, 16);
        upload->setText(kIconUpload);
        upload->setVisibility(this->provider && this->provider->supportsUpload()
                                  ? brls::Visibility::VISIBLE
                                  : brls::Visibility::GONE);
        upload->registerClickAction([this](brls::View*) {
            this->promptUpload();
            return true;
        });
        titleRow->addView(upload);

        brls::Button* newFolder = new brls::Button();
        newFolder->setStyle(&brls::BUTTONSTYLE_BORDERLESS);
        newFolder->setFontSize(24);
        newFolder->setMargins(0, 0, 0, 16);
        newFolder->setText(kIconNewFolder);
        newFolder->registerClickAction([this](brls::View*) {
            this->promptMakeDir();
            return true;
        });
        titleRow->addView(newFolder);
    }

    header->addView(titleRow);

    this->addView(header);

    this->buildGrid();

    this->emptyView = new CloudEmptyView();
    this->emptyView->setVisibility(brls::Visibility::GONE);
    this->addView(this->emptyView);

    // B is handled by the tab frame (see onBackRequested), which asks the page
    // first so folder navigation still works.

    if (this->mode == Mode::Picker) {
        // The picker is pushed as a plain activity, so nothing draws the key
        // hints; without them "select this folder" had no visible entry point.
        brls::Box* bar = new brls::Box(brls::Axis::ROW);
        bar->setAlignItems(brls::AlignItems::CENTER);
        bar->setPadding(6, 40, 14, 40);

        brls::Label* hint = new brls::Label();
        hint->setText("Y  " + brls::getStr("cloud/files/pick_here") + "    B  " +
                      brls::getStr("hints/back"));
        hint->setFontSize(14);
        hint->setTextColor(theme["cloud/text_secondary"]);
        bar->addView(hint);
        this->addView(bar);

        // Y picks the current directory.
        this->registerAction(
            "cloud/files/pick_here"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->pickCurrentDirectory();
                return true;
            });
        // As its own activity the picker has no tab frame behind it, so B has
        // to walk up the tree on its own and close the page at the root.
        this->registerAction(
            "hints/back"_i18n, brls::BUTTON_B,
            [this](brls::View*) -> bool {
                if (!this->onBackRequested())
                    brls::Application::popActivity();
                return true;
            });
    } else {
        // Y opens the sort menu.
        this->registerAction(
            "cloud/files/sort"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->showSortMenu();
                return true;
            });
    }

    this->updateBreadcrumb();
}

void FileListPage::buildGrid() {
    this->grid = new RecyclingGrid();
    this->grid->setGrow(1);
    // The recent / album walls are always four-column poster grids; the
    // browser keeps its list / grid toggle.
    const bool singleColumn = this->mode == Mode::Browse && this->listMode;
    this->grid->spanCount          = singleColumn ? 1 : 4;
    this->grid->estimatedRowHeight =
        singleColumn ? kListRowHeight : kGridRowHeight;
    this->grid->estimatedRowSpace = singleColumn ? 8 : 14;
    this->grid->setPaddingTop(4);
    this->grid->setPaddingBottom(32);
    this->grid->setPaddingLeft(40);
    this->grid->setPaddingRight(40);

    if (this->mode == Mode::Recent) {
        auto* source = new RecentTimelineDataSource(this);
        this->dataSource = source;
        this->grid->registerCell(
            "file", [this] { return FileRowCell::create(this); });
        this->grid->registerCell(
            "recent_album", [this] { return RecentAlbumCell::create(this); });
        this->grid->registerCell(
            "recent_book", [this] { return RecentBookCell::create(this); });
        this->grid->setDataSource(source);
    } else if (this->mode == Mode::Albums) {
        auto* source = new AlbumWallDataSource(this);
        this->dataSource = source;
        this->grid->registerCell(
            "recent_album", [this] { return RecentAlbumCell::create(this); });
        this->grid->setDataSource(source);
    } else {
        auto* source = new FileListDataSource(this);
        this->dataSource = source;
        this->grid->registerCell(
            "file", [this] { return FileRowCell::create(this); });
        this->grid->setDataSource(source);
    }
    // Recent never pages: loadNextPage() returns immediately there.
    this->grid->onNextPage([this] { this->loadNextPage(); });

    this->addView(this->grid);
}

void FileListPage::buildHome() {
    // The recent / album tabs reuse the file browser grid so all tabs share the
    // same look and the same grid focus handling (DPAD and analog stick).
    this->buildGrid();

    this->emptyView = new CloudEmptyView();
    this->emptyView->setVisibility(brls::Visibility::GONE);
    this->addView(this->emptyView);

    // Y clears the whole wall; X on an item offers a per-entry removal.
    if (this->mode == Mode::Albums) {
        this->registerAction(
            "cloud/albums/clear"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->confirmClearAlbums();
                return true;
            });
    } else {
        this->registerAction(
            "cloud/recent/clear"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->confirmClearRecent();
                return true;
            });
    }
}

void FileListPage::updateBreadcrumb() {
    if (this->searching) {
        this->breadcrumb->setText(
            brls::getStr("cloud/files/search_trail", this->searchKeyword));
        return;
    }
    bool picker = this->mode == Mode::Picker;

    // One compact trail: "根目录 / 电影 / 2024". There is no big title, so
    // the current folder has to be visible here.
    std::string trail = picker ? "cloud/files/picker_title"_i18n
                               : "cloud/files/root"_i18n;
    for (size_t i = 1; i < this->pathStack.size(); i++)
        trail += " / " + this->pathStack[i].second;
    this->breadcrumb->setText(trail);
    brls::Logger::info("cloud: breadcrumb '{}'", trail);
}

void FileListPage::updateSubtitle() {
    auto* source = (FileListDataSource*)this->dataSource;
    size_t count = source->files.size();
    std::string text = std::to_string(count) + " " + "cloud/files/items"_i18n;
    if (this->total > 0 && (size_t)this->total != count)
        text = std::to_string(count) + " / " + std::to_string(this->total) +
               " " + "cloud/files/items"_i18n;
    this->subtitleLabel->setText(text);
}

bool FileListPage::isFocusWithin(brls::View* view, brls::View* ancestor) {
    for (brls::View* current = view; current; current = current->getParent())
        if (current == ancestor) return true;
    return false;
}

void FileListPage::showGrid() {
    this->emptyView->setVisibility(brls::Visibility::GONE);
    this->grid->setVisibility(brls::Visibility::VISIBLE);
}

void FileListPage::showLoginState() {
    this->focusEmptyOnLoad = false;
    // The recent page has no grid or header labels: only the empty state is
    // shared between the two layouts.
    if (this->grid) this->grid->setVisibility(brls::Visibility::GONE);
    this->emptyView->setVisibility(brls::Visibility::VISIBLE);
    bool isSmb = this->provider && this->provider->kind() == "smb";
    bool isWebDav = this->provider && this->provider->kind() == "webdav";
    bool isJellyfin = this->provider && this->provider->kind() == "jellyfin";
    this->emptyView->setContent(
        CloudEmptyView::Mode::Login,
        isSmb ? "cloud/profile/guest"_i18n
              : isWebDav ? "cloud/webdav/title"_i18n
              : isJellyfin ? "cloud/jellyfin/title"_i18n
                          : "cloud/files/login_title"_i18n,
        isSmb ? "cloud/smb/login_desc"_i18n
              : isWebDav ? "cloud/webdav/url_value"_i18n
              : isJellyfin ? "cloud/jellyfin/hint"_i18n
                           : "cloud/files/login_desc"_i18n);
    this->emptyView->setAction(
        isSmb ? "cloud/smb/configure"_i18n
              : isWebDav ? "cloud/webdav/configure"_i18n
              : isJellyfin ? "cloud/jellyfin/configure"_i18n
                           : "cloud/files/login_action"_i18n,
        [] { brls::Application::pushActivity(new LoginPage()); });
    if (this->subtitleLabel)
        this->subtitleLabel->setText("cloud/files/not_signed_in"_i18n);

    // Move focus away from a list that is about to disappear.
    if (this->grid &&
        isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
        if (auto* target = this->emptyView->focusTarget())
            brls::Application::giveFocus(target);
    }
}

void FileListPage::showEmptyState() {
    listLog("list: empty state total=" + std::to_string(this->total) +
            " dir=" + this->pathStack.back().second);
    this->grid->setVisibility(brls::Visibility::GONE);
    this->emptyView->setVisibility(brls::Visibility::VISIBLE);

    if (this->mode == Mode::Recent) {
        this->emptyView->setContent(CloudEmptyView::Mode::Empty,
                                    "cloud/recent/empty_title"_i18n,
                                    "cloud/recent/empty_desc"_i18n);
        this->emptyView->setAction("", nullptr);
    } else if (this->mode == Mode::Picker) {
        this->emptyView->setContent(
            CloudEmptyView::Mode::Empty,
            "cloud/files/empty_picker_title"_i18n,
            "cloud/files/empty_picker_desc"_i18n);
        this->emptyView->setAction("cloud/files/pick_here"_i18n,
                                   [this] { this->pickCurrentDirectory(); });
    } else {
        this->emptyView->setContent(CloudEmptyView::Mode::Empty,
                                    "cloud/files/empty_title"_i18n,
                                    "cloud/files/empty_desc"_i18n);
        this->emptyView->setAction("cloud/files/mkdir"_i18n,
                                   [this] { this->promptMakeDir(); });
    }
    this->updateSubtitle();

    // Entering an empty folder removes every grid cell, so the old focus no
    // longer sits inside the grid and the check below would skip the transfer.
    // focusEmptyOnLoad remembers that the folder change came from the list.
    bool fromList = this->focusEmptyOnLoad;
    this->focusEmptyOnLoad = false;
    if (fromList ||
        isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
        brls::View* target = this->emptyView->focusTarget();
        if (target) {
            brls::Application::giveFocus(target);
            listLog(std::string("list: empty focus moved=") +
                    (brls::Application::getCurrentFocus() == target ? "1"
                                                                   : "0"));
            // The layout pass that reveals the empty state runs after this
            // callback; if it dropped the focus again, put it back once.
            auto alive = this->alive;
            brls::delay(120, [this, alive, target] {
                if (!*alive) return;
                if (brls::Application::getCurrentFocus() != target)
                    brls::Application::giveFocus(target);
            });
        } else {
            listLog("list: empty focus target missing");
        }
    }
}

void FileListPage::showErrorState(const std::string& error) {
    listLog("list: error state: " + error);
    this->focusEmptyOnLoad = false;
    this->grid->setVisibility(brls::Visibility::GONE);
    this->emptyView->setVisibility(brls::Visibility::VISIBLE);
    this->emptyView->setContent(
        CloudEmptyView::Mode::Error, "cloud/files/error_title"_i18n,
        error.empty() ? "cloud/files/error_desc"_i18n : error);
    this->emptyView->setAction("cloud/files/retry"_i18n,
                               [this] { this->refresh(); });
    this->subtitleLabel->setText("");

    if (isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
        if (auto* target = this->emptyView->focusTarget())
            brls::Application::giveFocus(target);
    }
}

void FileListPage::refresh() {
    if (this->mode == Mode::Recent) {
        this->refreshRecent();
        return;
    }
    if (this->mode == Mode::Albums) {
        this->refreshAlbums();
        return;
    }
    // The starred list is local; only a favorited folder currently being
    // browsed goes through the network flow below.
    if (this->mode == Mode::Favorites && !this->favBrowsing) {
        this->refreshFavorites();
        return;
    }
    // A normal reload shows the folder itself, not the previous search hits.
    this->searching = false;
    this->searchKeyword.clear();
    // The trail must follow the provider/path too: switching the active drive
    // from another tab only calls refresh(), which used to leave the old
    // drive's path label on screen.
    this->updateBreadcrumb();
    if (this->uploadButton)
        this->uploadButton->setVisibility(
            this->provider && this->provider->supportsUpload()
                ? brls::Visibility::VISIBLE
                : brls::Visibility::GONE);

    bool loggedIn = this->provider->isLoggedIn();
    this->wasLoggedIn = loggedIn;

    auto* source = (FileListDataSource*)this->dataSource;
    source->files.clear();
    this->page = 0;
    this->total = -1;
    this->lastPageFull = true;

    if (!loggedIn) {
        this->grid->reloadData();
        this->showLoginState();
        return;
    }

    // Invalidate any request still in flight; otherwise its stale guard leaves
    // `loading` stuck at true and the reload never starts.
    this->requestSeq += 1;
    this->loading = false;
    this->showGrid();
    this->grid->reloadData();
    this->subtitleLabel->setText("cloud/files/loading"_i18n);
    this->loadNextPage();
}

void FileListPage::refreshRecent() {
    this->requestSeq += 1;
    this->loading = false;
    this->page = 0;
    this->total = -1;

    auto* source = (RecentTimelineDataSource*)this->dataSource;
    if (!source || !this->grid) return;

    // Videos opened from the browser, tagged with the time they were opened.
    // Records written by older builds have no timestamp; they keep their
    // persisted order (newest first) via a negative rank. Albums and books
    // have their own tabs now, so this wall stays video-only.
    std::vector<RecentTimelineItem> items;
    int64_t unknownRank = 0;
    for (const RecentItem& entry : RecentStore::instance().items()) {
        const DriveFile& file = entry.file;
        if (isSystemJunk(file.name)) continue;
        if (file.mediaKind() != MediaKind::Video) continue;
        RecentTimelineItem item;
        item.file = file;
        item.when = entry.openedAt > 0 ? entry.openedAt : --unknownRank;
        item.key = file.providerId + ":" + file.id;
        items.push_back(std::move(item));
    }

    std::stable_sort(items.begin(), items.end(),
                     [](const RecentTimelineItem& a,
                        const RecentTimelineItem& b) {
                         return a.when > b.when;
                     });
    if (items.size() > kHomeMaxItems) items.resize(kHomeMaxItems);

    // The videos shown here double as the playback queue of a video row.
    std::vector<DriveFile> videos;
    videos.reserve(items.size());
    for (const RecentTimelineItem& item : items) videos.push_back(item.file);

    // Rebuilding the grid throws every cell away and re-focuses it, so skip the
    // reload when the tab is re-entered without any new playback.
    std::string signature;
    for (const RecentTimelineItem& item : items) {
        signature += 'v';
        signature += item.key;
        signature += ':';
        signature += std::to_string(item.when);
        signature += '\n';
    }
    const bool unchanged = signature == source->signature;
    source->signature = signature;
    source->items = std::move(items);
    source->albums.clear();
    source->books.clear();
    source->videos = std::move(videos);

    if (!signature.empty() && unchanged &&
        this->grid->getVisibility() == brls::Visibility::VISIBLE)
        return;

    if (source->items.empty()) {
        this->grid->setVisibility(brls::Visibility::GONE);
        if (!this->emptyView) return;
        this->emptyView->setVisibility(brls::Visibility::VISIBLE);
        this->emptyView->setContent(CloudEmptyView::Mode::Empty,
                                    "cloud/recent/empty_title"_i18n,
                                    "cloud/recent/empty_desc"_i18n);
        this->emptyView->setAction("", nullptr);
        if (isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
            if (auto* target = this->emptyView->focusTarget())
                brls::Application::giveFocus(target);
        }
        return;
    }

    const bool focusWasEmpty = isFocusWithin(
        brls::Application::getCurrentFocus(), this->emptyView);
    if (this->emptyView)
        this->emptyView->setVisibility(brls::Visibility::GONE);
    this->grid->setVisibility(brls::Visibility::VISIBLE);
    this->grid->reloadData();
    if (focusWasEmpty) {
        auto alive = this->alive;
        brls::delay(120, [this, alive] {
            if (!*alive || !this->grid) return;
            if (brls::View* cell = this->grid->getDefaultFocus())
                brls::Application::giveFocus(cell);
        });
    }
    listLog("ui: recent refresh n=" + std::to_string(source->items.size()));
}

void FileListPage::refreshAlbums() {
    auto* source = (AlbumWallDataSource*)this->dataSource;
    if (!source || !this->grid) return;

    std::vector<ListeningAlbum> albums = ListeningStore::instance().albums();

    // ListeningStore already keeps albums newest-first; skip the reload when
    // the tab is re-entered and nothing was played in between.
    std::string signature;
    for (const ListeningAlbum& album : albums) {
        signature += album.key;
        signature += ':';
        signature += std::to_string(album.lastPlayedAt);
        signature += '\n';
    }
    const bool unchanged = signature == source->signature;
    source->signature = signature;
    source->albums = std::move(albums);

    if (!signature.empty() && unchanged &&
        this->grid->getVisibility() == brls::Visibility::VISIBLE)
        return;

    if (source->albums.empty()) {
        this->grid->setVisibility(brls::Visibility::GONE);
        if (!this->emptyView) return;
        this->emptyView->setVisibility(brls::Visibility::VISIBLE);
        this->emptyView->setContent(CloudEmptyView::Mode::Empty,
                                    "cloud/albums/empty_title"_i18n,
                                    "cloud/albums/empty_desc"_i18n);
        this->emptyView->setAction("", nullptr);
        if (isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
            if (auto* target = this->emptyView->focusTarget())
                brls::Application::giveFocus(target);
        }
        return;
    }

    const bool focusWasEmpty = isFocusWithin(
        brls::Application::getCurrentFocus(), this->emptyView);
    if (this->emptyView)
        this->emptyView->setVisibility(brls::Visibility::GONE);
    this->grid->setVisibility(brls::Visibility::VISIBLE);
    this->grid->reloadData();
    if (focusWasEmpty) {
        auto alive = this->alive;
        brls::delay(120, [this, alive] {
            if (!*alive || !this->grid) return;
            if (brls::View* cell = this->grid->getDefaultFocus())
                brls::Application::giveFocus(cell);
        });
    }
    listLog("ui: album wall refresh n=" + std::to_string(source->albums.size()));
}

void FileListPage::refreshFavorites() {
    auto* source = (FileListDataSource*)this->dataSource;
    if (!source || !this->grid) return;

    // FavoritesStore already keeps entries newest-first; skip the reload
    // when the tab is re-entered and nothing was starred in between.
    std::vector<DriveFile> files = FavoritesStore::instance().files();
    std::string signature;
    for (const DriveFile& file : files) {
        signature += file.providerId;
        signature += ':';
        signature += file.id;
        signature += '\n';
    }
    const bool unchanged = signature == source->signature;
    source->signature = signature;
    source->files = std::move(files);

    if (this->breadcrumb)
        this->breadcrumb->setText("cloud/tab/favorites"_i18n);
    if (this->subtitleLabel)
        this->subtitleLabel->setText(
            std::to_string(source->files.size()) + " " +
            "cloud/files/items"_i18n);

    if (!signature.empty() && unchanged &&
        this->grid->getVisibility() == brls::Visibility::VISIBLE)
        return;

    if (source->files.empty()) {
        this->grid->setVisibility(brls::Visibility::GONE);
        if (!this->emptyView) return;
        this->emptyView->setVisibility(brls::Visibility::VISIBLE);
        this->emptyView->setContent(CloudEmptyView::Mode::Empty,
                                    "cloud/favorites/empty_title"_i18n,
                                    "cloud/favorites/empty_desc"_i18n);
        this->emptyView->setAction("", nullptr);
        if (isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
            if (auto* target = this->emptyView->focusTarget())
                brls::Application::giveFocus(target);
        }
        return;
    }

    const bool focusWasEmpty = isFocusWithin(
        brls::Application::getCurrentFocus(), this->emptyView);
    if (this->emptyView)
        this->emptyView->setVisibility(brls::Visibility::GONE);
    this->grid->setVisibility(brls::Visibility::VISIBLE);
    this->grid->reloadData();
    if (focusWasEmpty) {
        auto alive = this->alive;
        brls::delay(120, [this, alive] {
            if (!*alive || !this->grid) return;
            if (brls::View* cell = this->grid->getDefaultFocus())
                brls::Application::giveFocus(cell);
        });
    }
    listLog("ui: favorites refresh n=" + std::to_string(source->files.size()));
}

void FileListPage::applySort() {
    if (this->mode == Mode::Recent) return;
    // The starred list keeps the store's order (newest first).
    if (this->mode == Mode::Favorites && !this->favBrowsing) return;
    auto* source = (FileListDataSource*)this->dataSource;
    if (this->sortMode == SortMode::Time) {
        // RecentStore already keeps its entries newest-first.
        if (this->mode == Mode::Recent) return;
        std::stable_sort(source->files.begin(), source->files.end(),
                         [](const DriveFile& a, const DriveFile& b) {
                             return a.updatedAt > b.updatedAt;
                         });
        return;
    }

    std::stable_sort(source->files.begin(), source->files.end(),
                     [](const DriveFile& a, const DriveFile& b) {
                         std::string left = lowerName(a.name);
                         std::string right = lowerName(b.name);
                         if (left != right) return left < right;
                         return a.updatedAt > b.updatedAt;
                     });
}

void FileListPage::showSortMenu() {
    if (this->mode == Mode::Recent) return;
    // The starred list keeps the store's order (newest first).
    if (this->mode == Mode::Favorites && !this->favBrowsing) return;
    std::vector<std::string> options = {
        "cloud/files/sort_time"_i18n,
        "cloud/files/sort_name"_i18n,
    };
    int selected = this->sortMode == SortMode::Name ? 1 : 0;
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/files/sort"_i18n, options,
        [this](int choice) {
            SortMode next = choice == 1 ? SortMode::Name : SortMode::Time;
            if (next == this->sortMode) return;
            this->sortMode = next;
            this->applySort();
            this->grid->reloadData();
        },
        selected);
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void FileListPage::toggleViewMode() {
    if (this->mode == Mode::Recent) return;
    // The starred list keeps the store's order (newest first).
    if (this->mode == Mode::Favorites && !this->favBrowsing) return;
    this->listMode = !this->listMode;
    if (this->viewToggle)
        this->viewToggle->setText(this->listMode ? kIconViewGrid
                                                 : kIconViewList);
    if (this->grid) {
        // List mode is a single column of wide rows, grid mode is a four
        // column wall of tiles.
        this->grid->spanCount          = this->listMode ? 1 : 4;
        this->grid->estimatedRowHeight =
            this->listMode ? kListRowHeight : kGridRowHeight;
        this->grid->estimatedRowSpace = this->listMode ? 8 : 14;
        this->grid->reloadData();
    }
}

void FileListPage::promptSearch() {
    if (this->mode != Mode::Browse) return;
    brls::Application::getImeManager()->openForText(
        [this, alive = this->alive](std::string keyword) {
            if (!*alive || keyword.empty()) return;
            this->searchKeyword = keyword;
            this->runSearch();
        },
        "cloud/files/search"_i18n, "", 64, this->searchKeyword);
}

void FileListPage::runSearch() {
    if (this->searchKeyword.empty() || !this->provider) return;
    this->searching = true;
    this->requestSeq += 1;
    this->loading = false;
    this->page = 0;
    this->total = -1;

    auto* source = (FileListDataSource*)this->dataSource;
    source->files.clear();
    this->showGrid();
    this->grid->reloadData();
    this->subtitleLabel->setText("cloud/files/searching"_i18n);
    this->updateBreadcrumb();

    const std::string dirId = this->pathStack.back().first;
    const std::string keyword = this->searchKeyword;
    const uint64_t seq = this->requestSeq;
    this->provider->searchFiles(
        dirId, keyword,
        [this, alive = this->alive, dirId, keyword,
         seq](const std::vector<DriveFile>& files, int total,
              const std::string& error) {
            brls::sync([this, alive, dirId, keyword, seq, files, total,
                        error] {
                if (!*alive || seq != this->requestSeq || !this->searching)
                    return;
                if (dirId != this->pathStack.back().first ||
                    keyword != this->searchKeyword)
                    return;
                this->applySearchResults(files, error);
            });
        });
}

void FileListPage::applySearchResults(const std::vector<DriveFile>& files,
                                      const std::string& error) {
    if (!error.empty()) {
        this->searching = false;
        this->searchKeyword.clear();
        this->showErrorState(error);
        this->updateBreadcrumb();
        return;
    }

    auto* source = (FileListDataSource*)this->dataSource;
    source->files.clear();
    for (auto file : files) {
        if (isSystemJunk(file.name)) continue;
        if (this->mode == Mode::Picker && !file.isDir) continue;
        file.parentId = this->pathStack.back().first;
        source->files.push_back(std::move(file));
    }
    this->applySort();
    this->total = (int)source->files.size();
    this->updateBreadcrumb();
    this->updateSubtitle();

    if (source->files.empty()) {
        this->grid->setVisibility(brls::Visibility::GONE);
        this->emptyView->setVisibility(brls::Visibility::VISIBLE);
        this->emptyView->setContent(
            CloudEmptyView::Mode::Empty,
            brls::getStr("cloud/files/search_empty_title", this->searchKeyword),
            "cloud/files/search_empty_desc"_i18n);
        this->emptyView->setAction("cloud/files/search_clear"_i18n,
                                   [this] { this->exitSearch(); });
        if (isFocusWithin(brls::Application::getCurrentFocus(), this->grid)) {
            if (auto* target = this->emptyView->focusTarget())
                brls::Application::giveFocus(target);
        }
        return;
    }

    this->showGrid();
    this->grid->reloadData();
    this->grid->setDefaultCellFocus(0);
    this->grid->setContentOffsetY(0, false);
    // Cells are laid out after the next frame; focusing the grid too early
    // leaves the cursor on the search button.
    auto alive = this->alive;
    brls::delay(150, [this, alive] {
        if (*alive) brls::Application::giveFocus(this->grid);
    });
}

void FileListPage::exitSearch() {
    if (!this->searching && this->searchKeyword.empty()) return;
    this->searching = false;
    this->searchKeyword.clear();
    this->refresh();
}


void FileListPage::loadNextPage() {
    if (this->mode == Mode::Recent || this->mode == Mode::Albums) return;
    // The starred list never pages; a favorited folder being browsed does.
    if (this->mode == Mode::Favorites && !this->favBrowsing) return;
    if (this->loading) return;
    // A short previous page means the folder ended there. Without this the
    // grid would keep asking for the next page on folders whose provider does
    // not report a total, and the empty reply rebuilt the list mid-navigation.
    if (this->page > 0 && !this->lastPageFull) return;
    if (this->total >= 0 &&
        (int)((FileListDataSource*)this->dataSource)->files.size() >=
            this->total)
        return;
    this->loading = true;
    int nextPage = this->page + 1;
    std::string dirId = this->pathStack.back().first;
    uint64_t seq = this->requestSeq;

    this->provider->listFiles(
        dirId, nextPage, kPageSize,
        [this, alive = this->alive, dirId, seq](
            const std::vector<DriveFile>& files, int total,
            const std::string& error) {
            brls::sync([this, alive, dirId, seq, files, total, error] {
                if (!*alive) return;
                // Stale response after navigating away or reloading.
                if (seq != this->requestSeq) return;
                if (dirId != this->pathStack.back().first) return;
                this->loading = false;
                brls::Logger::info("cloud: {} got {} entries, total {}", dirId,
                                   files.size(), total);
                this->applyFiles(files, total, this->page == 0, error);
            });
        });
}

void FileListPage::applyFiles(const std::vector<DriveFile>& files, int total,
                              bool firstPage, const std::string& error) {
    auto* source = (FileListDataSource*)this->dataSource;
    if (!error.empty()) {
        if (firstPage && isAuthError(error)) {
            // Stored credentials expired: offer a direct path back to login.
            this->showErrorState("cloud/login/session_expired"_i18n);
            brls::Dialog* dialog =
                new brls::Dialog("cloud/login/session_expired_desc"_i18n);
            dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
            dialog->addButton("cloud/login/relogin"_i18n, []() {
                brls::Application::pushActivity(new LoginPage());
            });
            dialog->setCancelable(true);
            dialog->open();
            return;
        }
        if (firstPage)
            this->showErrorState(error);
        else
            brls::Application::notify(error);
        return;
    }

    this->page += 1;
    this->total = total;
    this->lastPageFull = (int)files.size() >= kPageSize;
    const size_t before = source->files.size();

    for (auto file : files) {
        if (isSystemJunk(file.name)) continue;
        if (this->mode == Mode::Picker && !file.isDir) continue;
        // Remember where the entry lives: the player looks for subtitles in the
        // same directory, also when playback is started from the recent list.
        file.parentId = this->pathStack.back().first;
        // Drive listings leave the drive empty, and the starred / recent lists
        // replay entries with it. Stamping it here keeps a file opened from a
        // starred SMB folder from being rewritten as the active cloud drive.
        if (file.providerId.empty() && this->provider) {
            file.providerId = this->provider->id();
            file.provider = this->provider->name();
        }
        source->files.push_back(std::move(file));
    }

    this->applySort();

    // An extra page that adds nothing must not rebuild the grid: every reload
    // recycles the cell objects and moves the focus somewhere else while the
    // user is still navigating.
    if (!firstPage && source->files.size() == before) return;

    // Only treat the folder as empty when the server says so: an empty page
    // for a non-empty folder would otherwise flash the empty state illustration
    // for one frame while the directory loads. In picker mode files are
    // filtered out, so a folder holding only files lists nothing at all and
    // would otherwise stay blank with no way to pick it.
    if (source->files.empty() &&
        (this->total == 0 || this->mode == Mode::Picker)) {
        this->showEmptyState();
        return;
    }

    // The folder has entries: the pending empty-state focus handoff is moot.
    this->focusEmptyOnLoad = false;

    // Remember whether focus sat inside the empty state so it can be handed
    // back to the list once the cells exist.
    bool focusWasEmpty = isFocusWithin(brls::Application::getCurrentFocus(),
                                       this->emptyView);
    // The grid is about to throw every cell away; remember whether the user
    // was pointing at an entry so the focus can be put back on that entry.
    bool focusInGrid = isFocusWithin(brls::Application::getCurrentFocus(),
                                     this->grid);
    this->showGrid();
    this->updateSubtitle();

    // The client-side sort can move freshly loaded pages into the middle of
    // the list, so existing cells have to be rebound. Keep the scroll position
    // for pagination to avoid jumping back to the top.
    const float offset = firstPage ? 0.0f : this->grid->getContentOffsetY();
    this->grid->reloadData();

    // Cells are recycled views: without this the focus stayed on a cell object
    // that now shows another entry (or nothing at all), which looked like the
    // selection jumping to the top of the list. Re-anchor it by index.
    if (focusInGrid) {
        brls::View* cell = this->grid->getGridItemByIndex(
            this->grid->getDefaultCellFocus());
        if (!cell) cell = this->grid->getGridItemByIndex(0);
        if (cell && brls::Application::getCurrentFocus() != cell)
            brls::Application::giveFocus(cell);
    }
    // Restore immediately: reloadData() re-selects the default cell and resets
    // the scroll, and the old delayed restore let the list bounce between the
    // two positions while pages were loading.
    this->grid->setContentOffsetY(offset, false);

    if (focusWasEmpty) {
        brls::Application::giveFocus(this->grid);
        // The first layout of a previously hidden grid happens after this
        // callback, so retry once if focus is still on the hidden button.
        auto alive = this->alive;
        brls::delay(150, [this, alive] {
            if (!*alive) return;
            if (isFocusWithin(brls::Application::getCurrentFocus(),
                              this->emptyView))
                brls::Application::giveFocus(this->grid);
        });
    }
}

void FileListPage::enterFolder(const std::string& dirId,
                               const std::string& name) {
    brls::Logger::info("cloud: enter folder '{}' ({})", name, dirId);
    listLog("list: enter '" + name + "' depth=" +
            std::to_string(this->pathStack.size() + 1));
    this->pathStack.emplace_back(dirId, name);
    // A new directory starts at its first entry. The grid otherwise re-selects
    // the cell index that was focused in the folder opened before, which looks
    // like a random selection.
    if (this->grid) {
        this->grid->setDefaultCellFocus(0);
        this->grid->setContentOffsetY(0, false);
    }
    this->focusEmptyOnLoad = true;
    this->updateBreadcrumb();
    this->refresh();
}

bool FileListPage::onBackRequested() { return this->goUp(); }

bool FileListPage::goUp() {
    // B leaves the search results before it leaves the folder.
    if (this->searching) {
        this->exitSearch();
        return true;
    }
    // B inside the favorited folder itself goes back to the starred list,
    // not to the drive's root listing.
    if (this->mode == Mode::Favorites && this->favBrowsing &&
        this->pathStack.size() <= 2) {
        this->favBrowsing = false;
        this->pathStack.clear();
        // The browse flow rewrote the grid with the folder's files; the
        // starred list did not change, so the signature dedup would skip the
        // redraw and leave the folder on screen ("cannot go back").
        auto* source = (FileListDataSource*)this->dataSource;
        if (source) source->signature.clear();
        listLog("list: leave favorited folder");
        this->refresh();
        return true;
    }
    if (this->pathStack.size() <= 1) return false;  // let the activity pop
    listLog("list: go up depth=" + std::to_string(this->pathStack.size()));
    this->pathStack.pop_back();
    if (this->grid) {
        this->grid->setDefaultCellFocus(0);
        this->grid->setContentOffsetY(0, false);
    }
    this->focusEmptyOnLoad = true;
    this->updateBreadcrumb();
    this->refresh();
    return true;
}

void FileListPage::openRecentTimelineItem(size_t index) {
    auto* source = (RecentTimelineDataSource*)this->dataSource;
    if (!source || index >= source->items.size()) return;
    const RecentTimelineItem& item = source->items[index];

    const DriveFile& file = item.file;
    std::shared_ptr<DriveProvider> drive = this->provider;
    if (!file.providerId.empty()) {
        drive = DriveManager::instance().find(file.providerId);
        if (!drive) {
            brls::Application::notify("cloud/recent/provider_missing"_i18n);
            return;
        }
    }
    if (!drive) {
        brls::Application::notify("cloud/recent/provider_missing"_i18n);
        return;
    }

    // The timeline's videos are the queue: playback continues down the list.
    std::vector<DriveFile> playlist;
    size_t start = 0;
    for (const DriveFile& candidate : source->videos) {
        if (!file.providerId.empty() &&
            candidate.providerId != file.providerId)
            continue;
        if (candidate.id == file.id) start = playlist.size();
        playlist.push_back(candidate);
    }
    if (playlist.empty()) {
        playlist.push_back(file);
        start = 0;
    } else {
        const PlaylistOrder order = orderPlaylist(playlist, playlist[start].id);
        start = order.index;
        logPlaylistOrder("file_list", playlist, order.episodes);
    }
    brls::Application::pushActivity(new brls::Activity(
        new PlayerPage(drive, std::move(playlist), start, false)));
    auto current = DriveManager::instance().current();
    if (!current || current->id() != drive->id()) {
        DriveManager::instance().setCurrent(drive->id());
        refreshProviderBadge();
    }
}

void FileListPage::openFavoriteItem(size_t index) {
    auto* source = (FileListDataSource*)this->dataSource;
    if (!source || index >= source->files.size()) return;
    const DriveFile file = source->files[index];

    if (file.isDir) {
        this->enterFavoriteFolder(file);
        return;
    }

    // Starred entries can belong to any drive; open them with the provider
    // they actually came from.
    std::shared_ptr<DriveProvider> drive;
    if (!file.providerId.empty())
        drive = DriveManager::instance().find(file.providerId);
    if (!drive) drive = this->provider;
    if (!drive) {
        brls::Application::notify("cloud/recent/provider_missing"_i18n);
        return;
    }
    // Ids are only unique inside one drive, so the playlist must not mix
    // them. The starred list keeps other drives' entries on screen but never
    // in the queue.
    auto sameDrive = [&file](const DriveFile& candidate) {
        return candidate.providerId == file.providerId;
    };
    // Follow the entry's drive once the player is up, so switching cannot
    // invalidate it.
    auto activateDrive = [this, &drive] {
        auto current = DriveManager::instance().current();
        if (!current || current->id() != drive->id()) {
            DriveManager::instance().setCurrent(drive->id());
            refreshProviderBadge();
        }
    };

    switch (file.mediaKind()) {
        case MediaKind::Video: {
            std::vector<DriveFile> playlist;
            size_t start = 0;
            for (const DriveFile& candidate : source->files) {
                if (candidate.mediaKind() != MediaKind::Video) continue;
                if (!sameDrive(candidate)) continue;
                if (candidate.id == file.id) start = playlist.size();
                playlist.push_back(candidate);
            }
            if (playlist.empty()) {
                playlist.push_back(file);
                start = 0;
            } else {
                const PlaylistOrder order =
                    orderPlaylist(playlist, playlist[start].id);
                start = order.index;
                logPlaylistOrder("file_list", playlist, order.episodes);
            }
            brls::Application::pushActivity(new brls::Activity(
                new PlayerPage(drive, std::move(playlist), start, false)));
            activateDrive();
            break;
        }
        case MediaKind::Audio: {
            std::vector<DriveFile> playlist;
            size_t start = 0;
            for (const DriveFile& candidate : source->files) {
                if (candidate.mediaKind() != MediaKind::Audio) continue;
                if (!sameDrive(candidate)) continue;
                if (candidate.id == file.id) start = playlist.size();
                playlist.push_back(candidate);
            }
            if (playlist.empty()) {
                playlist.push_back(file);
                start = 0;
            }
            brls::Application::pushActivity(new brls::Activity(
                new PlayerPage(drive, std::move(playlist), start, true)));
            activateDrive();
            break;
        }
        case MediaKind::Image: {
            std::vector<DriveFile> images;
            size_t start = 0;
            for (const DriveFile& candidate : source->files) {
                if (candidate.mediaKind() != MediaKind::Image) continue;
                if (!sameDrive(candidate)) continue;
                if (candidate.id == file.id) start = images.size();
                images.push_back(candidate);
            }
            if (images.empty()) {
                images.push_back(file);
                start = 0;
            }
            brls::Application::pushActivity(
                new brls::Activity(new ImageViewer(drive, std::move(images),
                                                   start)));
            activateDrive();
            break;
        }
        default:
            brls::Application::notify("cloud/files/unsupported"_i18n);
            break;
    }
}

void FileListPage::enterFavoriteFolder(const DriveFile& file) {
    // Starred folders can belong to any drive; browse them with the provider
    // they actually came from.
    std::shared_ptr<DriveProvider> drive;
    if (!file.providerId.empty())
        drive = DriveManager::instance().find(file.providerId);
    if (!drive) drive = this->provider;
    if (!drive) {
        brls::Application::notify("cloud/recent/provider_missing"_i18n);
        return;
    }
    this->provider = drive;
    this->providerGeneration = DriveManager::instance().generation();
    this->pathStack.clear();
    this->pathStack.emplace_back(drive->rootId(), "");
    this->favBrowsing = true;
    this->enterFolder(file.id, file.name);
}

void FileListPage::openItem(size_t index) {
    if (this->mode == Mode::Recent) {
        this->openRecentTimelineItem(index);
        return;
    }
    if (this->mode == Mode::Albums) {
        this->openAlbum(index);
        return;
    }
    if (this->mode == Mode::Favorites && !this->favBrowsing) {
        this->openFavoriteItem(index);
        return;
    }
    auto* source = (FileListDataSource*)this->dataSource;
    if (index >= source->files.size()) return;
    const DriveFile& file = source->files[index];

    if (file.isDir) {
        this->enterFolder(file.id, file.name);
        return;
    }
    if (this->mode == Mode::Picker) return;

    MediaKind kind = file.mediaKind();
    if (kind == MediaKind::Video || kind == MediaKind::Audio ||
        kind == MediaKind::Image)
        RecentStore::instance().add(file);

    // Recent entries can belong to another drive than the active one; play
    // them with the provider they actually came from.
    std::shared_ptr<DriveProvider> drive = this->provider;
    if (this->mode == Mode::Recent && !file.providerId.empty()) {
        drive = DriveManager::instance().find(file.providerId);
        if (!drive) {
            brls::Application::notify(
                "cloud/recent/provider_missing"_i18n);
            return;
        }
    }
    // Ids are only unique inside one drive, so the playlist must not mix them.
    auto sameDrive = [this, &file](const DriveFile& candidate) {
        if (this->mode != Mode::Recent) return true;
        return candidate.providerId == file.providerId;
    };
    // Recent entries are played with their own drive; follow that drive once
    // the playlist is built, so switching cannot invalidate it.
    auto activateDrive = [this, &drive] {
        if (this->mode != Mode::Recent) return;
        auto current = DriveManager::instance().current();
        if (current && current->id() == drive->id()) return;
        DriveManager::instance().setCurrent(drive->id());
        refreshProviderBadge();
    };

    switch (kind) {
        case MediaKind::Video: {
            std::vector<DriveFile> playlist;
            size_t start = 0;
            if (this->mode != Mode::Picker) {
                // Queue every video of this directory so the player can
                // continue with the next episode automatically.
                for (const auto& f : source->files) {
                    if (f.mediaKind() != MediaKind::Video) continue;
                    if (!sameDrive(f)) continue;
                    if (f.id == file.id) start = playlist.size();
                    playlist.push_back(f);
                }
            }
            if (playlist.empty()) {
                playlist.push_back(file);
                start = 0;
            } else {
                // Episode order, not the listing order: "S01E10" must not land
                // before "S01E02".
                const PlaylistOrder order =
                    orderPlaylist(playlist, playlist[start].id);
                start = order.index;
                logPlaylistOrder("file_list", playlist, order.episodes);
            }
            brls::Application::pushActivity(new brls::Activity(
                new PlayerPage(drive, std::move(playlist), start, false)));
            activateDrive();
            break;
        }
        case MediaKind::Audio: {
            std::vector<DriveFile> playlist;
            size_t start = 0;
            // The folder name labels the album in "recently played"; the list
            // entries themselves only carry the parent id.
            const std::string& albumName = this->pathStack.back().second;
            if (this->mode != Mode::Picker) {
                for (const auto& f : source->files) {
                    if (f.mediaKind() != MediaKind::Audio) continue;
                    if (!sameDrive(f)) continue;
                    DriveFile entry = f;
                    if (entry.parentName.empty())
                        entry.parentName = albumName;
                    if (f.id == file.id) start = playlist.size();
                    playlist.push_back(std::move(entry));
                }
            }
            if (playlist.empty()) {
                playlist.push_back(file);
                if (playlist.back().parentName.empty())
                    playlist.back().parentName = albumName;
                start = 0;
            }
            brls::Application::pushActivity(new brls::Activity(
                new PlayerPage(drive, std::move(playlist), start, true)));
            activateDrive();
            break;
        }
        case MediaKind::Image: {
            std::vector<DriveFile> images;
            size_t start = 0;
            for (const auto& f : source->files) {
                if (f.mediaKind() != MediaKind::Image) continue;
                if (!sameDrive(f)) continue;
                if (f.id == file.id) start = images.size();
                images.push_back(f);
            }
            brls::Application::pushActivity(new brls::Activity(
                new ImageViewer(drive, std::move(images), start)));
            activateDrive();
            break;
        }
        default:
            brls::Application::notify("cloud/files/unsupported"_i18n);
            break;
    }
}

void FileListPage::openAlbum(size_t index) {
    auto* source = (AlbumWallDataSource*)this->dataSource;
    if (!source || index >= source->albums.size()) return;
    const ListeningAlbum album = source->albums[index];
    if (album.tracks.empty()) {
        brls::Application::notify("cloud/book/listen_missing"_i18n);
        return;
    }
    std::shared_ptr<DriveProvider> provider;
    if (album.providerId == "local")
        provider = std::make_shared<LocalDriveProvider>();
    else
        provider = DriveManager::instance().find(album.providerId);
    if (!provider) {
        brls::Application::notify("cloud/book/listen_missing"_i18n);
        return;
    }
    const size_t start = std::min(album.index, album.tracks.size() - 1);
    brls::Application::pushActivity(
        new brls::Activity(new PlayerPage(provider, album.tracks, start, true)));
}

void FileListPage::showAlbumActions(size_t index) {
    auto* source = (AlbumWallDataSource*)this->dataSource;
    if (!source || index >= source->albums.size()) return;
    const ListeningAlbum album = source->albums[index];

    std::vector<std::string> options = {
        "cloud/book/listen_remove"_i18n,
        "cloud/albums/clear"_i18n,
    };
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        album.name, options,
        [choice](int selected) { *choice = selected; }, 0,
        [this, album, choice](int) {
            if (*choice == 0) {
                ListeningStore::instance().remove(album.key);
                this->refreshAlbums();
                brls::Application::notify("cloud/book/listen_removed"_i18n);
            } else if (*choice == 1) {
                this->confirmClearAlbums();
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void FileListPage::confirmClearAlbums() {
    if (this->mode != Mode::Albums) return;
    if (ListeningStore::instance().albums().empty()) return;

    auto* dialog = new brls::Dialog("cloud/albums/clear_confirm"_i18n);
    dialog->addButton("cloud/files/action/cancel"_i18n, [] {});
    dialog->addButton("cloud/albums/clear"_i18n, [this] {
        ListeningStore::instance().clear();
        this->refreshAlbums();
        brls::Application::notify("cloud/albums/cleared"_i18n);
    });
    dialog->setCancelable(true);
    dialog->open();
}

void FileListPage::noteCellFocus(size_t index) {
    if (this->grid) this->grid->setDefaultCellFocus(index);
}

void FileListPage::showItemActions(size_t index) {
    if (this->mode == Mode::Recent) {
        this->showRecentActions(index);
        return;
    }
    if (this->mode == Mode::Albums) {
        this->showAlbumActions(index);
        return;
    }
    // The starred list itself only offers removing entries.
    if (this->mode == Mode::Favorites && !this->favBrowsing) {
        this->showFavoriteActions(index);
        return;
    }
    if (this->mode != Mode::Browse && this->mode != Mode::Favorites) return;
    auto* source = (FileListDataSource*)this->dataSource;
    if (index >= source->files.size()) return;
    DriveFile file = source->files[index];

    std::vector<std::string> options = {
        "cloud/files/action/rename"_i18n,
        "cloud/files/action/delete"_i18n,
        "cloud/files/action/move"_i18n,
    };
    if (!file.isDir) options.push_back("cloud/download/action"_i18n);
    // Star / unstar sits at the end; its index moves with the download entry.
    const bool starred = FavoritesStore::instance().contains(file);
    options.push_back(starred ? "cloud/files/action/unfavorite"_i18n
                               : "cloud/files/action/favorite"_i18n);
    const int favoriteIndex = (int)options.size() - 1;
    // Dropdown runs the selection callback *before* popping its own activity,
    // so anything opened from it (the delete dialog, the IME) would be popped
    // right after. Defer the action to the dismiss callback, which runs once
    // the dropdown has left the stack.
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        file.name, options,
        [choice](int selected) { *choice = selected; }, 0,
        [this, file, choice, favoriteIndex](int) {
            if (*choice == favoriteIndex) {
                this->toggleFavorite(file);
                return;
            }
            switch (*choice) {
                case 0: this->promptRename(file); break;
                case 1: this->confirmDelete(file); break;
                case 2: this->pickMoveTarget(file); break;
                case 3: this->downloadFile(file); break;
                default: break;
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void FileListPage::showRecentActions(size_t index) {
    auto* source = (RecentTimelineDataSource*)this->dataSource;
    if (!source || index >= source->items.size()) return;
    const RecentTimelineItem item = source->items[index];
    const std::string title = item.file.name;

    std::vector<std::string> options = {"cloud/recent/remove"_i18n,
                                        "cloud/recent/clear"_i18n};
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        title, options, [choice](int selected) { *choice = selected; }, 0,
        // Deferred like the browser menu: the dropdown pops itself before the
        // dialog would open.
        [this, item, choice](int) {
            if (*choice == 0) {
                RecentStore::instance().remove(item.file);
                this->refreshRecent();
                brls::Application::notify("cloud/recent/removed"_i18n);
            } else if (*choice == 1) {
                this->confirmClearRecent();
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void FileListPage::confirmClearRecent() {
    if (this->mode != Mode::Recent) return;
    if (RecentStore::instance().files().empty()) return;

    auto* dialog = new brls::Dialog("cloud/recent/clear_confirm"_i18n);
    dialog->addButton("cloud/files/action/cancel"_i18n, [] {});
    dialog->addButton("cloud/recent/clear"_i18n, [this] {
        RecentStore::instance().clear();
        this->refreshRecent();
        brls::Application::notify("cloud/recent/cleared"_i18n);
    });
    dialog->setCancelable(true);
    dialog->open();
}

void FileListPage::showFavoriteActions(size_t index) {
    auto* source = (FileListDataSource*)this->dataSource;
    if (!source || index >= source->files.size()) return;
    const DriveFile file = source->files[index];

    std::vector<std::string> options = {"cloud/favorites/remove"_i18n,
                                        "cloud/favorites/clear"_i18n};
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        file.name, options, [choice](int selected) { *choice = selected; }, 0,
        // Deferred like the browser menu: the dropdown pops itself before a
        // confirmation dialog would open.
        [this, file, choice](int) {
            if (*choice == 0) {
                FavoritesStore::instance().remove(file);
                this->refreshFavorites();
                brls::Application::notify("cloud/favorites/removed"_i18n);
            } else if (*choice == 1) {
                this->confirmClearFavorites();
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void FileListPage::confirmClearFavorites() {
    if (this->mode != Mode::Favorites) return;
    if (FavoritesStore::instance().files().empty()) return;

    auto* dialog = new brls::Dialog("cloud/favorites/clear_confirm"_i18n);
    dialog->addButton("cloud/files/action/cancel"_i18n, [] {});
    dialog->addButton("cloud/favorites/clear"_i18n, [this] {
        FavoritesStore::instance().clear();
        this->refreshFavorites();
        brls::Application::notify("cloud/favorites/cleared"_i18n);
    });
    dialog->setCancelable(true);
    dialog->open();
}

void FileListPage::toggleFavorite(const DriveFile& file) {
    if (FavoritesStore::instance().contains(file)) {
        FavoritesStore::instance().remove(file);
        brls::Application::notify("cloud/files/action/unfavorited"_i18n);
        // The starred list may be showing behind the browser activity; refresh
        // happens on willAppear anyway, the tab poll handles the visibility.
        return;
    }
    FavoritesStore::instance().add(file);
    brls::Application::notify("cloud/files/action/favorited"_i18n);
}

void FileListPage::promptMakeDir() {
    brls::Application::getImeManager()->openForText(
        [this](std::string name) {
            if (name.empty()) return;
            this->provider->makeDir(
                this->pathStack.back().first, name,
                [this, alive = this->alive, name](const std::string& error) {
                    brls::sync([this, alive, error, name] {
                        if (!*alive) return;
                        if (!error.empty()) {
                            brls::Application::notify(error);
                            return;
                        }
                        this->refresh();
                        // The listing can lag behind the create call, so check
                        // once more and reload if the new folder is missing.
                        auto alive = this->alive;
                        brls::delay(900, [this, alive, name] {
                            if (!*alive) return;
                            auto* source =
                                (FileListDataSource*)this->dataSource;
                            for (const auto& file : source->files) {
                                if (file.isDir && file.name == name) return;
                            }
                            listLog("list: mkdir retry, '" + name +
                                    "' missing from listing");
                            this->refresh();
                        });
                    });
                });
        },
        "cloud/files/mkdir"_i18n, "", 64);
}

void FileListPage::promptUpload() {
    if (!this->provider || !this->provider->supportsUpload()) {
        brls::Application::notify("cloud/upload/unsupported"_i18n);
        return;
    }
    auto* picker = new LocalFilePickerPage(
        [this](const std::vector<std::string>& paths) {
            for (const std::string& path : paths) {
                size_t slash = path.find_last_of('/');
                std::string name =
                    slash == std::string::npos ? path : path.substr(slash + 1);
                if (!name.empty()) this->startUpload(path, name);
            }
        });
    brls::Application::pushActivity(picker);
}

void FileListPage::startUpload(const std::string& localPath,
                               const std::string& name) {
    if (!this->provider || !this->provider->supportsUpload()) {
        brls::Application::notify("cloud/upload/unsupported"_i18n);
        return;
    }
    // Uploads run in the shared transfer manager so the progress keeps going
    // after this page is closed and shows up next to the downloads.
    auto alive = this->alive;
    DownloadManager::instance().upload(
        this->provider, this->pathStack.back().first, localPath, name,
        [alive, this](bool ok) {
            if (!*alive || !ok) return;
            // The new file is part of this folder now.
            this->refresh();
        });
    brls::Application::notify("cloud/upload/queued"_i18n);
}

void FileListPage::pickCurrentDirectory() {
    listLog(std::string("picker: pick dir='") + this->pathStack.back().second +
            "' picked=" + (this->picked ? "1" : "0") + " stack=" +
            std::to_string(brls::Application::getActivitiesStack().size()));
    if (this->picked) return;
    this->picked = true;
    if (this->pickCallback)
        this->pickCallback(this->pathStack.back().first,
                           this->pathStack.back().second);
    brls::Application::popActivity();
}

void FileListPage::promptRename(const DriveFile& file) {
    brls::Application::getImeManager()->openForText(
        [this, file](std::string name) {
            if (name.empty() || name == file.name) return;
            this->provider->rename(
                file.id, name,
                [this, alive = this->alive](const std::string& error) {
                    brls::sync([this, alive, error] {
                        if (!*alive) return;
                        if (!error.empty())
                            brls::Application::notify(error);
                        else
                            this->refresh();
                    });
                });
        },
        "cloud/files/action/rename"_i18n, "", 255, file.name);
}

void FileListPage::confirmDelete(const DriveFile& file) {
    auto* dialog = new brls::Dialog(
        "cloud/files/delete_confirm"_i18n + ": " + file.name);
    dialog->addButton("cloud/files/action/cancel"_i18n, [] {});
    dialog->addButton("cloud/files/action/delete"_i18n, [this, file] {
        this->provider->remove(
            {file.id}, [this, alive = this->alive](const std::string& error) {
                brls::sync([this, alive, error] {
                    if (!*alive) return;
                    if (!error.empty())
                        brls::Application::notify(error);
                    else
                        this->refresh();
                });
            });
    });
    dialog->setCancelable(true);
    dialog->open();
}

void FileListPage::pickMoveTarget(const DriveFile& file) {
    auto* picker = new FileListPage(
        [this, file](const std::string& dirId, const std::string&) {
            this->provider->move(
                {file.id}, dirId,
                [this, alive = this->alive](const std::string& error) {
                    brls::sync([this, alive, error] {
                        if (!*alive) return;
                        if (!error.empty())
                            brls::Application::notify(error);
                        else
                            this->refresh();
                    });
                });
        });
    brls::Application::pushActivity(new brls::Activity(picker));
}

void FileListPage::downloadFile(const DriveFile& file) {
    auto provider = this->provider;
    auto* picker = new LocalDirPage(
        [provider, file](const std::string& directory) {
            DownloadManager::instance().start(provider, file, directory);
            // The picker is popped by the caller right after this; land on the
            // download tab so the queued task is visible straight away.
            focusDownloadsTab();
        });
    brls::Application::pushActivity(picker);
}

}  // namespace cloud
