//
// cloud: album / cover lookup for the audio player (iTunes Search API).
//

#pragma once

#include <functional>
#include <string>

namespace cloud {

/// What the store knows about a track. Empty fields mean "not found".
struct MusicMeta {
    std::string album;
    std::string year;
    /// Cached cover on the SD card, empty when the lookup had no artwork.
    std::string coverPath;
};

/// Looks up `artist` + `title` on the iTunes Search API and caches the answer
/// on the SD card, so a track is only queried once. The callback always runs
/// on the UI thread and may run immediately when the cache already has it.
void fetchMusicMeta(const std::string& title, const std::string& artist,
                    std::function<void(const MusicMeta&)> onDone);

/// Fetches synced lyrics (LRC) from LRCLIB, cached next to the cover. The
/// callback runs on the UI thread with an empty string when nothing matched.
void fetchLyrics(const std::string& title, const std::string& artist,
                 const std::string& album, double duration,
                 std::function<void(const std::string&)> onDone);

}  // namespace cloud
