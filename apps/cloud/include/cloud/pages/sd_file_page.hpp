//
// cloud: local SD card file manager (browse, create, rename, move, delete).
//

#pragma once

#include <borealis.hpp>
#include <borealis/core/task.hpp>

#include <memory>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

class SdFileRow;
class DeleteProgressBar;

/// Browses the SD card and manages its files locally: new folder, rename,
/// move and delete. Media opens straight from the list, the way the cloud
/// drives behave. Uploads live in the transfer screens, not here.
class SdFilePage : public brls::Activity {
public:
    ~SdFilePage() override;

    brls::View* createContentView() override;

    /// Timer tick: re-lists the folder when its contents changed (a download
    /// finished while this page was open), keeping the cursor on its row.
    void watchListing();

private:
    void load(const std::string& path);
    /// Names + sizes of everything the list would show; cheap enough to poll.
    std::string listingSignature(const std::string& path) const;
    bool isTopActivity() const;
    void buildBreadcrumb();
    void promptNewDir();
    /// Opens `path` with the viewer that matches its type (player, image
    /// viewer, text / pdf reader); anything else falls back to the actions
    /// popup.
    void openFile(const std::string& path, const std::string& name);
    void playLocal(const DriveFile& file, MediaKind kind);
    void showActions(const std::string& path, const std::string& name,
                     bool isDir);
    void promptRename(const std::string& path, const std::string& name);
    void pickMoveTarget(const std::string& path, const std::string& name);
    void confirmDelete(const std::string& path, const std::string& name,
                       bool isDir);
    /// Runs the recursive delete on a worker thread and drives the progress
    /// overlay while it works.
    void beginDelete(const std::string& name, const std::string& path,
                     bool isDir);
    void fault(const std::string& message);
    void showToast(const std::string& message);

    std::string currentDirectory;
    /// Regular files of the current folder, kept so the player / viewer can
    /// queue the rest of the directory the way the cloud file list does.
    std::vector<DriveFile> currentFiles;
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Box* crumbBox = nullptr;
    brls::Label* footerLabel = nullptr;
    brls::Box* toastHost = nullptr;
    brls::Label* toastLabel = nullptr;
    int toastToken = 0;
    /// Contents of the folder as last drawn, so the timer only rebuilds the
    /// list when something actually changed.
    std::string currentSignature;
    brls::RepeatingTask* refreshTimer = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

}  // namespace cloud
