//
// cloud: media queue ordering (natural sort, episode numbers).
//

#pragma once

#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// Season / episode numbers read out of a file name.
struct EpisodeKey {
    int season = 0;
    int episode = 0;
    /// Name of the pattern that matched, for the diagnostic log.
    std::string rule;

    bool valid() const { return this->episode > 0; }
};

/// Reads the season / episode a file name encodes: "S01E02" / "1x02" /
/// "S01 ... 第3集" / "Episode 3" / "Session 01" / "第3话" / "03" / "03 -".
/// Returns an invalid key when the name carries no episode number.
EpisodeKey parseEpisodeKey(const std::string& name);

/// Person-friendly comparison: digit runs compare by value, so "S01E10" sorts
/// after "S01E02" and "Session 10" after "Session 9".
bool naturalLess(const std::string& a, const std::string& b);

/// True when every entry carries a distinct episode key, so the queue can be
/// labelled with episode numbers (duplicates or non-episode names fall back to
/// plain natural ordering).
bool playlistHasEpisodes(const std::vector<DriveFile>& playlist);

struct PlaylistOrder {
    /// Index the file that was opened now has in the sorted queue.
    size_t index = 0;
    /// True when the queue was sorted by episode key instead of name.
    bool episodes = false;
};

/// Sorts `playlist` in place and reports where `currentId` ended up.
PlaylistOrder orderPlaylist(std::vector<DriveFile>& playlist,
                            const std::string& currentId);

/// Appends the parsed queue to player_order.log so the naming rules can be
/// checked against real files on the console.
void logPlaylistOrder(const std::string& context,
                      const std::vector<DriveFile>& playlist, bool episodes);

}  // namespace cloud
