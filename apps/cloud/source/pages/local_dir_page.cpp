//
// cloud: local directory picker used by "download to..." actions.
//

#include "cloud/pages/local_dir_page.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/partial_download.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

constexpr int kMaxEntries = 400;

/// Page construction diagnostics; the directory picker is opened from three
/// different flows and a crash here would otherwise leave no trace.
void dirLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "dir: %s\n", line.c_str());
    fclose(file);
}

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

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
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

bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

NVGcolor withAlpha(NVGcolor color, float alpha) {
    return nvgRGBAf(color.r, color.g, color.b, alpha);
}

/// Small folder outline drawn with NanoVG; used as the row leading icon so
/// the list reads at a glance without depending on an icon font.
class FolderGlyph : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        NVGcolor color = brls::Application::getTheme()["brls/accent"];
        float s = std::min(width, height);
        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 0.36f * s, cy - 0.20f * s, 0.28f * s,
                       0.13f * s, 0.04f * s);
        nvgRoundedRect(vg, cx - 0.36f * s, cy - 0.12f * s, 0.72f * s,
                       0.34f * s, 0.07f * s);
        nvgFillColor(vg, this->a(color));
        nvgFill(vg);
    }
};

/// Flat, focusable list row: folder icon, name, optional detail and chevron.
class DirRow : public brls::Box {
public:
    DirRow(const std::string& title, const std::string& detail,
           bool withIcon, std::function<void()> callback)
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

        if (withIcon) {
            FolderGlyph* glyph = new FolderGlyph();
            glyph->setDimensions(22, 22);
            glyph->setMarginRight(14);
            this->addView(glyph);
        }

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

        brls::Label* chevron = new brls::Label();
        chevron->setText("›");
        chevron->setFontSize(22);
        chevron->setTextColor(theme["cloud/text_secondary"]);
        chevron->setHeight(24);
        this->addView(chevron);

        this->registerAction("cloud/download/enter"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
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
        bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::function<void()> callback;
};

/// Top call-to-action row that opens the "new folder" prompt.
class NewDirRow : public brls::Box {
public:
    explicit NewDirRow(std::function<void()> callback)
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(56);
        this->setPadding(0, 18, 0, 18);
        this->setMarginBottom(8);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Label* plus = new brls::Label();
        plus->setText("+");
        plus->setFontSize(26);
        plus->setTextColor(theme["brls/accent"]);
        plus->setWidth(22);
        plus->setHeight(26);
        plus->setMarginRight(14);
        this->addView(plus);

        brls::Label* title = new brls::Label();
        title->setText("cloud/download/new_dir"_i18n);
        title->setFontSize(17);
        title->setTextColor(theme["cloud/text"]);
        title->setHeight(22);
        title->setGrow(1);
        this->addView(title);

        brls::Label* hint = new brls::Label();
        hint->setText("X");
        hint->setFontSize(13);
        hint->setTextColor(theme["cloud/text_secondary"]);
        hint->setHeight(18);
        this->addView(hint);

        this->registerAction("cloud/download/new_dir"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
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
        bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::function<void()> callback;
};

/// Pinned confirmation row at the bottom of the picker.
class ConfirmRow : public brls::Box {
public:
    ConfirmRow(std::string labelKey, std::function<void()> callback)
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(60);
        this->setPadding(0, 22, 0, 22);
        this->setCornerRadius(18);
        this->setHighlightCornerRadius(18);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Label* title = new brls::Label();
        title->setText(brls::getStr(labelKey));
        title->setFontSize(18);
        title->setTextColor(theme["cloud/text"]);
        title->setHeight(24);
        title->setGrow(1);
        this->addView(title);

        brls::Label* hint = new brls::Label();
        hint->setText("A / Y");
        hint->setFontSize(13);
        hint->setTextColor(theme["cloud/text_secondary"]);
        hint->setHeight(18);
        this->addView(hint);

        this->registerAction(brls::getStr(labelKey), brls::BUTTON_A,
                             [this](brls::View*) {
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
        this->setBackgroundColor(withAlpha(theme["brls/accent"],
                                           this->isFocused() ? 0.28f : 0.16f));
        this->setBorderThickness(this->isFocused() ? 2.0f : 0.0f);
    }

    std::function<void()> callback;
};

}  // namespace

brls::View* LocalDirPage::createContentView() {
    dirLog("create start=" + this->startDirectory);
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

    // Clickable crumbs take the place of the plain path line: any parent level
    // can be reached in one press instead of walking back with B.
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

    // Bottom bar keeps the chosen target and the confirm key visible at all
    // times; the action used to live only in a hint row inside the list.
    brls::Box* bar = new brls::Box(brls::Axis::ROW);
    bar->setAlignItems(brls::AlignItems::CENTER);
    bar->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
    bar->setPadding(10, 16, 10, 16);
    bar->setMarginTop(10);
    bar->setCornerRadius(12);
    bar->setBackgroundColor(theme["cloud/surface"]);

    this->targetLabel = new brls::Label();
    this->targetLabel->setFontSize(15);
    this->targetLabel->setTextColor(theme["cloud/text"]);
    bar->addView(this->targetLabel);

    brls::Label* hint = new brls::Label();
    hint->setText("Y  " + brls::getStr(this->confirmKey));
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    bar->addView(hint);
    root->addView(bar);

    // B walks up one level first: leaving the page from a deep folder lost the
    // user's place every time they misjudged the last step.
    root->registerAction("cloud/download/up"_i18n, brls::BUTTON_B,
                         [this](brls::View*) {
                             if (isRoot(this->currentDirectory)) {
                                 brls::Application::popActivity();
                             } else {
                                 this->load(parentOf(this->currentDirectory));
                             }
                             return true;
                         });

    // Registered on the root view: the activity's content view is only set
    // after createContentView() returns, so this->registerAction() would hit a
    // null content view and crash right when the page opens.
    root->registerAction(brls::getStr(this->confirmKey), brls::BUTTON_Y,
                         [this](brls::View*) {
                             this->confirm();
                             return true;
                         });
    root->registerAction("cloud/download/new_dir"_i18n, brls::BUTTON_X,
                         [this](brls::View*) {
                             this->promptNewDir();
                             return true;
                         });

    dirLog("actions ready");
    std::string start = normalize(this->startDirectory);
    if (!isDirectory(start)) start = defaultRoot();
    dirLog("load " + start);
    this->load(start, false);
    dirLog("load done");
    dirLog("create done");
    attachNowPlayingOverlay(root);
    return root;
}

void LocalDirPage::load(const std::string& rawPath, bool focusFirst) {
    dirLog("load begin " + rawPath);
    brls::Theme theme = brls::Application::getTheme();
    std::string path = normalize(rawPath);
    this->currentDirectory = path;
    this->buildBreadcrumb();
    if (this->targetLabel) {
        this->targetLabel->setText("cloud/download/current_dir"_i18n + "  " +
                                   path);
    }

    // The rows below are about to be freed. Hand the focus back first: a box
    // that keeps a pointer to a deleted child (last focused view) crashes as
    // soon as the next frame asks it for the focus chain.
    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();
    dirLog("cleared");

    // Always offer "new folder" at the top so the action is discoverable
    // without knowing the X shortcut.
    NewDirRow* newDir = new NewDirRow([this] { this->promptNewDir(); });
    this->listBox->addView(newDir);
    brls::View* firstRow = newDir;

    if (!isRoot(path)) {
        std::string parent = parentOf(path);
        DirRow* up = new DirRow("..", parent, false, [this, parent] {
            this->load(parent);
        });
        this->listBox->addView(up);
    }

    std::vector<std::string> dirs;
    if (DIR* handle = opendir(path.c_str())) {
        while (dirent* entry = readdir(handle)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            if (isPartialDownloadName(name)) continue;
            std::string full = joinPath(path, name);
            bool directory = entry->d_type == DT_DIR;
            if (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK)
                directory = isDirectory(full);
            if (directory) dirs.push_back(name);
        }
        closedir(handle);
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const std::string& a, const std::string& b) {
                  return strcasecmp(a.c_str(), b.c_str()) < 0;
              });

    size_t count = std::min(dirs.size(), (size_t)kMaxEntries);
    for (size_t i = 0; i < count; i++) {
        std::string full = joinPath(path, dirs[i]);
        DirRow* row = new DirRow(dirs[i], std::string(), true,
                                 [this, full] { this->load(full); });
        this->listBox->addView(row);
        if (!firstRow) firstRow = row;
    }

    if (dirs.empty()) {
        brls::Label* empty = new brls::Label();
        empty->setText("cloud/download/dir_empty"_i18n);
        empty->setFontSize(16);
        empty->setTextColor(theme["cloud/text_secondary"]);
        empty->setMarginTop(12);
        empty->setMarginLeft(4);
        this->listBox->addView(empty);
    }

    ConfirmRow* confirm = new ConfirmRow(this->confirmKey, [this] {
        this->confirm();
    });
    confirm->setMarginTop(10);
    this->listBox->addView(confirm);
    if (!firstRow) firstRow = confirm;

    dirLog("list built first=" + std::string(firstRow ? "row" : "null"));
    if (focusFirst && firstRow) {
        brls::Application::giveFocus(firstRow);
        dirLog("focused");
    }
}

void LocalDirPage::buildBreadcrumb() {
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

void LocalDirPage::promptNewDir() {
    std::string current = this->currentDirectory;
    brls::Application::getImeManager()->openForText(
        [this, current](std::string name) {
            if (name.empty()) return;
            for (char& c : name) {
                if (c == '/' || c == '\\' || c == ':') c = '_';
            }
            std::string full = joinPath(current, name);
            if (mkdir(full.c_str(), 0777) != 0 && !isDirectory(full)) {
                brls::Application::notify(
                    "cloud/download/new_dir_failed"_i18n);
                return;
            }
            // Enter the freshly created folder so it is one tap away from
            // being confirmed as the download target.
            this->load(full);
        },
        "cloud/download/new_dir"_i18n, "", 64);
}

void LocalDirPage::confirm() {
    if (this->currentDirectory.empty()) return;
    auto callback = this->onPick;
    std::string directory = this->currentDirectory;
    // Leave the picker before the callback switches tabs: the pop restores the
    // old grid's focus, which used to steal the stick from the transfer page.
    brls::Application::popActivity();
    if (callback) callback(directory);
}

}  // namespace cloud
