//
// cloud: local file picker used by the upload action.
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <string>
#include <vector>

namespace cloud {

class LocalFilePickerPage : public brls::Activity {
public:
    /// Receives every selected file (absolute path), possibly more than one.
    using PickCallback =
        std::function<void(const std::vector<std::string>& paths)>;

    explicit LocalFilePickerPage(PickCallback onPick,
                                 std::string startDirectory = std::string())
        : onPick(std::move(onPick)),
          startDirectory(std::move(startDirectory)) {}

    brls::View* createContentView() override;

private:
    void load(const std::string& path);
    /// Rebuilds the clickable path crumbs for the current directory.
    void buildBreadcrumb();
    /// Flips one file in the selection, returns the new state.
    bool toggleSelected(const std::string& path);
    void updateTitle();
    void confirmSelection();

    PickCallback onPick;
    std::string startDirectory;
    std::string currentDirectory;
    std::vector<std::string> selected;
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Box* crumbBox = nullptr;
    brls::Label* summaryLabel = nullptr;
    brls::Label* titleLabel = nullptr;
};

}  // namespace cloud
