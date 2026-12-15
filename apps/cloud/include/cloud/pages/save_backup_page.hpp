//
// cloud: game save backup page (local archives + cloud copies).
//

#pragma once

#include <borealis.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"
#include "cloud/util/save_backup.hpp"

namespace cloud {

class SaveRow;

/// Lists every title that has save data on the console and backs it up into a
/// zip on the SD card or in a drive folder. A restore replaces the live save
/// data, so the row menu asks for confirmation first.
class SaveBackupPage : public brls::Activity {
public:
    ~SaveBackupPage() override;

    brls::View* createContentView() override;

private:
    void load();
    void rebuild();
    void openActions(size_t index);
    void backup(size_t index);
    void restore(size_t index, SaveSlot slot);
    void uploadToOne(size_t index);
    void restoreFromCloud(size_t index);
    void backupAll();
    /// Picks the drive folder used for cloud backups, then runs `done`.
    void chooseCloudDir(std::function<void()> done);
    void updateRow(size_t index);
    /// Rewrites the bottom bar with the folder cloud backups go to.
    void updateCloudBar();

    /// Runs `work` on a worker thread. A non-empty return value is shown as an
    /// error; otherwise `done` runs on the UI thread.
    void runAsync(const std::string& busyText,
                  std::function<std::string()> work,
                  std::function<void()> done);
    void showToast(const std::string& text, bool error);

    /// Id of the drive the backups belong to ("" when it disappeared).
    std::string cloudProviderId() const;
    std::shared_ptr<DriveProvider> cloudProvider() const;

    std::vector<GameSave> saves;
    std::vector<SaveRow*> rows;

    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Label* countLabel = nullptr;
    brls::Label* cloudDirLabel = nullptr;
    brls::Box* toastHost = nullptr;
    brls::Label* toastLabel = nullptr;

    bool busy = false;
    int toastToken = 0;
    std::shared_ptr<std::atomic<bool>> alive =
        std::make_shared<std::atomic<bool>>(true);
};

}  // namespace cloud
