//
// cloud: local screenshot manager (thumbnails, list/grid, batch upload).
//

#pragma once

#include <borealis.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace cloud {

class ShotItem;

/// Lists the screenshots of the stock album and of every emuMMC album, lets
/// the user tick several of them and queues them for upload into a drive
/// folder. Thumbnails are generated in the background and cached on the SD
/// card, so the album can be browsed as a grid or as a list.
class ScreenshotPage : public brls::Activity {
public:
    ~ScreenshotPage() override;

    brls::View* createContentView() override;

    struct Shot {
        std::string path;
        std::string name;
        std::string date;
        uint64_t size = 0;
        /// Captured inside an emuMMC (Atmosphere virtual system).
        bool emu = false;
    };

private:
    void load();
    /// Rebuilds the first page of rows from `shots` in the current view mode.
    void rebuild();
    /// Appends rows for `shots[from..to)` and moves `visibleCount` to `to`.
    brls::View* addRows(size_t from, size_t to);
    /// Appends the next page; also called when the focus nears the last row.
    void appendPage();
    void maybeGrow(size_t index);
    void queueThumbnails(size_t from, size_t to);
    void toggleSelected(size_t index);
    void updateSummary();
    /// Floats a short message over the list without taking the focus.
    void showToast(const std::string& message);
    void restoreFocus(int rowIndex);
    void uploadSelected();
    void preview(size_t index);
    void toggleViewMode();
    void startThumbnailWorker();
    void applyThumbnail(const std::string& shotPath,
                        const std::string& thumbnailPath);

    std::vector<Shot> shots;
    std::vector<bool> selected;
    std::vector<ShotItem*> rows;
    /// Indices of the visible shots whose thumbnail still has to be built.
    std::vector<size_t> pendingThumbnails;
    /// How many entries of `shots` currently have a row.
    size_t visibleCount = 0;

    bool gridMode = false;
    bool thumbnailWorker = false;

    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    brls::Label* summaryLabel = nullptr;
    brls::Label* countLabel = nullptr;
    brls::Box* toastHost = nullptr;
    brls::Label* toastLabel = nullptr;
    int toastToken = 0;
    std::shared_ptr<std::atomic<bool>> alive =
        std::make_shared<std::atomic<bool>>(true);
};

}  // namespace cloud
