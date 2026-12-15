//
// cloud: game save backup page (local archives + cloud copies).
//

#include "cloud/pages/save_backup_page.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <utility>

#include <cpr/async.h>
#include <cpr/cpr.h>

#include <borealis/core/thread.hpp>

#include "cloud/drive/download_manager.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/pages/file_list_page.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// Temporary on-device diagnostics for the save backup page.
void pageLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/save_debug.log", "a");
#else
    FILE* file = fopen("/tmp/save_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "page: %s\n", line.c_str());
    fflush(file);
    fclose(file);
}

const char* const kDirKey = "save.dir";
const char* const kDirNameKey = "save.dirName";
const char* const kProviderKey = "save.provider";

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

std::string timeStamp() {
    const time_t now = time(nullptr);
    struct tm parts {};
    localtime_r(&now, &parts);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &parts);
    return buffer;
}

bool startsWith(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

/// "Name: value" lines, CRLF separated, as the providers hand them out.
cpr::Header parseHeaderBlock(const std::string& block) {
    cpr::Header headers;
    size_t pos = 0;
    while (pos < block.size()) {
        size_t end = block.find('\n', pos);
        std::string line = block.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? block.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        const size_t first = value.find_first_not_of(" \t");
        value = first == std::string::npos ? std::string() : value.substr(first);
        if (!name.empty() && !value.empty()) headers[name] = value;
    }
    return headers;
}

/// Streams one archive to the SD card. Cloud backups are a few MB, so this
/// runs inline on the caller's worker thread.
bool downloadToFile(const std::string& url, const std::string& headers,
                    const std::string& path) {
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;

    cpr::Session session;
    session.SetUrl(cpr::Url{url});
    session.SetOption(parseHeaderBlock(headers));
    session.SetOption(cpr::ConnectTimeout{20000});
    session.SetOption(cpr::Redirect{true});
    nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
    session.SetOption(cpr::VerifySsl{false});
#endif
    session.SetWriteCallback(cpr::WriteCallback(
        [file](std::string data, intptr_t) -> bool {
            if (data.empty()) return true;
            return fwrite(data.data(), 1, data.size(), file) == data.size();
        }));

    const cpr::Response response = session.Get();
    fclose(file);
    return response.status_code >= 200 && response.status_code < 300;
}

}  // namespace

/// One title in the list: name, save size and backup state.
class SaveRow : public brls::Box {
public:
    SaveRow(size_t index, const GameSave& save,
            std::function<void(size_t)> onActions,
            std::function<void(size_t)> onBackup)
        : index(index),
          onActions(std::move(onActions)),
          onBackup(std::move(onBackup)) {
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

        brls::Box* text = new brls::Box(brls::Axis::COLUMN);
        text->setGrow(1);
        text->setJustifyContent(brls::JustifyContent::CENTER);

        this->titleLabel = new brls::Label();
        this->titleLabel->setFontSize(17);
        this->titleLabel->setTextColor(theme["cloud/text"]);
        this->titleLabel->setHeight(22);
        this->titleLabel->setSingleLine(true);
        text->addView(this->titleLabel);

        this->detailLabel = new brls::Label();
        this->detailLabel->setFontSize(13);
        this->detailLabel->setTextColor(theme["cloud/text_secondary"]);
        this->detailLabel->setHeight(17);
        this->detailLabel->setMarginTop(4);
        this->detailLabel->setSingleLine(true);
        text->addView(this->detailLabel);
        this->addView(text);

        this->stateLabel = new brls::Label();
        this->stateLabel->setFontSize(13);
        this->stateLabel->setTextColor(theme["cloud/text_secondary"]);
        this->stateLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
        this->addView(this->stateLabel);

        this->registerAction(
            "cloud/save/action_title"_i18n, brls::BUTTON_A,
            [this](brls::View*) {
                if (this->onActions) this->onActions(this->index);
                return true;
            });
        this->registerAction(
            "cloud/save/backup"_i18n, brls::BUTTON_Y,
            [this](brls::View*) {
                if (this->onBackup) this->onBackup(this->index);
                return true;
            });

        this->update(save);
        this->refreshStyle();
    }

    void update(const GameSave& save) {
        this->titleLabel->setText(save.title);
        this->detailLabel->setText(brls::getStr(
            "cloud/save/size", formatSize(save.size)));
        this->stateLabel->setText(
            save.backupPath.empty()
                ? brls::getStr("cloud/save/no_backup")
                : brls::getStr("cloud/save/backed_up",
                               formatSize(save.backupSize)));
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

    size_t index;
    std::function<void(size_t)> onActions;
    std::function<void(size_t)> onBackup;
    brls::Label* titleLabel = nullptr;
    brls::Label* detailLabel = nullptr;
    brls::Label* stateLabel = nullptr;
};

SaveBackupPage::~SaveBackupPage() { *this->alive = false; }

brls::View* SaveBackupPage::createContentView() {
    // One file per attempt keeps the log readable.
#ifdef __SWITCH__
    unlink("sdmc:/switch/nxkit/save_debug.log");
#else
    unlink("/tmp/save_debug.log");
#endif
    pageLog("create start");
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(26, 40, 20, 40);
    root->setBackgroundColor(theme["cloud/bg"]);

    // Fixed height on purpose: the title row must never be squeezed by the
    // list below or read as its first entry.
    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::CENTER);
    header->setHeight(44);
    header->setMarginBottom(6);

    brls::Label* title = new brls::Label();
    title->setText("cloud/save/title"_i18n);
    title->setFontSize(30);
    title->setHeight(44);
    title->setTextColor(theme["cloud/text"]);
    header->addView(title);

    this->countLabel = new brls::Label();
    this->countLabel->setFontSize(14);
    this->countLabel->setHeight(20);
    this->countLabel->setTextColor(theme["cloud/text_secondary"]);
    this->countLabel->setGrow(1);
    this->countLabel->setMarginLeft(16);
    this->countLabel->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    header->addView(this->countLabel);
    root->addView(header);

    // Hairline between the page title and the list.
    brls::Box* divider = new brls::Box(brls::Axis::ROW);
    divider->setHeight(1);
    divider->setMarginBottom(10);
    divider->setBackgroundColor(theme["cloud/border"]);
    root->addView(divider);

    brls::Label* subtitle = new brls::Label();
    subtitle->setText("cloud/save/subtitle"_i18n);
    subtitle->setFontSize(14);
    subtitle->setWidthPercentage(100);
    subtitle->setTextColor(theme["cloud/text_secondary"]);
    subtitle->setMarginBottom(12);
    root->addView(subtitle);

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

    this->cloudDirLabel = new brls::Label();
    this->cloudDirLabel->setFontSize(14);
    this->cloudDirLabel->setTextColor(theme["cloud/text_secondary"]);
    bar->addView(this->cloudDirLabel);
    this->updateCloudBar();

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/save/hint"_i18n);
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    bar->addView(hint);
    root->addView(bar);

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
        "cloud/save/backup_all"_i18n, brls::BUTTON_X,
        [this](brls::View*) {
            this->backupAll();
            return true;
        });

    this->load();
    pageLog("create done");
    attachNowPlayingOverlay(root);
    return root;
}

void SaveBackupPage::load() {
    if (this->busy) return;
    this->busy = true;
    brls::Theme theme = brls::Application::getTheme();
    this->listBox->clearViews();
    this->rows.clear();

    brls::Label* loading = new brls::Label();
    loading->setText("cloud/save/loading"_i18n);
    loading->setFontSize(16);
    loading->setTextColor(theme["cloud/text_secondary"]);
    loading->setMarginTop(12);
    this->listBox->addView(loading);

    auto alive = this->alive;
    pageLog("load: spawn");
    // Worker pool of cpr, like the rest of the app: plain std::thread stacks
    // are too small for the libnx service calls the listing makes.
    cpr::async([this, alive] {
        pageLog("load: worker start");
        std::vector<GameSave> saves = listGameSaves();
        pageLog("load: worker done n=" + std::to_string((long long)saves.size()));
        brls::sync([this, alive, saves] {
            if (!*alive) return;
            this->busy = false;
            this->saves = saves;
            pageLog("load: rebuild");
            this->rebuild();
        });
    });
}

void SaveBackupPage::rebuild() {
    brls::Theme theme = brls::Application::getTheme();
    pageLog("rebuild n=" + std::to_string((long long)this->saves.size()));

    brls::View* focused = brls::Application::getCurrentFocus();
    if (focused && focused->getParent() == this->listBox) {
        this->listBox->setLastFocusedView(nullptr);
        brls::Application::giveFocus(this->scrollFrame);
    }
    this->listBox->clearViews();
    this->rows.clear();

    brls::View* firstFocus = nullptr;
    if (this->saves.empty()) {
        brls::Label* empty = new brls::Label();
        empty->setText("cloud/save/empty"_i18n);
        empty->setFontSize(16);
        empty->setTextColor(theme["cloud/text_secondary"]);
        empty->setMarginTop(12);
        empty->setFocusable(true);
        empty->setHideHighlight(true);
        empty->setWidthPercentage(100);
        this->listBox->addView(empty);
        firstFocus = empty;
    } else {
        for (size_t i = 0; i < this->saves.size(); i++) {
            SaveRow* row = new SaveRow(
                i, this->saves[i],
                [this](size_t index) { this->openActions(index); },
                [this](size_t index) { this->backup(index); });
            this->rows.push_back(row);
            this->listBox->addView(row);
            if (!firstFocus) firstFocus = row;
        }
    }

    if (this->countLabel)
        this->countLabel->setText(brls::getStr(
            "cloud/save/count", (int)this->saves.size()));

    if (this->scrollFrame) {
        this->scrollFrame->setContentOffsetY(0, false);
        this->scrollFrame->invalidate();
    }
    if (firstFocus) brls::Application::giveFocus(firstFocus);
}

void SaveBackupPage::updateRow(size_t index) {
    if (index >= this->rows.size() || index >= this->saves.size()) return;
    GameSave& save = this->saves[index];
    save.backupPath = saveArchivePath(save, SaveSlot::Latest);
    save.backupSize = 0;
    if (!save.backupPath.empty()) {
        struct stat info {};
        if (stat(save.backupPath.c_str(), &info) == 0)
            save.backupSize = (uint64_t)info.st_size;
    }
    this->rows[index]->update(save);
}

void SaveBackupPage::openActions(size_t index) {
    if (index >= this->saves.size()) return;
    const GameSave save = this->saves[index];

    struct Action {
        enum Kind { Backup, RestoreLatest, RestorePrev, Upload, Download } kind;
    };
    std::vector<std::string> options;
    std::vector<Action> actions;

    options.push_back(brls::getStr("cloud/save/backup"));
    actions.push_back({Action::Backup});
    if (!saveArchivePath(save, SaveSlot::Latest).empty()) {
        options.push_back(brls::getStr("cloud/save/restore"));
        actions.push_back({Action::RestoreLatest});
    }
    if (!saveArchivePath(save, SaveSlot::Previous).empty()) {
        options.push_back(brls::getStr("cloud/save/restore_prev"));
        actions.push_back({Action::RestorePrev});
    }
    // Cloud copies are always offered: without a target folder the choice asks
    // for one, so the feature is not hidden before the first upload.
    options.push_back(brls::getStr("cloud/save/upload"));
    actions.push_back({Action::Upload});
    options.push_back(brls::getStr("cloud/save/download"));
    actions.push_back({Action::Download});

    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        save.title, options, [choice](int selected) { *choice = selected; }, 0,
        [this, choice, actions, index](int) {
            const int selected = *choice;
            if (selected < 0 || selected >= (int)actions.size()) return;
            switch (actions[selected].kind) {
                case Action::Backup: this->backup(index); break;
                case Action::RestoreLatest:
                    this->restore(index, SaveSlot::Latest);
                    break;
                case Action::RestorePrev:
                    this->restore(index, SaveSlot::Previous);
                    break;
                case Action::Upload: this->uploadToOne(index); break;
                case Action::Download: this->restoreFromCloud(index); break;
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void SaveBackupPage::backup(size_t index) {
    if (index >= this->saves.size() || this->busy) return;
    const GameSave save = this->saves[index];
    this->runAsync("cloud/save/working_backup",
                   [save]() -> std::string {
                       const SaveBackupResult result = exportGameSave(save);
                       return result.ok ? std::string() : result.error;
                   },
                   [this, index, save] {
                       this->updateRow(index);
                       this->showToast(
                           brls::getStr("cloud/save/backup_done", save.title),
                           false);
                   });
}

void SaveBackupPage::restore(size_t index, SaveSlot slot) {
    if (index >= this->saves.size() || this->busy) return;
    const GameSave save = this->saves[index];
    const bool previous = slot == SaveSlot::Previous;

    brls::Dialog* dialog = new brls::Dialog(
        brls::getStr("cloud/save/restore_confirm", save.title));
    dialog->addButton("cloud/files/action/cancel"_i18n, [] {});
    dialog->addButton("cloud/save/restore_action"_i18n, [this, index, save, previous] {
        this->runAsync(
            "cloud/save/working_restore",
            [save, previous]() -> std::string {
                const SaveBackupResult result = importGameSave(
                    save, previous ? SaveSlot::Previous : SaveSlot::Latest);
                return result.ok ? std::string() : result.error;
            },
            [this] {
                this->showToast("cloud/save/restore_done"_i18n, false);
            });
    });
    dialog->setCancelable(true);
    dialog->open();
}

void SaveBackupPage::backupAll() {
    if (this->saves.empty() || this->busy) return;
    const std::vector<GameSave> saves = this->saves;
    this->runAsync("cloud/save/working_backup",
                   [saves]() -> std::string {
                       int done = 0;
                       for (const GameSave& save : saves) {
                           const SaveBackupResult result = exportGameSave(save);
                           if (result.ok) done++;
                       }
                       return done == 0 ? std::string("cloud/save/err_empty")
                                        : std::string();
                   },
                   [this, saves] {
                       this->load();
                       this->showToast(
                           brls::getStr("cloud/save/backup_all_done",
                                        (int)saves.size()),
                           false);
                   });
}

std::string SaveBackupPage::cloudProviderId() const {
    return nxkit::Config::instance().getString(kProviderKey);
}

void SaveBackupPage::updateCloudBar() {
    if (!this->cloudDirLabel) return;
    const std::string dirName =
        nxkit::Config::instance().getString(kDirNameKey);
    const bool ready = this->cloudProvider() != nullptr;
    this->cloudDirLabel->setText(brls::getStr(
        "cloud/save/cloud_dir",
        dirName.empty() || !ready ? brls::getStr("cloud/save/cloud_none")
                                  : dirName));
}

std::shared_ptr<DriveProvider> SaveBackupPage::cloudProvider() const {
    const std::string id = this->cloudProviderId();
    if (id.empty()) return nullptr;
    std::shared_ptr<DriveProvider> provider =
        DriveManager::instance().find(id);
    if (!provider || !provider->isLoggedIn()) return nullptr;
    return provider;
}

void SaveBackupPage::chooseCloudDir(std::function<void()> done) {
    auto provider = DriveManager::instance().current();
    if (!provider || !provider->isLoggedIn()) {
        this->showToast("cloud/save/cloud_login"_i18n, true);
        return;
    }
    const std::string providerId = provider->id();
    brls::Application::pushActivity(new brls::Activity(new FileListPage(
        [this, done, providerId](const std::string& dirId,
                                 const std::string& dirName) {
            if (!*this->alive) return;
            auto& config = nxkit::Config::instance();
            config.setString(kProviderKey, providerId);
            config.setString(kDirKey, dirId);
            config.setString(kDirNameKey, dirName);
            config.save();
            this->updateCloudBar();
            if (done) done();
        })));
}

void SaveBackupPage::uploadToOne(size_t index) {
    if (index >= this->saves.size() || this->busy) return;

    auto provider = this->cloudProvider();
    const std::string dirId = nxkit::Config::instance().getString(kDirKey);
    if (!provider || dirId.empty()) {
        // Without a destination the first upload also asks for the folder.
        this->chooseCloudDir([this, index] { this->uploadToOne(index); });
        return;
    }
    if (!provider->supportsUpload()) {
        this->showToast("cloud/save/cloud_unsupported"_i18n, true);
        return;
    }
    if (this->saves[index].backupPath.empty()) {
        // Cloud copies are made from the local archive, so create one first.
        const GameSave save = this->saves[index];
        this->runAsync("cloud/save/working_backup",
                       [save]() -> std::string {
                           const SaveBackupResult result = exportGameSave(save);
                           return result.ok ? std::string() : result.error;
                       },
                       [this, index] {
                           this->updateRow(index);
                           this->uploadToOne(index);
                       });
        return;
    }

    const GameSave save = this->saves[index];
    const std::string local = saveArchivePath(save, SaveSlot::Latest);
    const std::string name = save.titleId + "-" + timeStamp() + ".zip";
    auto alive = this->alive;
    // Goes through the transfer queue, so the copy also shows up in the
    // transfer list and keeps running when the page is left.
    this->showToast("cloud/upload/queued"_i18n, false);
    DownloadManager::instance().upload(
        provider, dirId, local, name, [this, alive](bool ok) {
            if (!*alive) return;
            this->showToast(ok ? "cloud/save/upload_done"_i18n
                               : "cloud/upload/msg_failed"_i18n,
                            !ok);
        });
}

void SaveBackupPage::restoreFromCloud(size_t index) {
    if (index >= this->saves.size() || this->busy) return;
    auto provider = this->cloudProvider();
    const std::string dirId = nxkit::Config::instance().getString(kDirKey);
    if (!provider || dirId.empty()) {
        this->chooseCloudDir([this, index] { this->restoreFromCloud(index); });
        return;
    }

    const GameSave save = this->saves[index];
    const std::string prefix = save.titleId + "-";
    auto alive = this->alive;
    this->showToast("cloud/save/downloading"_i18n, false);
    provider->listFiles(
        dirId, 1, 200,
        [this, alive, provider, save, prefix](const std::vector<DriveFile>& files,
                                              int, const std::string& error) {
            if (!*alive) return;
            if (!error.empty()) {
                brls::sync([this, alive, error] {
                    if (*alive) this->showToast(error, true);
                });
                return;
            }
            // Names carry a timestamp, so the last match is the newest copy.
            std::string newestId;
            std::string newestName;
            for (const DriveFile& file : files) {
                if (file.isDir) continue;
                if (!startsWith(file.name, prefix)) continue;
                if (file.name > newestName) {
                    newestName = file.name;
                    newestId = file.id;
                }
            }
            if (newestId.empty()) {
                brls::sync([this, alive] {
                    if (*alive)
                        this->showToast("cloud/save/no_cloud_backup"_i18n,
                                        true);
                });
                return;
            }
            provider->downloadInfo(
                newestId,
                [this, alive, save](const std::string& url,
                                    const std::string& headers,
                                    const std::string& downloadError) {
                    if (!*alive) return;
                    if (!downloadError.empty() || url.empty()) {
                        const std::string reason = downloadError.empty()
                                                       ? "cloud/save/net_failed"
                                                       : downloadError;
                        brls::sync([this, alive, reason] {
                            if (*alive) this->showToast(reason, true);
                        });
                        return;
                    }
                    cpr::async([this, alive, save, url, headers] {
                        const std::string local =
                            nxkit::dataPath("save_cloud.zip");
                        std::string reason;
                        if (!downloadToFile(url, headers, local)) {
                            reason = "cloud/save/net_failed";
                        } else {
                            const SaveBackupResult result =
                                importGameSaveArchive(save, local);
                            if (!result.ok) reason = result.error;
                        }
                        unlink(local.c_str());
                        brls::sync([this, alive, reason] {
                            if (!*alive) return;
                            if (!reason.empty()) {
                                this->showToast(reason, true);
                                return;
                            }
                            this->showToast("cloud/save/restore_done"_i18n,
                                            false);
                        });
                    });
                });
        });
}

void SaveBackupPage::runAsync(const std::string& busyText,
                              std::function<std::string()> work,
                              std::function<void()> done) {
    if (this->busy) return;
    this->busy = true;
    this->showToast(brls::getStr(busyText), false);

    auto alive = this->alive;
    cpr::async([this, alive, work, done] {
        const std::string error = work();
        brls::sync([this, alive, error, done] {
            if (!*alive) return;
            this->busy = false;
            if (!error.empty()) {
                this->showToast(error, true);
                return;
            }
            if (done) done();
        });
    });
}

void SaveBackupPage::showToast(const std::string& text, bool error) {
    if (!this->toastHost || !this->toastLabel || text.empty()) return;
    // Messages coming from the backup module are i18n keys, everything else
    // is already user-readable (provider or curl errors).
    this->toastLabel->setText(text.rfind("cloud/", 0) == 0 ? brls::getStr(text)
                                                           : text);
    this->toastLabel->setTextColor(error ? nvgRGB(255, 138, 128)
                                         : nvgRGB(255, 255, 255));
    this->toastHost->setVisibility(brls::Visibility::VISIBLE);

    const int token = ++this->toastToken;
    auto alive = this->alive;
    brls::delay(2600, [this, alive, token] {
        if (!*alive) return;
        if (token != this->toastToken) return;
        this->toastHost->setVisibility(brls::Visibility::GONE);
    });
}

}  // namespace cloud
