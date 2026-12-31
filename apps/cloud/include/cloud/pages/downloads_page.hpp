//
// cloud: download task manager page.
//

#pragma once

#include <borealis.hpp>
#include <borealis/core/task.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "cloud/drive/download_manager.hpp"

namespace cloud {

class DownloadPage : public brls::Box {
public:
    /// The tab instance caps the finished list at kMaxFinishedRows and ends
    /// with a 查看全部 entry; the pushed one shows every record with the same
    /// row layout. Same class on purpose: the rows, their actions and their
    /// styling all come from here, so the two pages cannot drift apart.
    explicit DownloadPage(bool showAllFinished = false);
    ~DownloadPage() override;

    /// Called by the refresh timer; also used right after construction.
    void refresh();

    /// Puts the cursor on the first task, so jumping here from a "download to"
    /// action lands on the list instead of the sidebar.
    void focusFirstRow();

    /// True when the refresh timer should redraw this page. Everything is idle
    /// except for that timer's own tick when no task is running — refreshing
    /// anyway meant re-laying-out every row twice a second forever, empty list
    /// or not.
    bool worthRefreshing() const;

private:
    struct Row {
        uint64_t id = 0;
        brls::Box* card = nullptr;
        brls::Label* check = nullptr;
        brls::Label* name = nullptr;
        /// Large percent for active tasks, state text for finished ones.
        brls::Label* headline = nullptr;
        brls::Label* detail = nullptr;
        /// Progress track; null for compact finished rows.
        brls::View* bar = nullptr;
        DownloadState state = DownloadState::Queued;
        /// Which section this row was built into. 重试 moves a task from 已结束
        /// to 进行中 (or back), and only rebuild() moves the row — updateRow()
        /// syncs row.state but not the row's position, so comparing state alone
        /// would let a misplaced row live forever.
        bool activeSection = false;
        uint64_t lastBytes = 0;
        uint64_t lastMs = 0;
        /// Smoothed transfer rate in bytes per second.
        double speed = 0.0;
        /// What the two labels were last told to show, so an unchanged tick can
        /// skip setText() (and the relayout it forces).
        std::string lastHeadline;
        std::string lastDetail;
    };

    brls::Box* buildSelectBar();
    void rebuild();
    /// True while this page is the activity the user is looking at; a buried
    /// page must never move the focus.
    bool isTopActivity() const;
    void buildEmptyState();
    brls::Box* sectionHeader(const std::string& title, size_t count,
                             bool spaced, brls::Label** summaryOut = nullptr);
    brls::Box* buildActiveCard(const DownloadTask& task, uint64_t now);
    brls::Box* buildFinishedRow(const DownloadTask& task, uint64_t now);
    void updateRow(Row& row, const DownloadTask& task, uint64_t nowMs);
    void updateSummary();

    const DownloadTask* findTask(uint64_t id) const;
    bool isSelected(uint64_t id) const;
    void toggleSelect(uint64_t id);
    void toggleSelectMode();
    void runRowAction(uint64_t id);
    void confirmDeleteSelected();
    void confirmClearFinished();
    void showDetails(uint64_t id);
    /// Opens a finished video/audio task in the player, using the other
    /// finished files in the same folder as the playlist.
    void playLocal(const DownloadTask& task, bool audio);
    /// Asks for confirmation, then extracts a finished zip in the background.
    void confirmExtract(const DownloadTask& task);
    void showConfirm(const std::string& title, const std::string& message,
                     const std::string& confirmText, bool danger,
                     std::function<void()> onConfirm);
    /// Sidebar item of the active tab, used to jump back up from the list.
    brls::View* activeTabItem();
    /// Points the list's escape routes at the tab bar. Re-applied on every
    /// refresh because cards are recreated and the page may not be parented
    /// when it is first built.
    void applyTabRoutes();

    brls::Box* listBox = nullptr;
    brls::Box* selectBar = nullptr;
    brls::Label* selectText = nullptr;
    /// Right-aligned summary inside the "active" section header.
    brls::Label* activeSummary = nullptr;
    /// Same change-detection cache as Row::lastHeadline, for the summary.
    std::string lastSummary;
    std::vector<Row> rows;
    std::vector<DownloadTask> latest;
    /// Whether this instance lists every finished record instead of capping
    /// them. Set by the 查看全部 entry, which pushes a second instance.
    bool showAllFinished = false;
    /// The trailing 展开 / 收起 row, kept so rebuild() can hand the focus back
    /// to it instead of jumping to the top of the list.
    brls::Box* moreCard = nullptr;
    /// How many tasks the last rebuild() was made from. The refresh timer and
    /// worthRefreshing() compare against this, not against rows.size(): with
    /// the finished list capped the two differ on purpose.
    size_t expectedTasks = 0;
    std::vector<uint64_t> selected;
    bool selecting = false;
    /// False until the first rebuild; lets the initial refresh build the
    /// empty state even though there is nothing to compare against.
    bool built = false;
    brls::RepeatingTask* timer = nullptr;
};

}  // namespace cloud
