//
// cloud: in-app "Live TV" page (channels of the configured IPTV playlist).
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cloud/pages/player_page.hpp"
#include "cloud/ui/cover_image_view.hpp"
#include "cloud/ui/loading_spinner.hpp"
#include "cloud/util/iptv_source.hpp"

namespace cloud {

class GroupPill;
class ChannelRow;

/// Lists the channels of the m3u playlist the user set in Settings, "电视家"
/// style: groups down the left sidebar, the channel grid of the selected group
/// on the right. The list is fetched on a worker thread when the page opens
/// and rebuilt on the UI thread; picking a channel hands one of its streams to
/// PlayerPage.
class TvPage : public brls::Activity {
public:
    brls::View* createContentView() override;
    ~TvPage() override;

private:
    /// Starts the fetch; `forceRefresh` bypasses the in-memory playlist.
    void load(bool forceRefresh);
    /// Fills the list from `snapshot`; runs on the UI thread.
    void rebuild(const IptvSnapshot& snapshot);
    /// Rebuilds the left group sidebar; runs on the UI thread.
    void buildSidebar(const std::vector<std::string>& groups,
                      const std::vector<std::vector<size_t>>& members);
    /// Rebuilds the channel grid of one group; runs on the UI thread.
    void buildGroupColumn();
    /// Rebuilds the channel rows of the selected group; runs on the UI thread.
    void buildChannelColumn();
    /// Starts the channel that was watched last time (the first one when there
    /// is none). Only ever creates the player once.
    void startLastChannel();
    /// Asks for the playlist source (URL or sdmc: path) and re-fetches.
    void editTvSource();
    /// Picks a .m3u on the SD card instead of typing its path.
    void importPlaylist();
    /// The layer the TV page paints on top of the picture: status bar plus the
    /// channel panel. Handed to the player as a child view, so it always sits
    /// above the video.
    brls::View* buildChrome();
    /// 右上角那两颗胶囊（●直播 + 时钟）。内容是静态的，建一次就够。
    void buildStatusChips();
    /// Keeps the clock in the status bar current while it is shown.
    void tickClock();
    /// Plays one stream of a channel through a minimal provider; `lines` holds
    /// the channel's mirrors so the player can fall back when one is dead.
    void play(const std::string& name, const std::string& url,
              const std::vector<std::string>& lines, size_t index);
    /// L / R in the player: restart it on the neighbouring channel of the
    /// current group (wrapping at both ends).
    void switchLiveChannel(int step);
    /// Y in the player: the channel list of the playing group, as a panel on
    /// top of the running picture.
    void openChannelList();
    /// Closes that panel and hands the focus back to the player.
    void closeChannelList();
    /// One line plays at once, several lines open a picker.
    void openChannel(const IptvChannel& channel);
    /// Like openChannel, but restarts the existing player (L / R channel
    /// switch) instead of pushing a new page.
    void openChannelInPlayer(const IptvChannel& channel);
    /// Background mirror measurement: moves the running player to a faster
    /// line when the one it started on is too slow. Runs one line after the
    /// other, because every extra thread costs a stack from the process heap.
    void upgradeLiveLine(const IptvChannel& channel);

    /// Cleared when the page is destroyed, so a late reply from the worker
    /// thread does not touch freed labels.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    /// The page's own view: black until the player is up, then it hosts it.
    brls::Box* rootView = nullptr;
    /// The loading / error line, painted as a spinner so the entry screen is
    /// never just text on black.
    LoadingSpinner* spinner = nullptr;
    /// Groups and their channel indexes, in playlist order.
    std::vector<std::string> groups;
    std::vector<std::vector<size_t>> members;
    /// 画面右上角的 ●直播 + 时钟胶囊。
    brls::Box* statusBar = nullptr;
    brls::Label* clockText = nullptr;
    /// Channel panel of the chrome: group pills on the left, channel rows.
    brls::Box* channelPanel = nullptr;
    brls::Box* groupList = nullptr;
    brls::Box* channelList = nullptr;
    std::vector<GroupPill*> groupPills;
    /// 当前分组里画出来的频道行，跟 channelList 的子视图一一对应。节目单是后台
    /// 拉的，拉完照着这个表逐行回填当前节目名。
    std::vector<ChannelRow*> channelRows;
    size_t selectedGroup = 0;
    /// Last snapshot, kept so switching groups does not re-fetch.
    IptvSnapshot snapshotForGrid;
    /// Channel indexes of the current group, in display order: the player's
    /// L / R walk this list to change the channel.
    std::vector<size_t> currentChannelIndexes;
    /// Name of the channel watched last time: the grid puts the focus back on
    /// it when it is still in the selected group.
    std::string lastChannel;
    /// PlayerPage handed back to the TV page, so L / R can restart it on the
    /// neighbouring channel.
    PlayerPage* livePlayer = nullptr;
    /// True while a fetch is running, so a second press on "refresh" waits.
    bool loading = false;
};

}  // namespace cloud
