//
// cloud: local SD card file manager (browse, create, rename, move, delete).
//

#include "cloud/pages/sd_file_page.hpp"

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "cloud/pages/local_dir_page.hpp"
#include "cloud/ui/popup.hpp"
#include "cloud/util/partial_download.hpp"
#include "cloud/util/unpack_flow.hpp"
#include "cpr/async.h"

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
    // libnx expects "sdmc:/", not "sdmc:".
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
    const size_t slash = path.find_last_of('/');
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

bool pathExists(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0;
}

bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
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

/// FatFs has no concept of subdirectories inside a name, so separators are
/// replaced instead of letting mkdir create a nested path.
void sanitizeName(std::string& name) {
    for (char& c : name)
        if (c == '/' || c == '\\' || c == ':') c = '_';
}

/// Deletes files and directories recursively; `tick` fires once per removed
/// entry so callers can show progress, `stop` is polled to cancel the walk.
bool removeTree(const std::string& path, bool directory,
                const std::function<void()>& tick,
                const std::function<bool()>& stop = nullptr) {
    if (stop && stop()) return false;
    if (!directory) {
        const bool ok = unlink(path.c_str()) == 0;
        if (tick) tick();
        return ok;
    }
    DIR* handle = opendir(path.c_str());
    if (!handle) {
        const bool ok = rmdir(path.c_str()) == 0;
        if (tick) tick();
        return ok;
    }
    bool ok = true;
    while (dirent* entry = readdir(handle)) {
        if (stop && stop()) {
            ok = false;
            break;
        }
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string full = joinPath(path, name);
        struct stat info;
        if (stat(full.c_str(), &info) != 0) continue;
        ok = removeTree(full, S_ISDIR(info.st_mode), tick, stop);
        if (!ok) break;
    }
    closedir(handle);
    if (stop && stop()) return false;
    const bool removed = rmdir(path.c_str()) == 0;
    if (tick) tick();
    return removed && ok;
}

/// popActivity() unwinds asynchronously; pushing a page or opening a popup
/// while the previous one is still fading out corrupts the activity stack, so
/// wait until it settled. The retry bound keeps the wait finite.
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

/// Folder / document glyph drawn with NanoVG, same shapes as the upload
/// picker uses.
class EntryGlyph : public brls::View {
public:
    explicit EntryGlyph(bool directory) : directory(directory) {}

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        NVGcolor color = brls::Application::getTheme()["brls/accent"];
        const float s = std::min(width, height);
        const float cx = x + width * 0.5f;
        const float cy = y + height * 0.5f;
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

}  // namespace

/// One focusable list row: glyph, name, optional size and a chevron for
/// folders. A opens, X shows the operation menu.
class SdFileRow : public brls::Box {
public:
    SdFileRow(const std::string& title, const std::string& detail,
              bool directory, std::function<void()> onOpen,
              std::function<void()> onActions)
        : onOpen(std::move(onOpen)), onActions(std::move(onActions)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 56 : 64);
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

        if (directory) {
            brls::Label* chevron = new brls::Label();
            chevron->setText("›");
            chevron->setFontSize(22);
            chevron->setTextColor(theme["cloud/text_secondary"]);
            chevron->setHeight(24);
            this->addView(chevron);
        }

        this->registerAction(
            directory ? "cloud/download/enter"_i18n : "cloud/sdfile/open"_i18n,
            brls::BUTTON_A, [this](brls::View*) {
                if (this->onOpen) this->onOpen();
                return true;
            });
        if (this->onActions) {
            this->registerAction("cloud/sdfile/actions"_i18n, brls::BUTTON_X,
                                 [this](brls::View*) {
                                     if (this->onActions) this->onActions();
                                     return true;
                                 });
        }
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

    std::function<void()> onOpen;
    std::function<void()> onActions;
};

/// Number of entries below `path`, including the directory itself, so the bar
/// reflects how much work the delete still has to do.
size_t countTree(const std::string& path, bool directory) {
    if (!directory) return 1;
    size_t total = 1;
    DIR* handle = opendir(path.c_str());
    if (!handle) return total;
    while (dirent* entry = readdir(handle)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string full = joinPath(path, name);
        struct stat info;
        if (stat(full.c_str(), &info) != 0) continue;
        total += S_ISDIR(info.st_mode) ? countTree(full, true) : 1;
    }
    closedir(handle);
    return total;
}

SdFilePage::~SdFilePage() {
    *this->alive = false;
}

brls::View* SdFilePage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(24, 48, 20, 48);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Label* title = new brls::Label();
    title->setText("cloud/sdfile/title"_i18n);
    title->setFontSize(26);
    title->setTextColor(theme["cloud/text"]);
    title->setMarginBottom(12);
    root->addView(title);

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

    brls::Box* bar = new brls::Box(brls::Axis::ROW);
    bar->setAlignItems(brls::AlignItems::CENTER);
    bar->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    bar->setPadding(10, 16, 10, 16);
    bar->setMarginTop(10);
    bar->setCornerRadius(12);
    bar->setBackgroundColor(theme["cloud/surface"]);

    this->footerLabel = new brls::Label();
    this->footerLabel->setFontSize(15);
    this->footerLabel->setTextColor(theme["cloud/text"]);
    this->footerLabel->setSingleLine(true);
    this->footerLabel->setShrink(1);
    bar->addView(this->footerLabel);

    brls::Label* hint = new brls::Label();
    hint->setText("X  " + brls::getStr("cloud/sdfile/actions") + "    Y  " +
                  brls::getStr("cloud/sdfile/new_dir"));
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setShrink(0);
    bar->addView(hint);
    root->addView(bar);

    // Toast pinned above the footer. Delivered in-page: a notification activity
    // would take the focus away from the list.
    brls::Box* toastHost = new brls::Box(brls::Axis::ROW);
    toastHost->setPositionType(brls::PositionType::ABSOLUTE);
    toastHost->setPositionBottom(70);
    toastHost->setWidthPercentage(100);
    toastHost->setJustifyContent(brls::JustifyContent::CENTER);
    toastHost->setFocusable(false);
    toastHost->setVisibility(brls::Visibility::GONE);

    brls::Box* bubble = new brls::Box(brls::Axis::ROW);
    bubble->setPadding(10, 20, 10, 20);
    bubble->setCornerRadius(18);
    bubble->setBackgroundColor(nvgRGBA(0, 0, 0, 190));
    bubble->setFocusable(false);

    brls::Label* toast = new brls::Label();
    toast->setFontSize(15);
    toast->setTextColor(nvgRGB(255, 255, 255));
    toast->setFocusable(false);
    bubble->addView(toast);
    toastHost->addView(bubble);
    this->toastHost = toastHost;
    this->toastLabel = toast;
    root->addView(toastHost);

    root->registerAction("cloud/sdfile/new_dir"_i18n, brls::BUTTON_Y,
                         [this](brls::View*) {
                             this->promptNewDir();
                             return true;
                         });
    // B walks one level up first, like the folder pickers do.
    root->registerAction("cloud/sdfile/up"_i18n, brls::BUTTON_B,
                         [this](brls::View*) {
                             if (isRoot(this->currentDirectory)) {
                                 brls::Application::popActivity();
                             } else {
                                 this->load(parentOf(this->currentDirectory));
                             }
                             return true;
                         });

    this->load(defaultRoot());
    return root;
}

void SdFilePage::load(const std::string& rawPath) {
    brls::Theme theme = brls::Application::getTheme();
    const std::string path = normalize(rawPath);
    this->currentDirectory = path;
    this->buildBreadcrumb();
    if (this->footerLabel) this->footerLabel->setText(path);

    // The rows below are about to be freed; hand the focus back first so no
    // box keeps a pointer to a deleted child.
    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();

    SdFileRow* newDir = new SdFileRow(
        "+  " + brls::getStr("cloud/sdfile/new_dir"), std::string(), true,
        [this] { this->promptNewDir(); }, nullptr);
    this->listBox->addView(newDir);
    brls::View* firstRow = newDir;

    if (!isRoot(path)) {
        const std::string parent = parentOf(path);
        SdFileRow* up = new SdFileRow(
            "..", parent, true, [this, parent] { this->load(parent); }, nullptr);
        this->listBox->addView(up);
    }

    std::vector<std::string> dirs;
    std::vector<std::pair<std::string, uint64_t>> files;
    if (DIR* handle = opendir(path.c_str())) {
        while (dirent* entry = readdir(handle)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            if (isPartialDownloadName(name)) continue;
            const std::string full = joinPath(path, name);
            struct stat info;
            bool directory = entry->d_type == DT_DIR;
            if (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK)
                directory = isDirectory(full);
            if (directory) {
                dirs.push_back(name);
            } else if (stat(full.c_str(), &info) == 0 && S_ISREG(info.st_mode)) {
                files.push_back({name, (uint64_t)info.st_size});
            }
        }
        closedir(handle);
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const std::string& a, const std::string& b) {
                  return strcasecmp(a.c_str(), b.c_str()) < 0;
              });
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return strcasecmp(a.first.c_str(), b.first.c_str()) < 0;
    });

    size_t visited = 0;
    for (const std::string& name : dirs) {
        if (visited++ >= (size_t)kMaxEntries) break;
        const std::string full = joinPath(path, name);
        SdFileRow* row = new SdFileRow(
            name, std::string(), true, [this, full] { this->load(full); },
            [this, full, name] { this->showActions(full, name, true); });
        this->listBox->addView(row);
    }
    for (const auto& entry : files) {
        if (visited++ >= (size_t)kMaxEntries) break;
        const std::string full = joinPath(path, entry.first);
        SdFileRow* row = new SdFileRow(
            entry.first, formatSize(entry.second), false,
            [this, full, name = entry.first] {
                this->showActions(full, name, false);
            },
            [this, full, name = entry.first] {
                this->showActions(full, name, false);
            });
        this->listBox->addView(row);
    }

    if (dirs.empty() && files.empty()) {
        brls::Label* empty = new brls::Label();
        empty->setText("cloud/sdfile/empty"_i18n);
        empty->setFontSize(16);
        empty->setTextColor(theme["cloud/text_secondary"]);
        empty->setMarginTop(12);
        empty->setMarginLeft(4);
        empty->setFocusable(true);
        empty->setHideHighlight(true);
        this->listBox->addView(empty);
    }

    if (this->scrollFrame) {
        this->scrollFrame->setContentOffsetY(0, false);
        this->scrollFrame->invalidate();
    }
    if (firstRow) brls::Application::giveFocus(firstRow);
}

void SdFilePage::buildBreadcrumb() {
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
        const size_t end = path.find('/', pos);
        const std::string name = path.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        accumulated += "/" + name;
        crumbs.push_back({name, accumulated});
        pos = end == std::string::npos ? path.size() : end;
    }

    // A deep path would overflow the card, so only the tail is shown.
    const size_t limit = 4;
    const size_t first = crumbs.size() > limit ? crumbs.size() - limit : 0;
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
            pill->setFocusable(true);
            const std::string target = crumbs[i].second;
            pill->registerAction("cloud/download/enter"_i18n, brls::BUTTON_A,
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

void SdFilePage::promptNewDir() {
    const std::string current = this->currentDirectory;
    brls::Application::getImeManager()->openForText(
        [this, current](std::string name) {
            if (name.empty()) return;
            sanitizeName(name);
            const std::string full = joinPath(current, name);
            if (mkdir(full.c_str(), 0777) != 0 && !isDirectory(full)) {
                this->fault("cloud/sdfile/new_dir_failed"_i18n);
                return;
            }
            this->load(current);
        },
        "cloud/sdfile/new_dir"_i18n, "", 64);
}

void SdFilePage::showActions(const std::string& path, const std::string& name,
                             bool isDir) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(42);

    brls::Label* title = new brls::Label();
    title->setText(name);
    title->setFontSize(19);
    title->setHeight(24);
    title->setSingleLine(true);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Box* actions = new brls::Box(brls::Axis::COLUMN);
    actions->setWidthPercentage(100);
    actions->setMarginTop(18);

    auto addButton = [actions](const std::string& text, bool danger,
                               std::function<void()> onClick) {
        PillButton* button =
            new PillButton(text, danger, std::move(onClick));
        button->setWidthPercentage(100);
        button->setMarginBottom(8);
        button->dropTrailingMargin();
        actions->addView(button);
        return button;
    };

    PillButton* first = nullptr;
    if (isDir) {
        first = addButton("cloud/sdfile/open"_i18n, false, [this, path] {
            brls::Application::popActivity();
            brls::sync([this, path] { this->load(path); });
        });
    }
    // Archives extract next to themselves into a folder named after the file.
    if (!isDir && isArchiveFile(path)) {
        PillButton* unpackButton =
            addButton("cloud/sdfile/unpack"_i18n, false, [this, path] {
                const size_t base =
                    brls::Application::getActivitiesStack().size();
                brls::Application::popActivity();
                whenStackSettled(base - 1, [this, path] {
                    auto keepAlive = this->alive;
                    unpackArchiveBeside(path, [this, keepAlive] {
                        if (*keepAlive) this->load(this->currentDirectory);
                    });
                });
            });
        if (!first) first = unpackButton;
    }
    PillButton* renameButton = addButton(
        "cloud/files/action/rename"_i18n, false, [this, path, name] {
            const size_t base = brls::Application::getActivitiesStack().size();
            brls::Application::popActivity();
            whenStackSettled(base - 1, [this, path, name] {
                this->promptRename(path, name);
            });
        });
    if (!first) first = renameButton;

    addButton("cloud/sdfile/move"_i18n, false, [this, path, name] {
        const size_t base = brls::Application::getActivitiesStack().size();
        brls::Application::popActivity();
        whenStackSettled(base - 1, [this, path, name] {
            this->pickMoveTarget(path, name);
        });
    });
    addButton("cloud/files/action/delete"_i18n, true,
              [this, path, name, isDir] {
                  const size_t base =
                      brls::Application::getActivitiesStack().size();
                  brls::Application::popActivity();
                  whenStackSettled(base - 1, [this, path, name, isDir] {
                      this->confirmDelete(path, name, isDir);
                  });
              });

    card->addView(actions);
    presentPopup(card, first);
}

void SdFilePage::promptRename(const std::string& path,
                              const std::string& name) {
    brls::Application::getImeManager()->openForText(
        [this, path, name](std::string next) {
            if (next.empty() || next == name) return;
            sanitizeName(next);
            const std::string target = joinPath(parentOf(path), next);
            if (target == path) return;
            if (pathExists(target)) {
                this->fault("cloud/sdfile/exists"_i18n);
                return;
            }
            if (rename(path.c_str(), target.c_str()) != 0) {
                this->fault("cloud/sdfile/rename_failed"_i18n);
                return;
            }
            this->load(this->currentDirectory);
        },
        "cloud/files/action/rename"_i18n, "", 255, name);
}

void SdFilePage::pickMoveTarget(const std::string& path,
                                const std::string& name) {
    // Pick the destination folder; LocalDirPage pops itself after the
    // callback, so the move runs once that pop has finished.
    const size_t base = brls::Application::getActivitiesStack().size();
    auto keepAlive = this->alive;
    brls::Application::pushActivity(new LocalDirPage(
        [this, keepAlive, path, name,
         base](const std::string& directory) {
            whenStackSettled(base, [this, keepAlive, path, name, directory] {
                if (!*keepAlive) return;
                const std::string target = joinPath(directory, name);
                if (target == path) return;
                if (pathExists(target)) {
                    this->fault("cloud/sdfile/exists"_i18n);
                    return;
                }
                if (rename(path.c_str(), target.c_str()) != 0) {
                    this->fault("cloud/sdfile/move_failed"_i18n);
                    return;
                }
                this->load(this->currentDirectory);
            });
        },
        parentOf(path), "cloud/sdfile/move_title"_i18n,
        "cloud/sdfile/move_here"_i18n));
}

void SdFilePage::confirmDelete(const std::string& path,
                               const std::string& name, bool isDir) {
    auto keepAlive = this->alive;
    presentConfirm("cloud/files/action/delete"_i18n,
                   brls::getStr("cloud/sdfile/delete_confirm", name),
                   "cloud/files/action/delete"_i18n, true,
                   [this, keepAlive, path, name, isDir] {
                       // The popup is still on the stack here; wait until its
                       // own pop has finished before touching the list.
                       const size_t base =
                           brls::Application::getActivitiesStack().size();
                       whenStackSettled(base - 1, [this, keepAlive, path, name,
                                                   isDir] {
                           if (!*keepAlive) return;
                           this->beginDelete(name, path, isDir);
                       });
                   });
}

void SdFilePage::beginDelete(const std::string& name, const std::string& path,
                             bool isDir) {
    brls::Theme theme = brls::Application::getTheme();

    // Same card and focus strategy as the extraction progress: a popup with a
    // cancel button holding the focus, B cancels. An in-page overlay had to be
    // shown before it was laid out and flashed a bare full-screen dim.
    brls::Box* card = makePopupCard(46);

    brls::Label* title = new brls::Label();
    title->setText(brls::getStr("cloud/sdfile/deleting", name));
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Label* detail = new brls::Label();
    detail->setText("0 / 0");
    detail->setFontSize(15);
    detail->setMarginTop(10);
    detail->setTextColor(theme["cloud/text_secondary"]);
    card->addView(detail);

    brls::Box* track = new brls::Box(brls::Axis::ROW);
    track->setWidthPercentage(100);
    track->setHeight(8);
    track->setMarginTop(14);
    track->setCornerRadius(4);
    track->setBackgroundColor(theme["cloud/surface_alt"]);

    brls::Box* fill = new brls::Box();
    fill->setHeight(8);
    fill->setCornerRadius(4);
    fill->setBackgroundColor(theme["brls/accent"]);
    fill->setWidthPercentage(0);
    track->addView(fill);
    card->addView(track);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::CENTER);
    actions->setWidthPercentage(100);
    actions->setMarginTop(20);

    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto cardAlive = std::make_shared<std::atomic<bool>>(true);

    auto abort = [cancelled, cardAlive] {
        cancelled->store(true);
        cardAlive->store(false);
        brls::Application::popActivity();
    };

    PillButton* cancelButton =
        new PillButton("cloud/files/action/cancel"_i18n, false, abort);
    cancelButton->dropTrailingMargin();
    actions->addView(cancelButton);
    card->addView(actions);

    card->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [abort](brls::View*) {
                             abort();
                             return true;
                         });

    presentPopup(card, cancelButton);

    auto keepAlive = this->alive;
    cpr::async([this, keepAlive, name, path, isDir, cancelled, cardAlive, detail,
                fill] {
        const size_t total = countTree(path, isDir);
        auto done = std::make_shared<size_t>(0);
        const bool ok = removeTree(
            path, isDir,
            [keepAlive, done, total, cardAlive, detail, fill] {
                const size_t step = ++(*done);
                // A folder with thousands of files would otherwise queue one
                // UI task per entry.
                if (step % 16 != 0 && step != total) return;
                const float ratio =
                    total > 0 ? (float)step / (float)total : 1.0f;
                brls::sync([cardAlive, detail, fill, step, total, ratio] {
                    if (!cardAlive->load()) return;
                    detail->setText(
                        brls::getStr("cloud/sdfile/delete_progress", (int)step,
                                     (int)total));
                    fill->setWidthPercentage(ratio * 100.0f);
                    fill->invalidate();
                });
            },
            [cancelled] { return cancelled->load(); });

        brls::sync([this, keepAlive, ok, name, cancelled, cardAlive] {
            // Close the progress card first; results must not be pushed while
            // that pop is still animating.
            const size_t base = brls::Application::getActivitiesStack().size();
            bool cardClosed = false;
            if (cardAlive->load()) {
                cardAlive->store(false);
                cardClosed = true;
                brls::Application::popActivity();
            }
            const size_t settled = cardClosed ? base - 1 : base;
            whenStackSettled(settled, [this, keepAlive, ok, name, cancelled] {
                if (!*keepAlive) return;
                if (cancelled->load())
                    this->showToast("cloud/sdfile/delete_cancelled"_i18n);
                else if (ok)
                    this->showToast(brls::getStr("cloud/sdfile/deleted", name));
                else
                    this->fault("cloud/sdfile/delete_failed"_i18n);
                this->load(this->currentDirectory);
            });
        });
    });
}

void SdFilePage::showToast(const std::string& message) {
    if (!this->toastHost || !this->toastLabel) return;
    this->toastLabel->setText(message);
    this->toastHost->setVisibility(brls::Visibility::VISIBLE);

    // A newer toast must not be hidden by an older timer.
    const int token = ++this->toastToken;
    auto alive = this->alive;
    brls::delay(2400, [this, alive, token] {
        if (!*alive || token != this->toastToken) return;
        if (this->toastHost)
            this->toastHost->setVisibility(brls::Visibility::GONE);
    });
}

void SdFilePage::fault(const std::string& message) {
    brls::Dialog* dialog = new brls::Dialog(message);
    dialog->addButton("cloud/profile/ok"_i18n, [] {});
    dialog->open();
}

}  // namespace cloud
