//
// cloud: bookshelf tab (local ebooks + comics, continue reading, covers).
//

#pragma once

#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "cloud/util/book_library.hpp"

namespace cloud {

class LoadingSpinner;

/// Kindle / Apple Books style shelf: continue-reading strip on top, a cover
/// grid below, filter chips and search. Reading progress is shared with the
/// text, PDF and comic readers through BookLibrary.
class BookshelfPage : public brls::Box {
public:
    BookshelfPage();
    ~BookshelfPage() override;

    /// Target for UP from the first shelf row (the recent page's sub tab).
    void setUpTarget(brls::View* target) { this->upTarget = target; }

    /// Entering the shelf always targets the first book. ScrollingFrame's own
    /// default focus checks whether the first row is fully visible, so a
    /// leftover scroll offset made it skip to the second row.
    brls::View* getDefaultFocus() override;

private:
    enum class Filter { All = 0, Reading, Unread, Comic };
    enum class Sort { Recent = 0, Added, Title, Progress };

    void buildUi();
    void buildHeader();
    void startScan();
    void applyItems(std::vector<BookEntry> items);
    void rebuild();

    /// The ScrollingFrame swallows UP at the top of its content, so the first
    /// shelf row gets an explicit route back to the recent page's sub tab.
    void routeTopRowUp(const std::vector<brls::View*>& tiles);

    /// Applies the chip filter, the search query and the sort order.
    std::vector<BookEntry> visibleItems() const;
    void sortItems(std::vector<BookEntry>* items) const;

    void setFilter(Filter filter);
    void showSortMenu();
    void promptSearch();
    void updateSummary(size_t visibleCount);
    void updateSortChip();
    /// Polls BookLibrary while the shelf is on screen so returning from a
    /// reader refreshes the continue strip.
    void tick();

    void openBook(const BookEntry& entry);
    void showBookMenu(const BookEntry& entry);
    void showDetails(const BookEntry& entry);

    brls::View* makeBookCell(const BookEntry& entry);
    brls::View* makeSectionTitle(const std::string& title);
    brls::View* makeEmptyState();

    std::vector<BookEntry> all;
    std::vector<brls::View*> chips;
    /// Chip that had focus last, so UP from the shelf returns to it.
    brls::View* lastChip = nullptr;
    /// Injected by the recent page: where UP from the shelf's first row goes.
    brls::View* upTarget = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    brls::ScrollingFrame* scroll = nullptr;
    brls::Box* listBox = nullptr;
    /// First cell of the first row, so re-entering the shelf can focus it
    /// directly instead of asking the scroll frame for its guess.
    brls::View* firstTile = nullptr;
    brls::Box* chipRow = nullptr;
    brls::Label* summaryLabel = nullptr;
    brls::View* sortChip = nullptr;
    LoadingSpinner* spinner = nullptr;

    Filter filter = Filter::All;
    Sort sort = Sort::Recent;
    std::string query;
    bool scanning = false;
    bool processingQuery = false;
    /// Search hits only need one scan; this flag keeps the empty state honest.
    bool scanned = false;
    uint64_t seenRevision = 0;
};

}  // namespace cloud
