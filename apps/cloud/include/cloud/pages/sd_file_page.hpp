//
// cloud: local SD card file manager (browse, create, rename, move, delete).
//

#pragma once

#include <borealis.hpp>

#include <memory>
#include <string>

namespace cloud {

class SdFileRow;
class DeleteProgressBar;

/// Browses the SD card and manages its files locally: new folder, rename,
/// move and delete. Uploads live in the transfer screens, not here.
class SdFilePage : public brls::Activity {
public:
    ~SdFilePage() override;

    brls::View* createContentView() override;

private:
    void load(const std::string& path);
    void buildBreadcrumb();
    void promptNewDir();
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
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Box* crumbBox = nullptr;
    brls::Label* footerLabel = nullptr;
    brls::Box* toastHost = nullptr;
    brls::Label* toastLabel = nullptr;
    int toastToken = 0;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

}  // namespace cloud
