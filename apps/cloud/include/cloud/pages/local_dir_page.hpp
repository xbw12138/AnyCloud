//
// cloud: local directory picker used by "download to..." actions.
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <string>

namespace cloud {

class LocalDirPage : public brls::Activity {
public:
    using PickCallback = std::function<void(const std::string& directory)>;

    explicit LocalDirPage(
        PickCallback onPick, std::string startDirectory = std::string(),
        std::string titleKey = "cloud/download/choose_dir",
        std::string confirmKey = "cloud/download/use_this")
        : onPick(std::move(onPick)),
          startDirectory(std::move(startDirectory)),
          titleKey(std::move(titleKey)),
          confirmKey(std::move(confirmKey)) {}

    brls::View* createContentView() override;

private:
    void load(const std::string& path, bool focusFirst = true);
    /// Rebuilds the clickable path crumbs for the current directory.
    void buildBreadcrumb();
    void promptNewDir();
    void confirm();

    PickCallback onPick;
    std::string startDirectory;
    /// Wording for the page title and the "use this folder" action, so the
    /// same picker can serve downloads and archive extraction.
    std::string titleKey;
    std::string confirmKey;
    std::string currentDirectory;
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Box* crumbBox = nullptr;
    brls::Label* targetLabel = nullptr;
};

}  // namespace cloud
