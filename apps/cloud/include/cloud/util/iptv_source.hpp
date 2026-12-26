//
// cloud: IPTV playlist (m3u) source used by the LAN share "TV" tab.
//
// No source is shipped with the app: the user types the m3u address in the
// share page, the console downloads it and parses it into channels / lines.
//

#pragma once

#include <ctime>
#include <string>
#include <vector>

namespace cloud {

/// One channel of the playlist. `urls` holds the alternative streams (lines)
/// that were declared for the same name inside the same group.
struct IptvChannel {
    std::string group;
    std::string name;
    /// tvg-logo：台标图片地址，列表里的频道卡片用它显示台标。
    std::string logo;
    /// tvg-name：节目单里这个台的 id。它跟 #EXTINF 逗号后面的台名不是一回事
    /// （tvg-name 是 "CCTV1"，台名是 "CCTV-1"），查节目单只能用它。
    std::string epgId;
    std::vector<std::string> urls;
};

/// 节目单里的一条：标题 + 起止时间（time_t，本地时区）。查不到的台返回空标题。
struct IptvProgramme {
    std::string title;
    time_t start = 0;
    time_t stop = 0;
};

/// Result of the last fetch. Kept in memory between requests so opening the
/// page again does not hit the network every time.
struct IptvSnapshot {
    std::string source;
    std::string updatedAt;
    std::string error;
    std::vector<IptvChannel> channels;
};

/// Currently configured source (config key "share.iptv_source"), empty when
/// the user has not set one yet.
std::string iptvSource();

/// Stores the source and drops the cached playlist; an empty string clears it.
void iptvSetSource(const std::string& source);

/// Last playlist, refreshed synchronously when the cache is older than 30
/// minutes or the source changed. With an empty source the result is empty and
/// `error` is "cloud/tv/err_nosource". Thread safe (one mutex); returns a copy
/// so the caller can walk the channel list while another thread refreshes.
IptvSnapshot iptvSnapshot(bool forceRefresh = false);

/// Writes the current playlist to <data dir>/iptv_cache.json so the next start
/// has something to show while the first fetch is running.
void iptvSaveCache();

/// A group title without its emoji ("📺央视频道" -> "央视频道"). The bundled
/// font carries no emoji glyphs, so keeping them paints a row of tofu boxes.
std::string stripEmoji(const std::string& text);

/// A playlist entry that only reports when the file itself was generated
/// ("更新时间" in its group, or a bare "2026-12-03 05:15:27" name). It has no
/// stream behind it and must not show up as a channel.
bool isPseudoChannel(const std::string& group, const std::string& name);

/// Channels grouped by their group title. Both the TV page and the share page
/// list them this way, so the ordering lives here rather than in each of them.
struct IptvGrouping {
    /// Group titles, in the order in which they first appear.
    std::vector<std::string> groups;
    /// For each group, the indexes of its channels in the playlist.
    std::vector<std::vector<size_t>> members;
};

IptvGrouping groupChannels(const std::vector<IptvChannel>& channels);

/// Index of the neighbouring playable channel around `from`, wrapping around
/// the whole list. -1 when there is nothing to switch to. Both the share
/// page's prev/next buttons and the pushed player's L / R use this.
int neighbourChannel(const std::vector<IptvChannel>& channels, int from,
                     int step);

/// Remembers a watched channel: newest first, no duplicate names, at most 3
/// for the recent tiles (the profile page card draws three). `groupIndex` is
/// the index of the channel's group in `groupChannels()`, used to land the TV
/// page back on it next time. Written by the TV page and by the share page
/// when a channel is tapped from a phone.
void tvRecordWatched(const IptvChannel& channel, int groupIndex);

/// 这个台上次播通的是第几条线路（`channel.urls` 里的位置），没记录过就是第 1 条。
/// 下标越界（换源之后线路数变了）也当第 1 条。
size_t tvLastLine(const std::string& channelName, size_t lineCount);

/// 记下这次播通的是第几条线路。测速换线、X 菜单里手动选线都走它 —— 不记下来
/// 的话每次打开都落在 urls[0] 上，慢的那条永远得重头再等一遍测速。
void tvRecordLine(const std::string& channelName, size_t index);

/// 节目单该重新拉一次了（本次运行还没拉过，或上次的已经过了 30 分钟）。为 true
/// 时先按线路数把列表画出来，后台 epgFetch() 完再回填当前节目名 —— 那份 xml 有
/// 7 MB 量级，不能压在起播这一帧上。
bool epgNeedsFetch();

/// 把节目单拉下来解析进内存。调用方在池线程里跑它，回来自己 brls::sync 收尾。
void epgFetch();

/// 这个台正在播的节目（`channelId` 是 IptvChannel::epgId）。节目单里没有这个
/// 台、或者还没拉过，返回空标题。
IptvProgramme epgNow(const std::string& channelId);

}  // namespace cloud
