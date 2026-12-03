//
// cloud: IPTV playlist (m3u) source used by the LAN share "TV" tab.
//
// No source is shipped with the app: the user types the m3u address in the
// share page, the console downloads it and parses it into channels / lines.
//

#pragma once

#include <string>
#include <vector>

namespace cloud {

/// One channel of the playlist. `urls` holds the alternative streams (lines)
/// that were declared for the same name inside the same group.
struct IptvChannel {
    std::string group;
    std::string name;
    std::vector<std::string> urls;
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

}  // namespace cloud
