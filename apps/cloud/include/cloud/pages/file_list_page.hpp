//
// cloud: file browser page (list, navigate, file operations).
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cloud/drive/drive_provider.hpp"
#include "cloud/drive/listening_store.hpp"
#include "nxkit/ui/auto_tab_frame.hpp"

class RecyclingGrid;
class RecyclingGridDataSource;

namespace cloud {

class CloudEmptyView;

/// Browses a provider's directories. In picker mode only folders are shown
/// and Y picks the current directory (used by "move to..."). Recent mode
/// lists media opened from the browser, persisted by RecentStore. Favorites
/// mode lists the entries starred from the browser, persisted by
/// FavoritesStore; entering a favorited folder borrows the browse flow.
class FileListPage : public brls::Box, public BackRequestHandler {
public:
    enum class Mode { Browse, Picker, Recent, Albums, Favorites };

    /// Browse mode: lists the provider root.
    FileListPage();
    /// Lists the locally persisted recent views.
    explicit FileListPage(Mode mode);
    /// Picker mode: pick a directory, callback fires with its id.
    FileListPage(std::function<void(const std::string& dirId,
                                    const std::string& dirName)> onPick);
    ~FileListPage() override;

    void willAppear(bool resetState = false) override;
    brls::View* getDefaultFocus() override;
    brls::View* getNextFocus(brls::FocusDirection direction,
                             brls::View* currentView) override;

    /// Opens the item at `index` (called by the data source).
    void openItem(size_t index);
    /// Shows the actions menu for the item at `index` (X button).
    void showItemActions(size_t index);
    /// Keeps the grid's default focus on the cell the user is on, so reloading
    /// a page never yanks the list back to the first row.
    void noteCellFocus(size_t index);
    /// Downloads a cover image with the headers of `providerId` (falling back
    /// to the page's provider when empty). `callback` runs on the UI thread
    /// with the encoded bytes (empty on failure).
    void loadThumbnail(const std::string& url, const std::string& providerId,
                       std::function<void(const std::string&)> callback);

    /// True when the grid is showing tall single-column rows.
    bool isListMode() const { return this->listMode; }

    /// Consumes B while inside a sub folder; at the root it falls through to
    /// the tab frame, which moves focus back to the sidebar.
    bool onBackRequested() override;

private:
    enum class SortMode { Time, Name };
    void setup();
    /// Builds the shared file grid (used by both tabs).
    void buildGrid();
    /// Builds the TV home layout: the same grid, fed with recent videos.
    void buildHome();
    void enterFolder(const std::string& dirId, const std::string& name);
    bool goUp();
    void refresh();
    void loadNextPage();
    void applyFiles(const std::vector<DriveFile>& files, int total,
                    bool firstPage, const std::string& error);
    /// Asks for a keyword and filters the current folder by it.
    void promptSearch();
    /// Runs the provider search and replaces the grid with the matches.
    void runSearch();
    /// Leaves the result list and shows the folder again.
    void exitSearch();
    void applySearchResults(const std::vector<DriveFile>& files,
                            const std::string& error);
    void refreshRecent();
    /// Albums mode: fills the wall from ListeningStore.
    void refreshAlbums();
    /// Favorites mode: fills the list from FavoritesStore (idle state only).
    void refreshFavorites();
    void applySort();
    void showSortMenu();
    /// Recent mode: remove the entry or clear the whole list (X / Y).
    void showRecentActions(size_t index);
    void confirmClearRecent();
    /// Recent mode: open the video entry at `index`.
    void openRecentTimelineItem(size_t index);
    /// Albums mode: open the album at `index`, resuming its last track.
    void openAlbum(size_t index);
    /// Albums mode: remove one album or clear the whole listening history.
    void showAlbumActions(size_t index);
    void confirmClearAlbums();
    /// Favorites mode: open the starred entry at `index`.
    void openFavoriteItem(size_t index);
    /// Favorites mode: resolve the starred folder's drive and browse it.
    void enterFavoriteFolder(const DriveFile& file);
    /// Favorites mode: remove the entry or clear the whole list (X).
    void showFavoriteActions(size_t index);
    void confirmClearFavorites();
    /// Stars or unstars `file`, used from the browser's X menu.
    void toggleFavorite(const DriveFile& file);
    void toggleViewMode();
    void updateBreadcrumb();
    void updateSubtitle();

    /// Replaces the list with one of the empty states.
    void showLoginState();
    void showEmptyState();
    void showErrorState(const std::string& error);
    /// Shows the list again and restores focus if needed.
    void showGrid();
    /// True when `view` is the given ancestor or one of its descendants.
    static bool isFocusWithin(brls::View* view, brls::View* ancestor);

    void promptMakeDir();
    void promptUpload();
    void startUpload(const std::string& localPath, const std::string& name);
    void pickCurrentDirectory();
    void promptRename(const DriveFile& file);
    void confirmDelete(const DriveFile& file);
    void pickMoveTarget(const DriveFile& file);
    void downloadFile(const DriveFile& file);

    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    std::shared_ptr<DriveProvider> provider;
    Mode mode = Mode::Browse;
    std::function<void(const std::string&, const std::string&)> pickCallback;
    /// popActivity() only removes the activity once its hide animation ends, so
    /// a second trigger (held Y, the empty-state button plus Y) would pop the
    /// page underneath instead. The picker therefore only ever pops once.
    bool picked = false;

    /// Path from the root: (dirId, dirName). Root is ("0", "").
    std::vector<std::pair<std::string, std::string>> pathStack;

    RecyclingGrid* grid = nullptr;
    RecyclingGridDataSource* dataSource = nullptr;
    CloudEmptyView* emptyView = nullptr;

    brls::Label* breadcrumb = nullptr;
    brls::Label* subtitleLabel = nullptr;
    brls::Button* viewToggle = nullptr;
    /// Kept so its visibility can follow the provider when the drive changes.
    brls::Button* uploadButton = nullptr;
    /// Header row with the search / view / upload icons, and the icon that
    /// receives the focus when the D-pad leaves the content area upwards.
    brls::Box* header = nullptr;
    brls::View* headerFocus = nullptr;

    bool listMode = false;
    SortMode sortMode = SortMode::Time;
    /// Set when a folder change starts from the list: an empty target folder
    /// then hands the focus to its own action instead of leaving the page
    /// without any focused view.
    bool focusEmptyOnLoad = false;

    /// Non-empty while the grid shows search matches instead of the folder.
    std::string searchKeyword;
    bool searching = false;
    /// Favorites mode: true while a starred folder is being browsed with the
    /// normal flow, false while the starred list itself is shown.
    bool favBrowsing = false;

    int page = 0;
    int total = -1;
    bool loading = false;
    /// True when the last fetched page was full; a short page means the folder
    /// ended there even if the provider reports no total.
    bool lastPageFull = true;
    /// Login state at the last refresh, used to reload after signing in.
    bool wasLoggedIn = false;
    /// DriveManager generation when the list was loaded; a different value in
    /// willAppear means another drive was picked and the list is stale.
    int providerGeneration = 0;
    /// Incremented on every refresh so in-flight responses can be discarded.
    uint64_t requestSeq = 0;
};

}  // namespace cloud
