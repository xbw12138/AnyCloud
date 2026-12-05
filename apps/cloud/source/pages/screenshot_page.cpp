//
// cloud: local screenshot manager (thumbnails, list/grid, batch upload).
//

#include "cloud/pages/screenshot_page.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <stb_image.h>

#ifdef CLOUD_HAS_JPEG
#include <jpeglib.h>
#include <setjmp.h>
#endif

#include "cloud/drive/download_manager.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/pages/file_list_page.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cpr/async.h"
#include "nxkit/config.hpp"
#include "nxkit/paths.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

constexpr size_t kMaxShots = 1000;
/// Rows are built page by page; scrolling near the last one appends the next.
constexpr size_t kPageSize = 40;
constexpr size_t kPagePrefetch = 8;
constexpr int kThumbWidth = 320;
constexpr int kThumbHeight = 180;
constexpr const char* kGridConfigKey = "cloud/screenshot/grid";

// --- Album scanning ---------------------------------------------------------

std::vector<std::string> albumRoots() {
#ifdef __SWITCH__
    // The stock album writes to the SD root; an emuMMC (Atmosphere's virtual
    // system) keeps its own Nintendo folder under emuMMC/<id>/.
    std::vector<std::string> roots;
    roots.push_back("sdmc:/Nintendo/Album");
    if (DIR* handle = opendir("sdmc:/emuMMC")) {
        while (dirent* entry = readdir(handle)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            const std::string album =
                "sdmc:/emuMMC/" + name + "/Nintendo/Album";
            struct stat info;
            if (stat(album.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
                roots.push_back(album);
        }
        closedir(handle);
    }
    return roots;
#else
    const char* home = std::getenv("HOME");
    return {std::string(home && *home ? home : "") + "/Nintendo/Album"};
#endif
}

bool isEmuAlbum(const std::string& path) {
    return path.find("/emuMMC/") != std::string::npos;
}

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

std::string baseName(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string formatSize(uint64_t bytes) {
    char buffer[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.0f KB", (double)bytes / 1024.0);
    else
        snprintf(buffer, sizeof(buffer), "%llu B", (unsigned long long)bytes);
    return buffer;
}

std::string lowerExtension(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) return std::string();
    std::string extension = name.substr(dot + 1);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return extension;
}

/// The console names screenshots after their capture time
/// ("2023120318012200.jpg"); PNGShot uses "20231203_180122.png". Read the
/// stamp from the name instead of the file time.
std::string dateFromName(const std::string& name) {
    std::string stamp;
    for (size_t i = 0; i < name.size() && stamp.size() < 14; i++) {
        const char c = name[i];
        if (std::isdigit((unsigned char)c)) {
            stamp.push_back(c);
            continue;
        }
        // PNGShot separates the date and the time with an underscore.
        if (c == '_' && stamp.size() == 8) continue;
        break;
    }
    if (stamp.size() != 14) return std::string();
    return stamp.substr(0, 4) + "-" + stamp.substr(4, 2) + "-" +
           stamp.substr(6, 2) + " " + stamp.substr(8, 2) + ":" +
           stamp.substr(10, 2);
}

std::string dateFromStat(const struct stat& info) {
    struct tm parts {};
    localtime_r(&info.st_mtime, &parts);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &parts);
    return buffer;
}

void collectShots(const std::string& directory, int depth, bool emu,
                  std::vector<ScreenshotPage::Shot>& shots) {
    if (shots.size() >= kMaxShots) return;
    DIR* handle = opendir(directory.c_str());
    if (!handle) return;
    while (dirent* entry = readdir(handle)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string full = joinPath(directory, name);
        struct stat info;
        if (stat(full.c_str(), &info) != 0) continue;
        if (S_ISDIR(info.st_mode)) {
            // Stock: Album/<year>/<month>/<file>. PNGShot adds
            // Album/PNGs/<year>/<month>/<day>/, hence the deeper bound.
            if (depth < 4) collectShots(full, depth + 1, emu, shots);
            continue;
        }
        if (!S_ISREG(info.st_mode)) continue;
        const std::string extension = lowerExtension(name);
        if (extension != "jpg" && extension != "jpeg" && extension != "png")
            continue;

        ScreenshotPage::Shot shot;
        shot.path = full;
        shot.name = name;
        shot.size = (uint64_t)info.st_size;
        shot.date = dateFromName(name);
        if (shot.date.empty()) shot.date = dateFromStat(info);
        shot.emu = emu;
        shots.push_back(std::move(shot));
        if (shots.size() >= kMaxShots) break;
    }
    closedir(handle);
}

// --- Thumbnails -------------------------------------------------------------

std::string thumbnailDirectory() { return nxkit::dataPath("shot_thumbs/"); }

uint64_t hashText(uint64_t hash, const std::string& text) {
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

/// One cached thumbnail per file, invalidated by size or modification time.
std::string thumbnailPathFor(const ScreenshotPage::Shot& shot) {
    uint64_t hash = 1469598103934665603ULL;
    hash = hashText(hash, shot.path);
    hash = hashText(hash, std::to_string((unsigned long long)shot.size));
    struct stat info {};
    if (stat(shot.path.c_str(), &info) == 0)
        hash = hashText(hash, std::to_string((long long)info.st_mtime));
    char key[24];
    snprintf(key, sizeof(key), "%016llx", (unsigned long long)hash);
    return thumbnailDirectory() + key + ".jpg";
}

bool pathExists(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

bool readWholeFile(const std::string& path, std::vector<uint8_t>* bytes) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size <= 0) {
        fclose(file);
        return false;
    }
    bytes->resize((size_t)size);
    const size_t read = fread(bytes->data(), 1, (size_t)size, file);
    fclose(file);
    return read == (size_t)size;
}

void resizeRgb(const std::vector<uint8_t>& source, int sourceWidth,
               int sourceHeight, std::vector<uint8_t>* target, int width,
               int height) {
    target->assign((size_t)width * height * 3, 0);
    for (int y = 0; y < height; y++) {
        const int y0 = y * sourceHeight / height;
        const int y1 = std::max(y0 + 1, (y + 1) * sourceHeight / height);
        for (int x = 0; x < width; x++) {
            const int x0 = x * sourceWidth / width;
            const int x1 = std::max(x0 + 1, (x + 1) * sourceWidth / width);
            uint32_t red = 0;
            uint32_t green = 0;
            uint32_t blue = 0;
            int count = 0;
            for (int sy = y0; sy < y1; sy++) {
                for (int sx = x0; sx < x1; sx++) {
                    const uint8_t* pixel =
                        &source[((size_t)sy * sourceWidth + sx) * 3];
                    red += pixel[0];
                    green += pixel[1];
                    blue += pixel[2];
                    count++;
                }
            }
            uint8_t* out = &(*target)[((size_t)y * width + x) * 3];
            out[0] = (uint8_t)(red / count);
            out[1] = (uint8_t)(green / count);
            out[2] = (uint8_t)(blue / count);
        }
    }
}

#ifdef CLOUD_HAS_JPEG
struct JpegError {
    jpeg_error_mgr base;
    jmp_buf jump;
};

void jpegFail(j_common_ptr info) {
    longjmp(reinterpret_cast<JpegError*>(info->err)->jump, 1);
}

/// libjpeg can decode at 1/4 scale, which is exactly the thumbnail size for a
/// 1280x720 capture and much faster than decoding the full frame.
bool decodeJpeg(const std::string& path, std::vector<uint8_t>* rgb, int* width,
                int* height) {
    std::vector<uint8_t> bytes;
    if (!readWholeFile(path, &bytes)) return false;

    jpeg_decompress_struct info {};
    JpegError error {};
    info.err = jpeg_std_error(&error.base);
    error.base.error_exit = jpegFail;
    if (setjmp(error.jump)) {
        jpeg_destroy_decompress(&info);
        return false;
    }

    jpeg_create_decompress(&info);
    jpeg_mem_src(&info, bytes.data(), (unsigned long)bytes.size());
    jpeg_read_header(&info, TRUE);
    info.out_color_space = JCS_RGB;
    info.scale_num = 1;
    info.scale_denom = info.image_width > 640 ? 4
                       : (info.image_width > 320 ? 2 : 1);
    jpeg_start_decompress(&info);

    const int outWidth = (int)info.output_width;
    const int outHeight = (int)info.output_height;
    rgb->assign((size_t)outWidth * outHeight * 3, 0);
    std::vector<uint8_t> row((size_t)outWidth * info.output_components);
    while (info.output_scanline < info.output_height) {
        const int line = (int)info.output_scanline;
        JSAMPROW target = row.data();
        jpeg_read_scanlines(&info, &target, 1);
        std::copy(row.begin(), row.begin() + outWidth * 3,
                  rgb->begin() + (size_t)line * outWidth * 3);
    }
    jpeg_finish_decompress(&info);
    jpeg_destroy_decompress(&info);
    *width = outWidth;
    *height = outHeight;
    return true;
}

bool writeJpegThumbnail(const std::string& path, int width, int height,
                        const std::vector<uint8_t>& rgb) {
    jpeg_compress_struct info {};
    JpegError error {};
    info.err = jpeg_std_error(&error.base);
    error.base.error_exit = jpegFail;
    unsigned char* buffer = nullptr;
    unsigned long size = 0;
    if (setjmp(error.jump)) {
        jpeg_destroy_compress(&info);
        free(buffer);
        return false;
    }

    jpeg_create_compress(&info);
    jpeg_mem_dest(&info, &buffer, &size);
    info.image_width = width;
    info.image_height = height;
    info.input_components = 3;
    info.in_color_space = JCS_RGB;
    jpeg_set_defaults(&info);
    jpeg_set_quality(&info, 80, TRUE);
    jpeg_start_compress(&info, TRUE);
    while (info.next_scanline < info.image_height) {
        JSAMPROW row =
            const_cast<JSAMPROW>(&rgb[(size_t)info.next_scanline * width * 3]);
        jpeg_write_scanlines(&info, &row, 1);
    }
    jpeg_finish_compress(&info);
    jpeg_destroy_compress(&info);
    if (!buffer || size == 0) {
        free(buffer);
        return false;
    }

    // Write through a temporary file so a killed process never leaves a
    // half-written thumbnail behind.
    const std::string temporary = path + ".tmp";
    FILE* file = fopen(temporary.c_str(), "wb");
    bool ok = file != nullptr;
    if (file) {
        ok = fwrite(buffer, 1, size, file) == size;
        fclose(file);
    }
    free(buffer);
    if (!ok) {
        unlink(temporary.c_str());
        return false;
    }
    return rename(temporary.c_str(), path.c_str()) == 0;
}
#endif

bool decodeImage(const std::string& path, std::vector<uint8_t>* rgb, int* width,
                 int* height) {
    const std::string extension = lowerExtension(path);
    if (extension == "jpg" || extension == "jpeg") {
#ifdef CLOUD_HAS_JPEG
        return decodeJpeg(path, rgb, width, height);
#endif
    }

    int channels = 0;
    stbi_uc* pixels = stbi_load(path.c_str(), width, height, &channels, 3);
    if (!pixels) return false;
    rgb->assign(pixels, pixels + (size_t)(*width) * (*height) * 3);
    stbi_image_free(pixels);
    return true;
}

bool generateThumbnail(const std::string& source, const std::string& target) {
#ifndef CLOUD_HAS_JPEG
    // Without libjpeg there is no encoder; leave the row on its placeholder.
    (void)source;
    (void)target;
    return false;
#else
    std::vector<uint8_t> rgb;
    int width = 0;
    int height = 0;
    if (!decodeImage(source, &rgb, &width, &height)) return false;
    if (width <= 0 || height <= 0) return false;

    const double scale = std::min((double)kThumbWidth / width,
                                  (double)kThumbHeight / height);
    const int targetWidth = std::max(1, (int)(width * scale));
    const int targetHeight = std::max(1, (int)(height * scale));
    if (targetWidth != width || targetHeight != height) {
        std::vector<uint8_t> scaled;
        resizeRgb(rgb, width, height, &scaled, targetWidth, targetHeight);
        rgb.swap(scaled);
    }
    nxkit::ensureDirectory(thumbnailDirectory());
    return writeJpegThumbnail(target, targetWidth, targetHeight, rgb);
#endif
}

/// popActivity() unwinds asynchronously; pushing or opening anything while the
/// page below is still fading out tears the activity stack apart. Wait for it
/// to settle first, with a bound so the wait cannot spin forever.
void whenStackSettled(size_t expected, std::function<void()> action,
                      int tries = 0) {
    brls::sync([expected, action, tries] {
        const size_t size = brls::Application::getActivitiesStack().size();
        if (size <= expected || tries >= 180) {
            action();
            return;
        }
        whenStackSettled(expected, action, tries + 1);
    });
}

// --- Widgets ----------------------------------------------------------------

/// Tick mark drawn with NanoVG: the bundled font has no check glyph.
class ShotMark : public brls::View {
public:
    explicit ShotMark(bool small) : small(small) {}

    void setChecked(bool on) { this->checked = on; }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        brls::Theme theme = brls::Application::getTheme();
        NVGcolor accent = theme["brls/accent"];
        NVGcolor muted = theme["cloud/text_secondary"];
        const float s = std::min(width, height);
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
        const float radius = this->small ? 0.42f * s : 0.34f * s;

        if (this->checked) {
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, radius);
            nvgFillColor(vg, accent);
            nvgFill(vg);

            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 0.17f * s, cy + 0.01f * s);
            nvgLineTo(vg, cx - 0.04f * s, cy + 0.14f * s);
            nvgLineTo(vg, cx + 0.19f * s, cy - 0.15f * s);
            nvgStrokeWidth(vg, 0.09f * s);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 1));
            nvgStroke(vg);
        } else {
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, radius);
            nvgStrokeWidth(vg, 0.06f * s);
            nvgStrokeColor(vg, muted);
            nvgStroke(vg);
        }
    }

private:
    bool small;
    bool checked = false;
};

/// "正版" for the stock album, "虚拟" for an emuMMC album, so the two album
/// trees that the list merges stay distinguishable.
brls::Box* makeSystemTag(bool emu) {
    brls::Box* tag = new brls::Box(brls::Axis::ROW);
    tag->setAlignItems(brls::AlignItems::CENTER);
    tag->setJustifyContent(brls::JustifyContent::CENTER);
    tag->setPadding(1, 7, 1, 7);
    tag->setHeight(18);
    tag->setCornerRadius(9);
    tag->setFocusable(false);
    tag->setShrink(0);
    const NVGcolor color =
        emu ? nvgRGB(226, 160, 54) : nvgRGB(78, 146, 219);
    tag->setBackgroundColor(nvgRGBAf(color.r, color.g, color.b, 0.18f));

    brls::Label* label = new brls::Label();
    label->setText(emu ? "cloud/screenshot/system_emu"_i18n
                       : "cloud/screenshot/system_stock"_i18n);
    label->setFontSize(11);
    label->setTextColor(color);
    label->setFocusable(false);
    tag->addView(label);
    return tag;
}

}  // namespace

/// Common surface of the list row and the grid cell, so the page can drive
/// selection and thumbnail updates without knowing the current view mode.
class ShotItem {
public:
    virtual ~ShotItem() = default;
    virtual void setSelected(bool on) = 0;
    virtual void setThumbnail(const std::string& path) = 0;
    virtual const std::string& path() const = 0;
    virtual brls::View* view() = 0;
};

class ScreenshotListRow : public brls::Box, public ShotItem {
public:
    ScreenshotListRow(size_t index, const ScreenshotPage::Shot& shot,
                      const std::string& thumbnail, bool selected,
                      std::function<void(size_t)> onToggle,
                      std::function<void(size_t)> onPreview,
                      std::function<void(size_t)> onFocus)
        : index(index),
          onToggle(std::move(onToggle)),
          onPreview(std::move(onPreview)),
          onFocus(std::move(onFocus)),
          shotPath(shot.path) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(78);
        this->setPadding(0, 16, 0, 16);
        this->setMarginBottom(8);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        this->image = new brls::Image();
        this->image->setDimensions(104, 58);
        this->image->setMarginRight(14);
        this->image->setCornerRadius(8);
        this->image->setScalingType(brls::ImageScalingType::FILL);
        this->image->setBackgroundColor(theme["cloud/surface_alt"]);
        this->addView(this->image);

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
        text->setJustifyContent(brls::JustifyContent::CENTER);

        brls::Box* titleRow = new brls::Box(brls::Axis::ROW);
        titleRow->setAlignItems(brls::AlignItems::CENTER);

        brls::Label* title = new brls::Label();
        title->setText(shot.date);
        title->setFontSize(17);
        title->setTextColor(theme["cloud/text"]);
        title->setHeight(22);
        title->setSingleLine(true);
        titleRow->addView(title);

        brls::Box* tag = makeSystemTag(shot.emu);
        tag->setMarginLeft(8);
        titleRow->addView(tag);
        text->addView(titleRow);

        brls::Label* detail = new brls::Label();
        detail->setText(formatSize(shot.size) + "  ·  " + shot.name);
        detail->setFontSize(13);
        detail->setTextColor(theme["cloud/text_secondary"]);
        detail->setHeight(17);
        detail->setMarginTop(4);
        detail->setSingleLine(true);
        text->addView(detail);
        this->addView(text);

        this->mark = new ShotMark(false);
        this->mark->setDimensions(22, 24);
        this->addView(this->mark);
        this->setSelected(selected);

        if (!thumbnail.empty()) this->image->setImageFromFile(thumbnail);

        this->registerAction(
            "cloud/screenshot/select"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onToggle) this->onToggle(this->index);
                return true;
            });
        this->registerAction(
            "cloud/screenshot/preview"_i18n, brls::BUTTON_Y,
            [this](brls::View*) {
                if (this->onPreview) this->onPreview(this->index);
                return true;
            });
        this->refreshStyle();
    }

    void setSelected(bool on) override {
        if (this->mark) this->mark->setChecked(on);
    }

    void setThumbnail(const std::string& path) override {
        if (path.empty() || !this->image) return;
        this->image->setImageFromFile(path);
    }

    const std::string& path() const override { return this->shotPath; }

    brls::View* view() override { return this; }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
        // Reaching the bottom of the loaded page appends the next one.
        if (this->onFocus) this->onFocus(this->index);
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

    size_t index;
    std::function<void(size_t)> onToggle;
    std::function<void(size_t)> onPreview;
    std::function<void(size_t)> onFocus;
    std::string shotPath;
    brls::Image* image = nullptr;
    ShotMark* mark = nullptr;
};

class ScreenshotCell : public brls::Box, public ShotItem {
public:
    ScreenshotCell(size_t index, const ScreenshotPage::Shot& shot,
                   const std::string& thumbnail, bool selected,
                   std::function<void(size_t)> onToggle,
                   std::function<void(size_t)> onPreview,
                   std::function<void(size_t)> onFocus)
        : index(index),
          onToggle(std::move(onToggle)),
          onPreview(std::move(onPreview)),
          onFocus(std::move(onFocus)),
          shotPath(shot.path) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::COLUMN);
        this->setHeight(196);
        this->setPadding(8, 8, 8, 8);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        this->image = new brls::Image();
        this->image->setWidthPercentage(100);
        this->image->setHeight(146);
        this->image->setCornerRadius(10);
        this->image->setScalingType(brls::ImageScalingType::FILL);
        this->image->setBackgroundColor(theme["cloud/surface_alt"]);
        this->addView(this->image);

        brls::Box* caption = new brls::Box(brls::Axis::ROW);
        caption->setAlignItems(brls::AlignItems::CENTER);
        caption->setMarginTop(8);

        brls::Label* date = new brls::Label();
        // The year is the same for almost everything; keep the cell compact.
        date->setText(shot.date.size() > 4 ? shot.date.substr(5) : shot.date);
        date->setFontSize(14);
        date->setTextColor(theme["cloud/text"]);
        date->setHeight(20);
        date->setSingleLine(true);
        date->setGrow(1);
        caption->addView(date);

        brls::Box* tag = makeSystemTag(shot.emu);
        tag->setMarginRight(6);
        caption->addView(tag);

        this->mark = new ShotMark(true);
        this->mark->setDimensions(18, 18);
        caption->addView(this->mark);
        this->addView(caption);

        this->setSelected(selected);
        if (!thumbnail.empty()) this->image->setImageFromFile(thumbnail);

        this->registerAction(
            "cloud/screenshot/select"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onToggle) this->onToggle(this->index);
                return true;
            });
        this->registerAction(
            "cloud/screenshot/preview"_i18n, brls::BUTTON_Y,
            [this](brls::View*) {
                if (this->onPreview) this->onPreview(this->index);
                return true;
            });
        this->refreshStyle();
    }

    void setSelected(bool on) override {
        if (this->mark) this->mark->setChecked(on);
    }

    void setThumbnail(const std::string& path) override {
        if (path.empty() || !this->image) return;
        this->image->setImageFromFile(path);
    }

    const std::string& path() const override { return this->shotPath; }

    brls::View* view() override { return this; }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
        // Reaching the bottom of the loaded page appends the next one.
        if (this->onFocus) this->onFocus(this->index);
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

    size_t index;
    std::function<void(size_t)> onToggle;
    std::function<void(size_t)> onPreview;
    std::function<void(size_t)> onFocus;
    std::string shotPath;
    brls::Image* image = nullptr;
    ShotMark* mark = nullptr;
};

ScreenshotPage::~ScreenshotPage() {
    this->alive->store(false);
}

brls::View* ScreenshotPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();
    this->gridMode =
        nxkit::Config::instance().getBool(kGridConfigKey, false);

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(24, 48, 20, 48);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::CENTER);
    header->setMarginBottom(12);

    brls::Label* title = new brls::Label();
    title->setText("cloud/screenshot/title"_i18n);
    title->setFontSize(26);
    title->setTextColor(theme["cloud/text"]);
    header->addView(title);

    this->countLabel = new brls::Label();
    this->countLabel->setFontSize(14);
    this->countLabel->setTextColor(theme["cloud/text_secondary"]);
    this->countLabel->setGrow(1);
    this->countLabel->setMarginLeft(16);
    this->countLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    header->addView(this->countLabel);
    root->addView(header);

    brls::ScrollingFrame* scroll = new brls::ScrollingFrame();
    scroll->setGrow(1);
    this->scrollFrame = scroll;
    this->listBox = new brls::Box(brls::Axis::COLUMN);
    this->listBox->setGrow(1);
    scroll->setContentView(this->listBox);
    root->addView(scroll);

    brls::Box* bar = new brls::Box(brls::Axis::ROW);
    bar->setAlignItems(brls::AlignItems::CENTER);
    bar->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    bar->setPadding(10, 16, 10, 16);
    bar->setMarginTop(10);
    bar->setCornerRadius(12);
    bar->setBackgroundColor(theme["cloud/surface"]);

    this->summaryLabel = new brls::Label();
    this->summaryLabel->setFontSize(15);
    this->summaryLabel->setTextColor(theme["cloud/text"]);
    bar->addView(this->summaryLabel);

    brls::Label* hint = new brls::Label();
    hint->setText("X  " + brls::getStr("cloud/screenshot/upload") + "    Y  " +
                  brls::getStr("cloud/screenshot/preview") + "    +  " +
                  brls::getStr("cloud/screenshot/toggle_view"));
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    bar->addView(hint);
    root->addView(bar);

    // Bottom-centred toast: it floats over the list, never takes the focus and
    // hides itself, so a finished action cannot leave the stick driving rows.
    brls::Box* toastHost = new brls::Box(brls::Axis::ROW);
    toastHost->setPositionType(brls::PositionType::ABSOLUTE);
    toastHost->setPositionBottom(70);
    toastHost->setWidthPercentage(100);
    toastHost->setJustifyContent(brls::JustifyContent::CENTER);
    toastHost->setFocusable(false);
    toastHost->setVisibility(brls::Visibility::GONE);

    brls::Box* toast = new brls::Box(brls::Axis::ROW);
    toast->setAlignItems(brls::AlignItems::CENTER);
    toast->setPadding(12, 22, 12, 22);
    toast->setCornerRadius(19);
    toast->setBackgroundColor(nvgRGBA(0, 0, 0, 190));
    toast->setFocusable(false);

    this->toastLabel = new brls::Label();
    this->toastLabel->setFontSize(14);
    this->toastLabel->setTextColor(nvgRGB(255, 255, 255));
    toast->addView(this->toastLabel);

    toastHost->addView(toast);
    this->toastHost = toastHost;
    root->addView(toastHost);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });
    root->registerAction(
        "cloud/screenshot/upload"_i18n, brls::BUTTON_X,
        [this](brls::View*) {
            this->uploadSelected();
            return true;
        });
    root->registerAction(
        "cloud/screenshot/toggle_view"_i18n, brls::BUTTON_START,
        [this](brls::View*) {
            this->toggleViewMode();
            return true;
        });

    this->load();
    attachNowPlayingOverlay(root);
    return root;
}

void ScreenshotPage::load() {
    this->shots.clear();
    for (const std::string& root : albumRoots()) {
        if (this->shots.size() >= kMaxShots) break;
        collectShots(root, 0, isEmuAlbum(root), this->shots);
    }
    std::sort(this->shots.begin(), this->shots.end(),
              [](const Shot& a, const Shot& b) {
                  if (a.date != b.date) return a.date > b.date;
                  return a.path > b.path;
              });
    this->selected.assign(this->shots.size(), false);

    this->rebuild();
}

void ScreenshotPage::rebuild() {
    brls::Theme theme = brls::Application::getTheme();

    // The rows are about to be freed; hand the focus back first so no box
    // keeps a pointer to a deleted child.
    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();
    this->rows.clear();
    this->pendingThumbnails.clear();
    this->visibleCount = 0;

    brls::View* firstFocus = nullptr;
    if (this->shots.empty()) {
        brls::Label* empty = new brls::Label();
        empty->setText("cloud/screenshot/empty"_i18n);
        empty->setFontSize(16);
        empty->setTextColor(theme["cloud/text_secondary"]);
        empty->setMarginTop(12);
        empty->setMarginLeft(4);
        empty->setFocusable(true);
        empty->setHideHighlight(true);
        empty->setWidthPercentage(100);
        this->listBox->addView(empty);
        firstFocus = empty;
    } else {
        firstFocus = this->addRows(0, std::min(kPageSize, this->shots.size()));
        this->queueThumbnails(0, this->visibleCount);
    }

    if (this->countLabel)
        this->countLabel->setText(brls::getStr(
            "cloud/screenshot/count", (int)this->shots.size(),
            brls::getStr(this->gridMode ? "cloud/screenshot/grid"
                                        : "cloud/screenshot/list")));
    this->updateSummary();

    if (this->scrollFrame) {
        this->scrollFrame->setContentOffsetY(0, false);
        this->scrollFrame->invalidate();
    }
    if (firstFocus) brls::Application::giveFocus(firstFocus);
}

brls::View* ScreenshotPage::addRows(size_t from, size_t to) {
    if (to > this->shots.size()) to = this->shots.size();
    brls::View* firstFocus = nullptr;

    auto thumbnailFor = [](const Shot& shot) {
        const std::string path = thumbnailPathFor(shot);
        return pathExists(path) ? path : std::string();
    };

    if (this->gridMode) {
        constexpr size_t kColumns = 4;
        brls::Box* line = nullptr;
        for (size_t i = from; i < to; i++) {
            if ((i - from) % kColumns == 0) {
                line = new brls::Box(brls::Axis::ROW);
                line->setWidthPercentage(100);
                line->setMarginBottom(10);
                this->listBox->addView(line);
            }
            const Shot& shot = this->shots[i];
            ScreenshotCell* cell = new ScreenshotCell(
                i, shot, thumbnailFor(shot), (bool)this->selected[i],
                [this](size_t index) { this->toggleSelected(index); },
                [this](size_t index) { this->preview(index); },
                [this](size_t index) { this->maybeGrow(index); });
            cell->setGrow(1);
            cell->setMargins(0, 5, 0, 5);
            line->addView(cell);
            this->rows.push_back(cell);
            if (!firstFocus) firstFocus = cell;
        }
        // Keep the last line left-aligned instead of stretching its cells.
        // Pages are multiples of four, so only the final page can be partial.
        const size_t remainder = (to - from) % kColumns;
        if (line && remainder != 0 && to == this->shots.size()) {
            for (size_t i = remainder; i < kColumns; i++) {
                brls::Box* filler = new brls::Box();
                filler->setGrow(1);
                filler->setMargins(0, 5, 0, 5);
                line->addView(filler);
            }
        }
    } else {
        for (size_t i = from; i < to; i++) {
            const Shot& shot = this->shots[i];
            ScreenshotListRow* row = new ScreenshotListRow(
                i, shot, thumbnailFor(shot), (bool)this->selected[i],
                [this](size_t index) { this->toggleSelected(index); },
                [this](size_t index) { this->preview(index); },
                [this](size_t index) { this->maybeGrow(index); });
            this->listBox->addView(row);
            this->rows.push_back(row);
            if (!firstFocus) firstFocus = row;
        }
    }

    this->visibleCount = to;
    if (this->scrollFrame) this->scrollFrame->invalidate();
    return firstFocus;
}

void ScreenshotPage::appendPage() {
    const size_t from = this->visibleCount;
    if (from >= this->shots.size()) return;
    const size_t to = std::min(from + kPageSize, this->shots.size());
    this->addRows(from, to);
    this->queueThumbnails(from, to);
}

void ScreenshotPage::maybeGrow(size_t index) {
    if (this->visibleCount >= this->shots.size()) return;
    if (index + kPagePrefetch < this->visibleCount) return;
    this->appendPage();
}

void ScreenshotPage::queueThumbnails(size_t from, size_t to) {
    for (size_t i = from; i < to && i < this->shots.size(); i++) {
        if (pathExists(thumbnailPathFor(this->shots[i]))) continue;
        this->pendingThumbnails.push_back(i);
    }
    this->startThumbnailWorker();
}

void ScreenshotPage::toggleSelected(size_t index) {
    if (index >= this->selected.size()) return;
    this->selected[index] = !this->selected[index];
    if (index < this->rows.size())
        this->rows[index]->setSelected(this->selected[index]);
    this->updateSummary();
}

void ScreenshotPage::updateSummary() {
    if (!this->summaryLabel) return;
    int count = 0;
    uint64_t bytes = 0;
    for (size_t i = 0; i < this->selected.size(); i++) {
        if (!this->selected[i]) continue;
        count++;
        bytes += this->shots[i].size;
    }
    this->summaryLabel->setText(brls::getStr(
        "cloud/screenshot/selected", count, formatSize(bytes)));
}

void ScreenshotPage::toggleViewMode() {
    this->gridMode = !this->gridMode;
    auto& config = nxkit::Config::instance();
    config.setBool(kGridConfigKey, this->gridMode);
    config.save();
    this->rebuild();
}

void ScreenshotPage::startThumbnailWorker() {
    if (this->thumbnailWorker || this->pendingThumbnails.empty()) return;
    this->thumbnailWorker = true;

    // Only the pages that are actually on screen get a thumbnail, so opening a
    // large album does not decode hundreds of files the user never scrolls to.
    std::vector<std::pair<std::string, std::string>> jobs;
    for (size_t index : this->pendingThumbnails) {
        if (index >= this->shots.size()) continue;
        jobs.emplace_back(this->shots[index].path,
                          thumbnailPathFor(this->shots[index]));
    }
    this->pendingThumbnails.clear();

    if (jobs.empty()) {
        this->thumbnailWorker = false;
        return;
    }

    auto keepAlive = this->alive;
    cpr::async([this, keepAlive, jobs] {
        for (const auto& job : jobs) {
            if (!keepAlive->load()) return;
            if (!generateThumbnail(job.first, job.second)) continue;
            brls::sync([this, keepAlive, source = job.first,
                        thumbnail = job.second] {
                if (!keepAlive->load()) return;
                this->applyThumbnail(source, thumbnail);
            });
        }
        brls::sync([this, keepAlive] {
            if (!keepAlive->load()) return;
            this->thumbnailWorker = false;
            // A page may have been appended while the worker was busy.
            this->startThumbnailWorker();
        });
    });
}

void ScreenshotPage::applyThumbnail(const std::string& shotPath,
                                    const std::string& thumbnailPath) {
    for (ShotItem* row : this->rows) {
        if (row && row->path() == shotPath) {
            row->setThumbnail(thumbnailPath);
            return;
        }
    }
}

void ScreenshotPage::showToast(const std::string& message) {
    if (!this->toastHost || !this->toastLabel) return;
    this->toastLabel->setText(message);
    this->toastHost->setVisibility(brls::Visibility::VISIBLE);

    // A newer toast must not be hidden by an older timer, so each call bumps
    // the token and only the matching timer hides the bar.
    const int token = ++this->toastToken;
    auto alive = this->alive;
    brls::delay(2800, [this, alive, token] {
        if (!alive->load() || token != this->toastToken) return;
        if (this->toastHost)
            this->toastHost->setVisibility(brls::Visibility::GONE);
    });
}

void ScreenshotPage::uploadSelected() {
    std::vector<std::string> paths;
    for (size_t i = 0; i < this->selected.size(); i++)
        if (this->selected[i]) paths.push_back(this->shots[i].path);
    if (paths.empty()) {
        showToast("cloud/screenshot/none_selected"_i18n);
        return;
    }

    auto provider = DriveManager::instance().current();
    if (!provider || !provider->supportsUpload()) {
        showToast("cloud/upload/unsupported"_i18n);
        return;
    }

    // Pick the drive folder first; the uploads only start once it is known.
    const size_t base = brls::Application::getActivitiesStack().size();
    // borealis re-applies whatever was focused before the push, but that entry
    // can be stale after the picker pops: the focus then lands on the content
    // view and the stick goes dead. The focused row index is restored here.
    brls::View* focusBefore = brls::Application::getCurrentFocus();
    int focusRow = -1;
    for (size_t i = 0; i < this->rows.size(); i++) {
        if (this->rows[i]->view() == focusBefore) {
            focusRow = (int)i;
            break;
        }
    }
    auto keepAlive = this->alive;
    brls::Application::pushActivity(new brls::Activity(new FileListPage(
        [this, keepAlive, provider, paths, base,
         focusRow](const std::string& dirId, const std::string& dirName) {
            // The picker pops itself after this callback, so the upload may
            // only start once that pop has finished.
            whenStackSettled(base, [this, keepAlive, provider, dirId, dirName,
                                    paths, focusRow] {
                if (!keepAlive->load()) return;
                for (const std::string& path : paths)
                    DownloadManager::instance().upload(provider, dirId, path,
                                                       baseName(path));

                std::fill(this->selected.begin(), this->selected.end(), false);
                for (ShotItem* row : this->rows) row->setSelected(false);
                this->updateSummary();

                this->restoreFocus(focusRow);
                showToast(brls::getStr(
                    "cloud/screenshot/queued", (int)paths.size(),
                    dirName.empty() ? brls::getStr("cloud/files/root")
                                    : dirName));
            });
        })));
}

void ScreenshotPage::restoreFocus(int rowIndex) {
    // Rows can be rebuilt while the picker is open, so the target is stored as
    // an index instead of a view pointer.
    if (rowIndex >= 0 && (size_t)rowIndex < this->rows.size()) {
        brls::Application::giveFocus(this->rows[rowIndex]->view());
        return;
    }
    if (!this->rows.empty()) {
        brls::Application::giveFocus(this->rows.front()->view());
        return;
    }
    if (this->scrollFrame) brls::Application::giveFocus(this->scrollFrame);
}

void ScreenshotPage::preview(size_t index) {
    if (index >= this->shots.size()) return;
    const std::vector<Shot> shots = this->shots;

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setFocusable(true);
    root->setHideHighlight(true);
    root->setBackgroundColor(nvgRGBA(0, 0, 0, 255));

    brls::Image* image = new brls::Image();
    image->setGrow(1);
    image->setScalingType(brls::ImageScalingType::FIT);
    root->addView(image);

    brls::Label* caption = new brls::Label();
    caption->setFontSize(16);
    caption->setMargins(12, 16, 12, 16);
    caption->setTextColor(nvgRGB(235, 235, 235));
    root->addView(caption);

    auto current = std::make_shared<size_t>(index);
    auto show = [image, caption, shots, current] {
        const Shot& shot = shots[*current];
        image->setImageFromFile(shot.path);
        caption->setText(shot.date + "  ·  " + shot.name);
    };

    root->registerAction(
        "cloud/image/prev"_i18n, brls::BUTTON_LB,
        [current, show, shots](brls::View*) {
            *current = (*current + shots.size() - 1) % shots.size();
            show();
            return true;
        });
    root->registerAction(
        "cloud/image/next"_i18n, brls::BUTTON_RB,
        [current, show, shots](brls::View*) {
            *current = (*current + 1) % shots.size();
            show();
            return true;
        });
    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });
    show();

    brls::Application::pushActivity(new brls::Activity(root));
}

}  // namespace cloud
