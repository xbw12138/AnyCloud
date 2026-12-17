//
// cloud: settings page (decoding options, hint bar, boot animation, licenses).
//

#include "cloud/pages/settings_page.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/main_activity.hpp"
#include "cloud/pages/error_log_page.hpp"
#include "cloud/pages/http_log_page.hpp"
#include "cloud/pages/local_dir_page.hpp"
#include "cloud/pages/local_file_picker.hpp"
#include "cloud/pages/sd_file_page.hpp"
#include "cloud/pages/save_backup_page.hpp"
#include "cloud/pages/screenshot_page.hpp"
#include "cloud/pages/tv_page.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/ui/perf_overlay.hpp"
#include "cloud/ui/popup.hpp"
#include "cloud/ui/qr_view.hpp"
#include "cloud/update_check.hpp"
#include "cloud/util/archive_extract.hpp"
#include "cloud/util/config_backup.hpp"
#include "cloud/util/iptv_source.hpp"
#include "cloud/util/sd_share.hpp"
#include "cpr/async.h"
#include "nxkit/config.hpp"
#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif
#include "nxkit/paths.hpp"

#ifdef BUILTIN_NSP
#include <switch.h>
#include "nspmini.hpp"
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

// --- Archive extraction -----------------------------------------------------

/// Extraction runs off the UI thread and can take a while, so each step lands
/// in the device log next to the other diagnostics.
void unpackLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "unpack: %s\n", line.c_str());
    fclose(file);
}

/// libarchive reports English messages aimed at developers; map the frequent
/// ones to something a user can act on. Unknown errors keep the raw text.
std::string unpackErrorText(const std::string& error) {
    std::string lower = error;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });

    auto contains = [&lower](const char* needle) {
        return lower.find(needle) != std::string::npos;
    };

    if (contains("incomplete archive") || contains("truncated zip"))
        return brls::getStr("cloud/settings/unpack_err_incomplete");
    if (contains("passphrase") || contains("encrypted"))
        return brls::getStr("cloud/settings/unpack_err_encrypted");
    if (contains("decompression failed") || contains("truncated") ||
        contains("damaged") || contains("corrupt") ||
        contains("unexpected end") || contains("checksum"))
        return brls::getStr("cloud/settings/unpack_err_damaged");
    if (contains("no space") || contains("write error") ||
        contains("cannot write"))
        return brls::getStr("cloud/settings/unpack_err_nospace");
    if (contains("unsupported") || contains("not supported") ||
        contains("unknown compression"))
        return brls::getStr("cloud/settings/unpack_err_unsupported");
    if (contains("no such file") || contains("failed to open") ||
        contains("cannot open"))
        return brls::getStr("cloud/settings/unpack_err_open");
    return error;
}

std::string localBaseName(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string localParentOf(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string("/") : path.substr(0, slash);
}

std::string localJoin(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

bool localExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

std::string uniqueLocalDir(const std::string& base) {
    if (!localExists(base)) return base;
    for (int i = 2; i < 1000; i++) {
        std::string candidate = base + " (" + std::to_string(i) + ")";
        if (!localExists(candidate)) return candidate;
    }
    return base;
}

/// "photos.tar.gz" -> "photos", so the folder keeps the archive's name.
std::string archiveStem(const std::string& path) {
    std::string name = localBaseName(path);
    for (const char* suffix : {".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst",
                               ".tgz", ".tbz2", ".txz", ".zip", ".7z", ".rar",
                               ".tar", ".gz", ".bz2", ".xz", ".zst", ".iso"}) {
        const size_t length = std::string(suffix).size();
        if (name.size() > length &&
            name.compare(name.size() - length, length, suffix) == 0) {
            name.resize(name.size() - length);
            break;
        }
    }
    return name.empty() ? "unpacked" : name;
}

std::mutex g_unpackMutex;
bool g_unpacking = false;

void unpackArchive(const std::string& archivePath,
                   const std::string& outputDir, const std::string& password,
                   std::function<void()> onFinished);

/// Explains why a keyboard is about to appear and asks for the archive
/// password; defined below unpackArchive, which calls it after a passphrase
/// failure.
void askArchivePassword(const std::string& archivePath,
                        const std::string& outputDir);

/// Outcome card; Application::notify() is a no-op in this Borealis build, so
/// a toast would never show up.
void showUnpackInfo(const std::string& title, const std::string& message);

/// popActivity() unwinds asynchronously: for the frames of its transition the
/// page being left is still on the stack. Pushing or presenting anything during
/// that window tears the activity stack apart and crashes, so wait for it to
/// settle. The retry bound guarantees the wait cannot spin forever.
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

}  // namespace

bool isArchiveFile(const std::string& path) {
    std::string name = localBaseName(path);
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    for (const char* suffix : {".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst",
                               ".tgz", ".tbz2", ".txz", ".zip", ".7z", ".rar",
                               ".tar", ".gz", ".bz2", ".xz", ".zst", ".iso"}) {
        const size_t length = std::string(suffix).size();
        if (name.size() > length &&
            name.compare(name.size() - length, length, suffix) == 0)
            return true;
    }
    return false;
}

void unpackArchiveBeside(const std::string& archivePath,
                         std::function<void()> onFinished) {
    const std::string outputDir = uniqueLocalDir(
        localJoin(localParentOf(archivePath), archiveStem(archivePath)));
    unpackLog("extract beside " + archivePath + " -> " + outputDir);
    unpackArchive(archivePath, outputDir, std::string(), std::move(onFinished));
}

namespace {

/// Extracts in the background behind a cancellable card; encrypted archives
/// ask for the password and retry with it.
void unpackArchive(const std::string& archivePath,
                   const std::string& outputDir, const std::string& password,
                   std::function<void()> onFinished = nullptr) {
    {
        std::lock_guard<std::mutex> lock(g_unpackMutex);
        if (g_unpacking) {
            brls::Application::notify("cloud/settings/unpack_busy"_i18n);
            return;
        }
        g_unpacking = true;
    }
    unpackLog("start " + archivePath + " -> " + outputDir +
              (password.empty() ? "" : " (password)"));

    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/unpacking"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Label* detail = new brls::Label();
    detail->setText("0 B");
    detail->setFontSize(15);
    detail->setMarginTop(10);
    detail->setTextColor(theme["cloud/text_secondary"]);
    card->addView(detail);

    // Track + fill: a plain Box pair keeps the bar in the same theme colours
    // as the rest of the card without pulling in another widget.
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
    auto alive = std::make_shared<std::atomic<bool>>(true);
    auto abort = [cancelled, alive] {
        cancelled->store(true);
        alive->store(false);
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

    cpr::async([archivePath, outputDir, password, cancelled, alive, detail,
                fill, onFinished] {
        auto last = std::chrono::steady_clock::now();
        ArchiveExtractResult result = extractArchive(
            archivePath, outputDir, password,
            [cancelled] { return cancelled->load(); },
            [&](uint64_t bytes, uint64_t total, int files,
                const std::string&) {
                auto now = std::chrono::steady_clock::now();
                if (now - last < std::chrono::milliseconds(200)) return;
                last = now;
                std::string text = formatCacheBytes(bytes);
                if (total > 0)
                    text += " / " + formatCacheBytes(total);
                text += "  ·  " + std::to_string(files);
                const float percent =
                    total > 0 ? std::min(1.0f, (float)bytes / (float)total)
                              : 0.0f;
                brls::sync([alive, detail, fill, text, percent] {
                    if (!alive->load()) return;
                    detail->setText(text);
                    fill->setWidthPercentage(percent * 100.0f);
                    fill->invalidate();
                });
            });

        const bool stopped = cancelled->load();
        unpackLog("done ok=" + std::to_string(result.ok ? 1 : 0) + " files=" +
                  std::to_string(result.files) + " bytes=" +
                  std::to_string(result.bytes) + " err=" + result.error);
        brls::sync([alive, result, stopped, archivePath, outputDir,
                    onFinished] {
            {
                std::lock_guard<std::mutex> lock(g_unpackMutex);
                g_unpacking = false;
            }
            // Close the progress card first and only then react to the result,
            // so nothing is pushed or presented during its fade-out.
            const size_t base = brls::Application::getActivitiesStack().size();
            bool cardClosed = false;
            if (alive->load()) {
                alive->store(false);
                cardClosed = true;
                brls::Application::popActivity();
            }
            // The caller (SD card file manager) refreshes its listing first.
            if (onFinished) onFinished();
            // Toast-style notifications are not implemented in this Borealis
            // build, so every outcome is shown as a card once the progress
            // card has fully left the stack.
            const size_t settled = cardClosed ? base - 1 : base;
            if (result.ok) {
                const std::string message = brls::getStr(
                    "cloud/settings/unpack_done", result.files, outputDir);
                whenStackSettled(settled, [message] {
                    showUnpackInfo("cloud/settings/unpack_done_title"_i18n,
                                   message);
                });
                return;
            }
            if (stopped || result.error == "cancelled") {
                whenStackSettled(settled, [] {
                    showUnpackInfo(
                        "cloud/settings/unpack_done_title"_i18n,
                        "cloud/settings/unpack_cancelled"_i18n);
                });
                return;
            }
            if (result.error == "passphrase") {
                // The card has to be off the stack before the password card
                // appears: pushing during its fade-out corrupts the stack.
                whenStackSettled(settled, [archivePath, outputDir] {
                    askArchivePassword(archivePath, outputDir);
                });
                return;
            }
            const std::string message = brls::getStr(
                "cloud/settings/unpack_failed", unpackErrorText(result.error));
            whenStackSettled(settled, [message] {
                showUnpackInfo("cloud/settings/unpack_failed_title"_i18n,
                               message);
            });
        });
    });
}

/// Encrypted archive: say why a keyboard is coming instead of just opening it,
/// then collect the password and restart extraction.
void askArchivePassword(const std::string& archivePath,
                        const std::string& outputDir) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/unpack_encrypted"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    brls::Label* message = new brls::Label();
    message->setText("cloud/settings/unpack_password_hint"_i18n);
    message->setFontSize(13);
    message->setMarginTop(10);
    message->setTextColor(theme["cloud/text_secondary"]);
    card->addView(message);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::FLEX_END);
    actions->setWidthPercentage(100);
    actions->setMarginTop(22);

    actions->addView(
        new PillButton("cloud/files/action/cancel"_i18n, false,
                       [] { brls::Application::popActivity(); }));

    PillButton* enter = new PillButton(
        "cloud/settings/unpack_password_action"_i18n, false,
        [archivePath, outputDir] {
            // swkbdShow() blocks the UI and hands back its text inside this
            // handler, so the card leaves the stack first, the keyboard opens
            // on a settled stack, and extraction restarts a frame later.
            const size_t base =
                brls::Application::getActivitiesStack().size();
            brls::Application::popActivity();
            whenStackSettled(base - 1, [archivePath, outputDir] {
                brls::Application::getImeManager()->openForText(
                    [archivePath, outputDir](std::string typed) {
                        if (typed.empty()) {
                            brls::Application::notify(
                                "cloud/settings/unpack_cancelled"_i18n);
                            return;
                        }
                        brls::sync([archivePath, outputDir, typed] {
                            unpackArchive(archivePath, outputDir, typed);
                        });
                    },
                    "cloud/settings/unpack_password"_i18n, "", 64);
            });
        });
    enter->dropTrailingMargin();
    actions->addView(enter);
    card->addView(actions);
    presentPopup(card, enter);
}

/// Single-button result card, reused for success, failure and cancellation.
void showUnpackInfo(const std::string& title, const std::string& message) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);

    brls::Label* titleLabel = new brls::Label();
    titleLabel->setText(title);
    titleLabel->setFontSize(19);
    titleLabel->setHeight(24);
    titleLabel->setTextColor(theme["cloud/text"]);
    card->addView(titleLabel);

    brls::Label* messageLabel = new brls::Label();
    messageLabel->setText(message);
    messageLabel->setFontSize(13);
    messageLabel->setMarginTop(10);
    messageLabel->setTextColor(theme["cloud/text_secondary"]);
    card->addView(messageLabel);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::FLEX_END);
    actions->setWidthPercentage(100);
    actions->setMarginTop(22);

    PillButton* ok = new PillButton("cloud/settings/unpack_ok"_i18n, false,
                                    [] { brls::Application::popActivity(); });
    ok->dropTrailingMargin();
    actions->addView(ok);
    card->addView(actions);
    presentPopup(card, ok);
}

/// Errors coming from the backup / share modules are i18n keys; extraction
/// errors are plain library text and are shown as-is.
std::string backupErrorText(const std::string& error) {
    if (error.rfind("cloud/", 0) == 0) return brls::getStr(error);
    return error;
}

/// Share address + QR + PIN, so a phone can join without typing the IP.
void showShareInfo(const std::string& url) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);
    card->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/share_title"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    // The QR embeds the PIN so scanning lands straight in the share; the
    // address label keeps the plain url for manual entry.
    const std::string pin = SdShare::pin();
    std::string qrContent = url;
    if (!pin.empty()) qrContent += "/?pin=" + pin;

    QrView* qr = new QrView();
    qr->setWidth(220);
    qr->setHeight(220);
    qr->setMarginTop(16);
    qr->setContent(qrContent);
    card->addView(qr);

    brls::Label* address = new brls::Label();
    address->setText(url);
    address->setFontSize(17);
    address->setMarginTop(14);
    address->setTextColor(theme["cloud/text"]);
    address->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    card->addView(address);

    brls::Label* pinLabel = new brls::Label();
    pinLabel->setText(brls::getStr("cloud/settings/share_info_pin", pin));
    pinLabel->setFontSize(14);
    pinLabel->setMarginTop(8);
    pinLabel->setTextColor(theme["cloud/text_secondary"]);
    pinLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    card->addView(pinLabel);

    brls::Label* note = new brls::Label();
    note->setText("cloud/settings/share_info_note"_i18n);
    note->setFontSize(13);
    note->setLineHeight(1.4f);
    note->setSingleLine(false);
    note->setWidthPercentage(100);
    note->setMarginTop(14);
    note->setTextColor(theme["cloud/text_secondary"]);
    card->addView(note);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::CENTER);
    actions->setWidthPercentage(100);
    actions->setMarginTop(20);

    PillButton* ok = new PillButton("cloud/settings/unpack_ok"_i18n, false,
                                    [] { brls::Application::popActivity(); });
    ok->dropTrailingMargin();
    actions->addView(ok);
    card->addView(actions);
    presentPopup(card, ok);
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

    // A share enabled in a previous session must come back when the app was
    // restarted; create the listener before the rows read its address.
    if (config.getBool("share.enabled", false) &&
        !SdShare::instance().running()) {
        std::string error;
        SdShare::instance().start(error);
    }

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
#ifdef NXKIT_WITH_MPV
            // Picked up by the next playback: mpv keeps the decoder it opened,
            // and recreating it mid-playback on a 4K file is what crashed.
            nxkit::MPVCore::HARDWARE_DEC = value;
#endif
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
#ifdef NXKIT_WITH_MPV
            // Same as the toggle above: the next playback opens the decoder
            // with this method.
            nxkit::MPVCore::PLAYER_HWDEC_METHOD = kHwdecMethods[choice];
#endif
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
    playback->addView(divider());

    playback->addView(new ToggleRow(
        "cloud/settings/autoplay"_i18n,
        "cloud/settings/autoplay_detail"_i18n,
        config.getBool("player.autoplay", true), [](bool value) {
            writeBool("player.autoplay", value);
        }));

    content->addView(playback);

    // --- Local files --------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_local"_i18n));

    brls::Box* localFiles = card();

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
    localFiles->addView(cacheRow);
    localFiles->addView(divider());
    localFiles->addView(
        new ActionRow("cloud/settings/screenshot"_i18n, "", [] {
            brls::Application::pushActivity(new ScreenshotPage());
        }));
    localFiles->addView(divider());
    localFiles->addView(new ActionRow("cloud/settings/sdcard"_i18n, "", [] {
        brls::Application::pushActivity(new SdFilePage());
    }));
    content->addView(localFiles);

    // --- SD card sharing ----------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_share"_i18n));

    brls::Box* sharing = card();

    ActionRow* addressRow = new ActionRow(
        "cloud/settings/share_address"_i18n,
        SdShare::instance().running()
            ? SdShare::instance().url()
            : std::string("cloud/settings/share_off"_i18n),
        nullptr);
    addressRow->setCallback([addressRow] {
        const std::string url = SdShare::instance().url();
        if (url.empty()) {
            showUnpackInfo("cloud/settings/share_title"_i18n,
                           "cloud/settings/share_disabled"_i18n);
            return;
        }
        showShareInfo(url);
    });

    sharing->addView(new ToggleRow(
        "cloud/settings/share_enabled"_i18n,
        "cloud/settings/share_enabled_detail"_i18n,
        config.getBool("share.enabled", false),
        [addressRow](bool value) {
            writeBool("share.enabled", value);
            if (value) {
                std::string error;
                if (SdShare::instance().start(error)) {
                    addressRow->setValue(SdShare::instance().url());
                } else {
                    writeBool("share.enabled", false);
                    addressRow->setValue(
                        brls::getStr("cloud/settings/share_off"));
                    showUnpackInfo(brls::getStr("cloud/settings/share_title"),
                                   backupErrorText(error));
                }
            } else {
                SdShare::instance().stop();
                addressRow->setValue(brls::getStr("cloud/settings/share_off"));
            }
        }));
    sharing->addView(divider());
    sharing->addView(addressRow);

    ActionRow* pinRow = new ActionRow(
        "cloud/settings/share_pin"_i18n,
        SdShare::pin().empty()
            ? std::string("cloud/settings/share_pin_none"_i18n)
            : brls::getStr("cloud/settings/share_pin_set", SdShare::pin()),
        nullptr);
    pinRow->setCallback([pinRow] {
        brls::Application::getImeManager()->openForText(
            [pinRow](std::string typed) {
                SdShare::setPin(typed);
                pinRow->setValue(
                    SdShare::pin().empty()
                        ? brls::getStr("cloud/settings/share_pin_none")
                        : brls::getStr("cloud/settings/share_pin_set",
                                       SdShare::pin()));
            },
            brls::getStr("cloud/settings/share_pin_hint"), "", 4);
    });
    sharing->addView(divider());
    sharing->addView(pinRow);

    content->addView(sharing);

    // --- Live TV ------------------------------------------------------------
    // Hidden from the settings page for now: TvPage and the LAN /tv entry stay
    // compiled in, only the two rows that expose them are switched off. Flip
    // the guard below back to 1 to bring the section back.
#if 0
    content->addView(sectionLabel("cloud/settings/section_tv"_i18n));

    brls::Box* liveTv = card();

    // "Watch TV" is only offered once a source is set; saving one appends the
    // row, so the card stays single-row for users who never touched IPTV.
    auto watchRowFactory = [] {
        return new ActionRow("cloud/settings/tv_watch"_i18n, "", [] {
            brls::Application::pushActivity(new TvPage());
        });
    };

    ActionRow* tvSourceRow = new ActionRow(
        "cloud/settings/tv_source"_i18n,
        iptvSource().empty()
            ? std::string("cloud/settings/tv_source_unset"_i18n)
            : iptvSource(),
        nullptr);
    liveTv->addView(tvSourceRow);

    auto watchShown = std::make_shared<bool>(false);
    if (!iptvSource().empty()) {
        *watchShown = true;
        liveTv->addView(divider());
        liveTv->addView(watchRowFactory());
    }

    tvSourceRow->setCallback([tvSourceRow, liveTv, watchShown, watchRowFactory] {
        brls::Application::getImeManager()->openForText(
            [tvSourceRow, liveTv, watchShown, watchRowFactory](
                std::string typed) {
                // iptvSetSource() trims and drops the cached playlist, so the
                // next open fetches the new list.
                iptvSetSource(typed);
                const std::string source = iptvSource();
                brls::sync([tvSourceRow, liveTv, watchShown, watchRowFactory,
                            source] {
                    tvSourceRow->setValue(
                        source.empty()
                            ? brls::getStr("cloud/settings/tv_source_unset")
                            : source);
                    if (!source.empty() && !*watchShown) {
                        *watchShown = true;
                        liveTv->addView(divider());
                        liveTv->addView(watchRowFactory());
                    }
                    // Application::notify() is a no-op here, so the hint is a
                    // one-button card like the other results.
                    showUnpackInfo(brls::getStr("cloud/settings/tv_source"),
                                   brls::getStr("cloud/tv/source_saved"));
                });
            },
            brls::getStr("cloud/settings/tv_source"), "", 512, iptvSource());
    });

    content->addView(liveTv);
#endif

    // --- General ------------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_general"_i18n));

    brls::Box* general = card();
    general->addView(new ToggleRow(
        "cloud/settings/status_bar"_i18n,
        "cloud/settings/status_bar_detail"_i18n,
        config.getBool("ui.status_bar", true), [](bool value) {
            writeBool("ui.status_bar", value);
        }));
    general->addView(divider());
    general->addView(new ToggleRow(
        "cloud/settings/boot_splash"_i18n,
        "cloud/settings/boot_splash_detail"_i18n,
        config.getBool("ui.boot_splash", true), [](bool value) {
            writeBool("ui.boot_splash", value);
        }));
    general->addView(divider());
    general->addView(new ToggleRow(
        "cloud/settings/auto_time_sync"_i18n,
        "cloud/settings/auto_time_sync_detail"_i18n,
        config.getBool("ui.auto_time_sync", true), [](bool value) {
            writeBool("ui.auto_time_sync", value);
        }));
    general->addView(divider());
    general->addView(new ToggleRow(
        "cloud/settings/perf_overlay"_i18n,
        "cloud/settings/perf_overlay_detail"_i18n,
        perfOverlayEnabled(), [](bool value) {
            setPerfOverlayEnabled(value);
            writeBool("ui.perf_overlay", value);
        }));
#ifdef BUILTIN_NSP
    general->addView(divider());
    general->addView(new ActionRow("cloud/profile/desktop"_i18n, "", [] {
        installDesktopIcon();
    }));
#endif

    // Updates and the config backup are one-off maintenance actions, so they
    // sit with the other general options instead of sections of their own.
    general->addView(divider());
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
    general->addView(updateRow);

    general->addView(divider());
    general->addView(new ActionRow(
        "cloud/settings/backup_export"_i18n, "", [] {
            const ConfigBackupResult result =
                exportConfigBackup(configBackupPath());
            if (!result.ok) {
                showUnpackInfo(
                    brls::getStr("cloud/settings/backup_title"),
                    backupErrorText(result.error));
                return;
            }
            showUnpackInfo(
                brls::getStr("cloud/settings/backup_title"),
                brls::getStr("cloud/settings/backup_export_done",
                             result.path) +
                    "\n" + brls::getStr("cloud/settings/backup_warn"));
        }));

    general->addView(divider());
    general->addView(new ActionRow(
        "cloud/settings/backup_import"_i18n, "",
        [alive = this->alive] {
            brls::Application::pushActivity(new LocalFilePickerPage(
                [alive](const std::vector<std::string>& paths) {
                    if (paths.empty()) return;
                    const std::string path = paths[0];
                    brls::Dialog* dialog = new brls::Dialog(
                        "cloud/settings/backup_import_confirm"_i18n);
                    dialog->addButton("cloud/files/action/cancel"_i18n,
                                      [] {});
                    dialog->addButton(
                        "cloud/settings/backup_import_action"_i18n,
                        [path, alive] {
                            cpr::async([path, alive] {
                                const ConfigBackupResult result =
                                    importConfigBackup(path);
                                brls::sync([alive, result] {
                                    if (!*alive) return;
                                    if (result.ok) {
                                        // Saved accounts came back with the
                                        // config: rebuild the share list and
                                        // the badge on the UI thread.
                                        ConnectionStore::instance().reload();
                                        DriveManager::instance()
                                            .reloadConnections();
                                        refreshProviderBadge();
                                        showUnpackInfo(
                                            brls::getStr(
                                                "cloud/settings/backup_title"),
                                            brls::getStr(
                                                "cloud/settings/"
                                                "backup_import_done",
                                                result.path));
                                    } else
                                        showUnpackInfo(
                                            brls::getStr(
                                                "cloud/settings/backup_title"),
                                            backupErrorText(result.error));
                                });
                            });
                        });
                    dialog->open();
                },
                configBackupDirectory(), "", "", true));
        }));

    content->addView(general);

    // --- Game saves ---------------------------------------------------------
    content->addView(sectionLabel("cloud/settings/section_saves"_i18n));

    brls::Box* saves = card();
    saves->addView(new ActionRow(
        "cloud/settings/save_backup"_i18n, "", [] {
            brls::Application::pushActivity(new SaveBackupPage());
        }));
    content->addView(saves);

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

    // Background music keeps playing here: show the "now playing" pill.
    attachNowPlayingOverlay(root);
    attachPerfOverlay(root);

    return root;
}

SettingsPage::~SettingsPage() { *this->alive = false; }

}  // namespace cloud
