//
// cloud: local file picker used by the upload action.
//

#include "cloud/pages/local_file_picker.hpp"

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/partial_download.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

constexpr int kMaxEntries = 600;

std::string defaultRoot() {
#ifdef __SWITCH__
    return "sdmc:/";
#else
    const char* home = std::getenv("HOME");
    return home && *home ? std::string(home) : std::string("/");
#endif
}

std::string normalize(const std::string& path) {
    if (path.empty()) return defaultRoot();
    std::string result = path;
    while (result.size() > 1 && result.back() == '/') result.pop_back();
#ifdef __SWITCH__
    if (result == "sdmc:") result = "sdmc:/";
#endif
    return result;
}

bool isRoot(const std::string& path) {
#ifdef __SWITCH__
    return path == "sdmc:" || path == "sdmc:/";
#else
    return path == "/";
#endif
}

std::string parentOf(const std::string& path) {
    if (isRoot(path)) return path;
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return defaultRoot();
    if (slash == 0) return "/";
#ifdef __SWITCH__
    if (path.compare(0, 6, "sdmc:/") == 0 && slash == 5) return "sdmc:/";
#endif
    return path.substr(0, slash);
}

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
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
        snprintf(buffer, sizeof(buffer), "%.1f KB", (double)bytes / 1024.0);
    else
        snprintf(buffer, sizeof(buffer), "%llu B",
                 (unsigned long long)bytes);
    return buffer;
}

/// Folder / document glyph drawn with NanoVG so the list does not depend on
/// an icon font.
class EntryGlyph : public brls::View {
public:
    explicit EntryGlyph(bool directory) : directory(directory) {}

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        NVGcolor color = brls::Application::getTheme()["brls/accent"];
        float s = std::min(width, height);
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;
        nvgBeginPath(vg);
        if (this->directory) {
            nvgRoundedRect(vg, cx - 0.36f * s, cy - 0.20f * s, 0.28f * s,
                           0.13f * s, 0.04f * s);
            nvgRoundedRect(vg, cx - 0.36f * s, cy - 0.12f * s, 0.72f * s,
                           0.34f * s, 0.07f * s);
        } else {
            nvgRoundedRect(vg, cx - 0.24f * s, cy - 0.34f * s, 0.48f * s,
                           0.68f * s, 0.06f * s);
        }
        nvgFillColor(vg, nvgRGBAf(color.r, color.g, color.b, 0.9f));
        nvgFill(vg);
    }

private:
    bool directory;
};

/// Checkbox and chevron are drawn instead of using text glyphs: the bundled
/// font has no U+2713, so the tick rendered as a stray cross next to the row.
class SelectionMark : public brls::View {
public:
    explicit SelectionMark(bool directory) : directory(directory) {}

    void setChecked(bool on) { this->checked = on; }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        brls::Theme theme = brls::Application::getTheme();
        NVGcolor accent = theme["brls/accent"];
        NVGcolor muted = theme["cloud/text_secondary"];
        float s = std::min(width, height);
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;

        if (this->directory) {
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - 0.14f * s, cy - 0.26f * s);
            nvgLineTo(vg, cx + 0.16f * s, cy);
            nvgLineTo(vg, cx - 0.14f * s, cy + 0.26f * s);
            nvgStrokeWidth(vg, 0.11f * s);
            nvgLineCap(vg, NVG_ROUND);
            nvgLineJoin(vg, NVG_ROUND);
            nvgStrokeColor(vg, muted);
            nvgStroke(vg);
            return;
        }

        const float radius = 0.34f * s;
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
    bool directory;
    bool checked = false;
};

class EntryRow : public brls::Box {
public:
    EntryRow(const std::string& title, const std::string& detail,
             bool directory, bool selected, bool showMark,
             std::function<void()> callback)
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 56 : 62);
        this->setPadding(0, 18, 0, 18);
        this->setMarginBottom(8);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        EntryGlyph* glyph = new EntryGlyph(directory);
        glyph->setDimensions(22, 22);
        glyph->setMarginRight(14);
        this->addView(glyph);

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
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

        // Single-selection mode has nothing to tick, so the trailing mark is
        // skipped entirely instead of drawing an always-empty checkbox.
        if (showMark) {
            this->mark = new SelectionMark(directory);
            this->mark->setDimensions(22, 24);
            this->addView(this->mark);
        }
        this->isDirectory = directory;
        this->setSelected(selected);

        this->registerAction(
            directory ? "cloud/upload/enter"_i18n : "cloud/upload/select"_i18n,
            brls::BUTTON_A, [this](brls::View*) {
                if (this->callback) this->callback();
                return true;
            });
        this->refreshStyle();
    }

    /// Folder rows show a chevron, file rows a checkbox.
    void setSelected(bool on) {
        if (this->mark) this->mark->setChecked(on);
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

    std::function<void()> callback;
    SelectionMark* mark = nullptr;
    bool isDirectory = false;
};

}  // namespace

brls::View* LocalFilePickerPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(24, 48, 20, 48);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Label* title = new brls::Label();
    title->setText(brls::getStr(this->titleKey));
    title->setFontSize(26);
    title->setTextColor(theme["cloud/text"]);
    title->setMarginBottom(12);
    root->addView(title);
    this->titleLabel = title;

    // X confirms the selection; A toggles a file and enters a folder. In
    // single mode a file tap already confirms, so X has nothing to do.
    if (!this->single) {
        root->registerAction(brls::getStr(this->confirmKey), brls::BUTTON_X,
                             [this](brls::View*) {
                                 this->confirmSelection();
                                 return true;
                             });
    }

    brls::Box* pathCard = new brls::Box(brls::Axis::COLUMN);
    pathCard->setPadding(10, 14, 10, 14);
    pathCard->setMarginBottom(14);
    pathCard->setCornerRadius(14);
    pathCard->setBackgroundColor(theme["cloud/surface"]);

    this->crumbBox = new brls::Box(brls::Axis::ROW);
    this->crumbBox->setAlignItems(brls::AlignItems::CENTER);
    pathCard->addView(this->crumbBox);
    root->addView(pathCard);

    brls::ScrollingFrame* scroll = new brls::ScrollingFrame();
    scroll->setGrow(1);
    this->scrollFrame = scroll;
    this->listBox = new brls::Box(brls::Axis::COLUMN);
    this->listBox->setGrow(1);
    scroll->setContentView(this->listBox);
    root->addView(scroll);

    // Bottom bar: the selection summary and the confirm hint are always
    // visible instead of hiding inside the title or a memorised button. Single
    // mode has no running selection, so the bar is skipped.
    if (!this->single) {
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
        hint->setText("X  " + brls::getStr(this->confirmKey));
        hint->setFontSize(14);
        hint->setTextColor(theme["cloud/text_secondary"]);
        bar->addView(hint);
        root->addView(bar);
    }

    // Register on the root view: Activity::registerAction is a no-op while the
    // content view is still being built, which left B doing nothing here.
    root->registerAction("cloud/upload/up"_i18n, brls::BUTTON_B,
                         [this](brls::View*) {
                             if (isRoot(this->currentDirectory)) {
                                 brls::Application::popActivity();
                             } else {
                                 this->load(parentOf(this->currentDirectory));
                             }
                             return true;
                         });

    std::string start = normalize(this->startDirectory);
    struct stat info;
    if (stat(start.c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
        start = defaultRoot();
    this->load(start);
    attachNowPlayingOverlay(root);
    return root;
}

void LocalFilePickerPage::load(const std::string& rawPath) {
    brls::Theme theme = brls::Application::getTheme();
    std::string path = normalize(rawPath);
    this->currentDirectory = path;
    this->buildBreadcrumb();

    // The rows below are about to be freed; hand the focus back first, the
    // same guard the folder picker needed after navigating up a level.
    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();

    brls::View* firstRow = nullptr;
    if (!isRoot(path)) {
        std::string parent = parentOf(path);
        EntryRow* up = new EntryRow("..", std::string(), true, false, true,
                                    [this, parent] { this->load(parent); });
        this->listBox->addView(up);
        firstRow = up;
    }

    std::vector<std::string> dirs;
    std::vector<std::pair<std::string, uint64_t>> files;
    if (DIR* handle = opendir(path.c_str())) {
        while (dirent* entry = readdir(handle)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            if (isPartialDownloadName(name)) continue;
            std::string full = joinPath(path, name);
            bool directory = entry->d_type == DT_DIR;
            struct stat info;
            if (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK)
                directory = stat(full.c_str(), &info) == 0 &&
                            S_ISDIR(info.st_mode);
            if (directory) {
                dirs.push_back(name);
            } else if (entry->d_type == DT_REG ||
                       (entry->d_type == DT_UNKNOWN &&
                        stat(full.c_str(), &info) == 0 &&
                        S_ISREG(info.st_mode))) {
                uint64_t size =
                    stat(full.c_str(), &info) == 0 ? (uint64_t)info.st_size : 0;
                files.push_back({name, size});
            }
        }
        closedir(handle);
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const std::string& a, const std::string& b) {
                  return strcasecmp(a.c_str(), b.c_str()) < 0;
              });
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) {
                  return strcasecmp(a.first.c_str(), b.first.c_str()) < 0;
              });

    size_t visited = 0;
    for (const std::string& name : dirs) {
        if (visited++ >= (size_t)kMaxEntries) break;
        std::string full = joinPath(path, name);
        EntryRow* row = new EntryRow(
            name, std::string(), true, false, true,
            [this, full] { this->load(full); });
        this->listBox->addView(row);
        if (!firstRow) firstRow = row;
    }
    for (const auto& entry : files) {
        if (visited++ >= (size_t)kMaxEntries) break;
        std::string full = joinPath(path, entry.first);
        bool selected =
            std::find(this->selected.begin(), this->selected.end(), full) !=
            this->selected.end();
        auto holder = std::make_shared<EntryRow*>(nullptr);
        EntryRow* row = new EntryRow(
            entry.first, formatSize(entry.second), false, selected,
            !this->single, [this, full, holder] {
                if (this->single) {
                    // Copy before popping: the page and its callback die with
                    // the activity.
                    PickCallback callback = this->onPick;
                    std::vector<std::string> paths{full};
                    brls::Application::popActivity();
                    if (callback) callback(paths);
                    return;
                }
                bool on = this->toggleSelected(full);
                if (*holder) (*holder)->setSelected(on);
                this->updateTitle();
            });
        *holder = row;
        this->listBox->addView(row);
        if (!firstRow) firstRow = row;
    }

    if (!firstRow) {
        brls::Label* empty = new brls::Label();
        empty->setText("cloud/upload/dir_empty"_i18n);
        empty->setFontSize(16);
        empty->setTextColor(theme["cloud/text_secondary"]);
        empty->setMarginTop(12);
        empty->setMarginLeft(4);
        empty->setFocusable(true);
        empty->setHideHighlight(true);
        this->listBox->addView(empty);
        firstRow = empty;
    }
    this->updateTitle();
    // Entering a shorter folder kept the previous scroll offset, so the list
    // started mid-content until a stick press forced it back into range.
    if (this->scrollFrame) {
        this->scrollFrame->setContentOffsetY(0, false);
        this->scrollFrame->invalidate();
    }
    brls::Application::giveFocus(firstRow);
}

void LocalFilePickerPage::buildBreadcrumb() {
    if (!this->crumbBox) return;
    brls::Theme theme = brls::Application::getTheme();
    this->crumbBox->clearViews();

    // "/switch/nxkit" -> [("/", "/"), ("switch", "/switch"), ...]
    std::vector<std::pair<std::string, std::string>> crumbs;
    crumbs.push_back({"/", "/"});
    std::string accumulated;
    const std::string& path = this->currentDirectory;
    size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') pos++;
        if (pos >= path.size()) break;
        size_t end = path.find('/', pos);
        std::string name = path.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        accumulated += "/" + name;
        crumbs.push_back({name, accumulated});
        pos = end == std::string::npos ? path.size() : end;
    }

    // A deep path would overflow the card, so only the tail is shown.
    const size_t limit = 4;
    size_t first = crumbs.size() > limit ? crumbs.size() - limit : 0;
    if (first > 0) {
        brls::Label* ellipsis = new brls::Label();
        ellipsis->setText("…");
        ellipsis->setFontSize(15);
        ellipsis->setTextColor(theme["cloud/text_secondary"]);
        ellipsis->setMarginRight(4);
        this->crumbBox->addView(ellipsis);
    }

    for (size_t i = first; i < crumbs.size(); i++) {
        const bool current = i + 1 == crumbs.size();
        brls::Box* pill = new brls::Box(brls::Axis::ROW);
        pill->setAlignItems(brls::AlignItems::CENTER);
        pill->setPadding(3, 10, 3, 10);
        pill->setMarginRight(2);
        pill->setCornerRadius(12);
        pill->setBackgroundColor(current ? theme["cloud/bg"]
                                         : theme["cloud/surface"]);

        brls::Label* label = new brls::Label();
        label->setText(crumbs[i].first);
        label->setFontSize(15);
        label->setTextColor(current ? theme["brls/accent"]
                                    : theme["cloud/text_secondary"]);
        label->setFocusable(false);
        pill->addView(label);

        if (!current) {
            // Crumb jumps are the point of this row, so each parent is a real
            // focus target instead of decorative text.
            pill->setFocusable(true);
            const std::string target = crumbs[i].second;
            pill->registerAction("cloud/upload/current_dir"_i18n, brls::BUTTON_A,
                                 [this, target](brls::View*) {
                                     this->load(target);
                                     return true;
                                 });
            brls::Label* separator = new brls::Label();
            separator->setText("›");
            separator->setFontSize(15);
            separator->setTextColor(theme["cloud/text_secondary"]);
            separator->setMarginRight(2);
            this->crumbBox->addView(pill);
            this->crumbBox->addView(separator);
        } else {
            this->crumbBox->addView(pill);
        }
    }
}

bool LocalFilePickerPage::toggleSelected(const std::string& path) {
    auto it = std::find(this->selected.begin(), this->selected.end(), path);
    if (it != this->selected.end()) {
        this->selected.erase(it);
        return false;
    }
    this->selected.push_back(path);
    return true;
}

void LocalFilePickerPage::updateTitle() {
    if (!this->summaryLabel) return;
    uint64_t total = 0;
    for (const std::string& path : this->selected) {
        struct stat info;
        if (stat(path.c_str(), &info) == 0) total += (uint64_t)info.st_size;
    }
    this->summaryLabel->setText("cloud/upload/selected"_i18n + " " +
                                std::to_string(this->selected.size()) + " · " +
                                formatSize(total));
}

void LocalFilePickerPage::confirmSelection() {
    if (this->selected.empty()) {
        brls::Application::notify("cloud/upload/none_selected"_i18n);
        return;
    }
    // Copy before popping: the page (and its callback) dies with the activity.
    std::vector<std::string> paths = this->selected;
    PickCallback callback = this->onPick;
    brls::Application::popActivity();
    if (callback) callback(paths);
}

}  // namespace cloud
