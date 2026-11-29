//
// cloud: settings page (decoding options, hint bar, boot animation, licenses).
//

#include "cloud/pages/settings_page.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "cloud/pages/error_log_page.hpp"
#include "cloud/pages/http_log_page.hpp"
#include "cloud/pages/info_page.hpp"
#include "cloud/update_check.hpp"
#include "nxkit/config.hpp"
#include "nxkit/paths.hpp"

#ifdef BUILTIN_NSP
#include <switch.h>
#include "nspmini.hpp"
#endif

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

/// mpv's hwdec values, in the order the selector lists them.
const char* const kHwdecMethods[] = {"auto", "nvtegra", "nvtegra-copy", "no"};
const char* const kHwdecMethodKeys[] = {
    "cloud/settings/hwdec_auto", "cloud/settings/hwdec_nvtegra",
    "cloud/settings/hwdec_nvtegra_copy", "cloud/settings/hwdec_software"};

int hwdecMethodIndex(const std::string& value) {
    for (int i = 0; i < 4; i++)
        if (value == kHwdecMethods[i]) return i;
    return 0;
}

void writeBool(const char* key, bool value) {
    auto& config = nxkit::Config::instance();
    config.setBool(key, value);
    config.save();
}

std::string formatCacheBytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(buf, sizeof(buf), "%.0f KB", (double)bytes / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    return buf;
}

std::string thumbCacheDirectory() { return nxkit::dataPath("thumb_cache/"); }

/// Total size of the cached cover files.
uint64_t thumbCacheSize() {
    const std::string directory = thumbCacheDirectory();
    uint64_t total = 0;
    if (DIR* dir = opendir(directory.c_str())) {
        while (dirent* entry = readdir(dir)) {
            if (entry->d_name[0] == '.') continue;
            struct stat st {};
            const std::string file = directory + entry->d_name;
            if (stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode))
                total += (uint64_t)st.st_size;
        }
        closedir(dir);
    }
    return total;
}

/// Drops every cached cover, returns the bytes freed.
uint64_t clearThumbCache() {
    const std::string directory = thumbCacheDirectory();
    uint64_t freed = 0;
    if (DIR* dir = opendir(directory.c_str())) {
        while (dirent* entry = readdir(dir)) {
            if (entry->d_name[0] == '.') continue;
            const std::string file = directory + entry->d_name;
            struct stat st {};
            if (stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode))
                freed += (uint64_t)st.st_size;
            unlink(file.c_str());
        }
        closedir(dir);
    }
    return freed;
}

#ifdef BUILTIN_NSP
// 桌面图标由独立的转发器标题提供。01A0 是 AnyCloud 独占段，0101-0104 已被
// Switch小程序/应用商店 等项目占用。
constexpr u64 kForwarderTitleId = 0x010FF000FFFF01A0ULL;

void installDesktopIcon() {
    brls::Dialog* dialog = new brls::Dialog("cloud/profile/desktop_warn"_i18n);
    dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
    dialog->addButton("cloud/profile/ok"_i18n, []() {
        brls::Application::blockInputs();
        mini::InstallSD("romfs:/nsp_forwarder.nsp");
        appletRequestLaunchApplication(kForwarderTitleId, NULL);
    });
    dialog->open();
}
#endif

/// Base row: title (and optional description) on the left, a widget on the
/// right, accent border while focused like the profile tiles.
class SettingsRow : public brls::Box {
public:
    SettingsRow(std::string title, std::string detail)
        : titleText(std::move(title)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 60 : 74);
        this->setPadding(0, 20, 0, 20);
        this->setCornerRadius(14);
        this->setHighlightCornerRadius(14);
        this->setBackgroundColor(nvgRGBA(0, 0, 0, 0));
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
        // Never let the trailing value squeeze the label: the title keeps its
        // natural width and the value gets a fixed slot instead.
        text->setShrink(0);
        text->setJustifyContent(brls::JustifyContent::CENTER);

        brls::Label* titleLabel = new brls::Label();
        titleLabel->setText(this->titleText);
        titleLabel->setFontSize(17);
        titleLabel->setTextColor(theme["cloud/text"]);
        titleLabel->setHeight(22);
        titleLabel->setSingleLine(true);
        titleLabel->setShrink(0);
        text->addView(titleLabel);

        if (!detail.empty()) {
            brls::Label* sub = new brls::Label();
            sub->setText(detail);
            sub->setFontSize(13);
            sub->setTextColor(theme["cloud/text_secondary"]);
            sub->setHeight(18);
            sub->setMarginTop(2);
            sub->setSingleLine(true);
            text->addView(sub);
        }

        this->addView(text);
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

protected:
    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : nvgRGBA(0, 0, 0, 0));
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::string titleText;
};

/// Label + chevron on the right, shared by the selector and the action rows.
class LinkRow : public SettingsRow {
public:
    using SettingsRow::SettingsRow;

    void setValue(const std::string& value) {
        if (this->valueLabel) this->valueLabel->setText(value);
    }

protected:
    void addTrailing(const std::string& value) {
        brls::Theme theme = brls::Application::getTheme();

        this->valueLabel = new brls::Label();
        this->valueLabel->setText(value);
        this->valueLabel->setFontSize(14);
        this->valueLabel->setTextColor(theme["cloud/text_secondary"]);
        this->valueLabel->setHeight(20);
        this->valueLabel->setMarginLeft(16);
        // Fixed slot, right aligned: changing the value (e.g. "checking…")
        // must not reflow or truncate the row title.
        this->valueLabel->setWidth(220);
        this->valueLabel->setShrink(0);
        this->valueLabel->setSingleLine(true);
        this->valueLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        this->addView(this->valueLabel);

        brls::Label* chevron = new brls::Label();
        chevron->setText("›");
        chevron->setFontSize(20);
        chevron->setTextColor(theme["cloud/text_secondary"]);
        chevron->setHeight(22);
        this->addView(chevron);
    }

    brls::Label* valueLabel = nullptr;
};

/// Switch-like pill. A / ← / → flip it and run the callback.
class ToggleRow : public SettingsRow {
public:
    ToggleRow(const std::string& title, const std::string& detail, bool value,
              std::function<void(bool)> callback)
        : SettingsRow(title, detail),
          callback(std::move(callback)),
          value(value) {
        this->track = new brls::Box();
        this->track->setDimensions(48, 28);
        this->track->setCornerRadius(14);
        this->track->setMarginLeft(16);
        this->track->setAlignItems(brls::AlignItems::CENTER);

        this->knob = new brls::Box();
        this->knob->setDimensions(22, 22);
        this->knob->setCornerRadius(11);
        this->knob->setPositionType(brls::PositionType::ABSOLUTE);
        this->knob->setPositionTop(3);
        this->track->addView(this->knob);
        this->addView(this->track);

        this->registerAction("", brls::BUTTON_A,
                             [this](brls::View*) {
                                 this->setValue(!this->value, true);
                                 return true;
                             },
                             true);
        this->registerAction("", brls::BUTTON_LEFT,
                             [this](brls::View*) {
                                 this->setValue(false, true);
                                 return true;
                             },
                             true, true);
        this->registerAction("", brls::BUTTON_RIGHT,
                             [this](brls::View*) {
                                 this->setValue(true, true);
                                 return true;
                             },
                             true, true);

        this->refreshValue();
        this->refreshStyle();
    }

    void setValue(bool next, bool notify) {
        if (this->value == next) return;
        this->value = next;
        this->refreshValue();
        if (notify && this->callback) this->callback(next);
    }

private:
    void refreshValue() {
        brls::Theme theme = brls::Application::getTheme();
        this->track->setBackgroundColor(this->value ? theme["brls/accent"]
                                                    : theme["cloud/border"]);
        this->knob->setBackgroundColor(this->value
                                           ? nvgRGB(255, 255, 255)
                                           : theme["cloud/text_secondary"]);
        this->knob->setPositionLeft(this->value ? 23.0f : 3.0f);
        this->track->invalidate();
    }

    std::function<void(bool)> callback;
    bool value = false;
    brls::Box* track = nullptr;
    brls::Box* knob = nullptr;
};

/// Value + chevron; A opens a dropdown of `options`.
class SelectRow : public LinkRow {
public:
    SelectRow(const std::string& title, const std::string& detail,
              std::vector<std::string> options, int selected,
              std::function<void(int)> callback)
        : LinkRow(title, detail),
          options(std::move(options)),
          selected(selected),
          callback(std::move(callback)) {
        this->addTrailing(this->selectedOption());

        this->registerAction("", brls::BUTTON_A,
                             [this](brls::View*) {
                                 this->openDropdown();
                                 return true;
                             },
                             true);
    }

private:
    std::string selectedOption() const {
        if (this->selected < 0 || this->selected >= (int)this->options.size())
            return "";
        return this->options[this->selected];
    }

    void openDropdown() {
        // The dropdown pops itself after a choice, the settings page stays
        // below it and keeps the focus afterwards.
        brls::Application::pushActivity(new brls::Activity(new brls::Dropdown(
            this->titleText, this->options,
            [this](int choice) {
                if (choice < 0 || choice == this->selected) return;
                this->selected = choice;
                this->valueLabel->setText(this->selectedOption());
                if (this->callback) this->callback(choice);
            },
            this->selected)));
    }

    std::vector<std::string> options;
    int selected = 0;
    std::function<void(int)> callback;
};

/// Plain action row, A runs the callback.
class ActionRow : public LinkRow {
public:
    ActionRow(const std::string& title, const std::string& value,
              std::function<void()> callback)
        : LinkRow(title, ""), callback(std::move(callback)) {
        this->addTrailing(value);
        this->registerAction("", brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->callback) this->callback();
                                 return true;
                             },
                             true);
    }

    /// Set after construction when the callback needs the row itself.
    void setCallback(std::function<void()> next) {
        this->callback = std::move(next);
    }

private:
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

brls::View* noteLabel(const std::string& text) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Label* label = new brls::Label();
    label->setText(text);
    label->setFontSize(13);
    label->setTextColor(theme["cloud/text_secondary"]);
    label->setWidthPercentage(100);
    label->setSingleLine(false);
    label->setMarginTop(10);
    label->setMarginLeft(6);
    return label;
}

brls::Box* card() {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* box = new brls::Box(brls::Axis::COLUMN);
    box->setMarginTop(8);
    box->setPadding(6, 6, 6, 6);
    box->setCornerRadius(20);
    box->setBackgroundColor(theme["cloud/surface"]);
    return box;
}

brls::View* divider() {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* line = new brls::Box();
    line->setHeight(1);
    line->setMarginLeft(20);
    line->setMarginRight(20);
    line->setBackgroundColor(theme["cloud/border"]);
    return line;
}

}  // namespace

brls::View* SettingsPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();
    auto& config = nxkit::Config::instance();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(26, 40, 20, 40);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/title"_i18n);
    title->setFontSize(28);
    title->setTextColor(theme["cloud/text"]);
    title->setHeight(36);
    header->addView(title);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/settings/hint"_i18n);
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHeight(20);
    hint->setGrow(1);
    hint->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    header->addView(hint);
    root->addView(header);

    brls::ScrollingFrame* scroller = new brls::ScrollingFrame();
    scroller->setGrow(1);
    scroller->setMarginTop(6);
    scroller->setHideHighlight(true);

    brls::Box* content = new brls::Box(brls::Axis::COLUMN);
    content->setPaddingRight(6);
    content->setAlignItems(brls::AlignItems::STRETCH);

    // --- Playback -----------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_playback"_i18n));

    brls::Box* playback = card();

    brls::View* hwdecRow = new ToggleRow(
        "cloud/settings/hwdec"_i18n, "cloud/settings/hwdec_detail"_i18n,
        config.getBool("player.hwdec", true), [](bool value) {
            writeBool("player.hwdec", value);
        });
    playback->addView(hwdecRow);
    playback->addView(divider());

    // wiliwili picks a Bilibili stream codec here; AnyCloud has no such
    // preference, so the selector chooses how mpv decodes instead.
    const int method = hwdecMethodIndex(
        config.getString("player.hwdec_method", "auto"));
    std::vector<std::string> methodLabels;
    for (const char* key : kHwdecMethodKeys)
        methodLabels.push_back(brls::getStr(key));
    playback->addView(new SelectRow(
        "cloud/settings/hwdec_method"_i18n, "", methodLabels, method,
        [](int choice) {
            auto& cfg = nxkit::Config::instance();
            cfg.setString("player.hwdec_method", kHwdecMethods[choice]);
            cfg.save();
        }));
    playback->addView(divider());

    playback->addView(new ToggleRow(
        "cloud/settings/low_quality"_i18n,
        "cloud/settings/low_quality_detail"_i18n,
        config.getBool("player.low_quality", false), [](bool value) {
            writeBool("player.low_quality", value);
        }));
    playback->addView(divider());

    playback->addView(new ToggleRow(
        "cloud/settings/show_hint"_i18n,
        "cloud/settings/show_hint_detail"_i18n,
        config.getBool("player.show_hint", true), [](bool value) {
            writeBool("player.show_hint", value);
        }));

    content->addView(playback);

    // --- Storage & updates --------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_maintenance"_i18n));

    brls::Box* maintenance = card();

    ActionRow* cacheRow = new ActionRow(
        "cloud/profile/cache"_i18n,
        brls::getStr("cloud/profile/cache_size",
                     formatCacheBytes(thumbCacheSize())),
        nullptr);
    cacheRow->setCallback([cacheRow] {
        const uint64_t before = thumbCacheSize();
        brls::Dialog* dialog = new brls::Dialog(brls::getStr(
            "cloud/profile/cache_confirm", formatCacheBytes(before)));
        dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
        dialog->addButton("cloud/profile/ok"_i18n, [cacheRow] {
            const uint64_t freed = clearThumbCache();
            if (cacheRow)
                cacheRow->setValue(brls::getStr(
                    "cloud/profile/cache_size",
                    formatCacheBytes(thumbCacheSize())));
            brls::Dialog* done = new brls::Dialog(brls::getStr(
                "cloud/profile/cache_cleared", formatCacheBytes(freed)));
            done->addButton("cloud/profile/ok"_i18n, []() {});
            done->open();
        });
        dialog->open();
    });
    maintenance->addView(cacheRow);
    maintenance->addView(divider());

    ActionRow* updateRow =
        new ActionRow("cloud/profile/check_update"_i18n, "", nullptr);
    updateRow->setCallback([this, alive = this->alive, updateRow] {
        if (this->checkingUpdate) return;
        this->checkingUpdate = true;
        updateRow->setValue("cloud/profile/checking"_i18n);
        checkForUpdate([this, alive, updateRow](
                           bool ok, const UpdateInfo& info,
                           const std::string& error) {
            brls::sync([this, alive, updateRow, ok, info, error] {
                if (!*alive) return;
                this->checkingUpdate = false;
                updateRow->setValue("");
                presentUpdateResult(info, ok, error, true);
            });
        });
    });
    maintenance->addView(updateRow);

#ifdef BUILTIN_NSP
    maintenance->addView(divider());
    maintenance->addView(new ActionRow("cloud/profile/desktop"_i18n, "", [] {
        installDesktopIcon();
    }));
#endif

    content->addView(maintenance);

    // --- General ------------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_general"_i18n));

    brls::Box* about = card();
    about->addView(new ToggleRow(
        "cloud/settings/status_bar"_i18n,
        "cloud/settings/status_bar_detail"_i18n,
        config.getBool("ui.status_bar", true), [](bool value) {
            writeBool("ui.status_bar", value);
        }));
    about->addView(divider());
    about->addView(new ToggleRow(
        "cloud/settings/boot_splash"_i18n,
        "cloud/settings/boot_splash_detail"_i18n,
        config.getBool("ui.boot_splash", true), [](bool value) {
            writeBool("ui.boot_splash", value);
        }));
    about->addView(divider());
    about->addView(new ActionRow(
        "cloud/settings/licenses"_i18n, "", [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::Licenses));
        }));
    about->addView(divider());
    // The version row doubles as the entry to the release history.
    about->addView(new ActionRow(
        "cloud/settings/version"_i18n, std::string("v") + NXKIT_APP_VERSION,
        [] { brls::Application::pushActivity(createReleaseHistoryActivity()); }));
    content->addView(about);

    // --- Diagnostics --------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_diagnostics"_i18n));

    brls::Box* diagnostics = card();
    diagnostics->addView(new ActionRow("cloud/log/title"_i18n, "", [] {
        brls::Application::pushActivity(new HttpLogPage());
    }));
    diagnostics->addView(divider());
    // The error log page shows its full content first; uploading is only
    // offered after the user read it.
    diagnostics->addView(new ActionRow("cloud/profile/error_report"_i18n, "", [] {
        brls::Application::pushActivity(new ErrorLogPage());
    }));
    content->addView(diagnostics);

    // Playback decoding, the boot intro and the status bar are read when the
    // app starts, so the page carries one note at the bottom instead of one
    // per section.
    content->addView(noteLabel("cloud/settings/restart_hint"_i18n));

    brls::Box* bottomGap = new brls::Box();
    bottomGap->setHeight(10);
    content->addView(bottomGap);

    scroller->setContentView(content);

    root->addView(scroller);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    brls::View* first = hwdecRow;
    brls::sync([first] { brls::Application::giveFocus(first); });

    return root;
}

SettingsPage::~SettingsPage() { *this->alive = false; }

}  // namespace cloud
