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

    /// titleKey / confirmKey default to the upload wording; the settings pass
    /// the extraction wording so the same browser does not look like an
    /// upload. With `single` the first file tap confirms immediately, which is
    /// what extracting one archive needs.
    explicit LocalFilePickerPage(PickCallback onPick,
                                 std::string startDirectory = std::string(),
                                 std::string titleKey = std::string(),
                                 std::string confirmKey = std::string(),
                                 bool single = false)
        : onPick(std::move(onPick)),
          startDirectory(std::move(startDirectory)),
          titleKey(titleKey.empty() ? "cloud/upload/choose_file" : titleKey),
          confirmKey(confirmKey.empty() ? "cloud/upload/upload_selected"
                                       : confirmKey),
          single(single) {}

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
    std::string titleKey;
    std::string confirmKey;
    /// Single-selection mode: no checkboxes, no selection summary, one tap
    /// returns the file.
    bool single = false;
    std::string currentDirectory;
    std::vector<std::string> selected;
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Box* crumbBox = nullptr;
    brls::Label* summaryLabel = nullptr;
    brls::Label* titleLabel = nullptr;
};

}  // namespace cloud
