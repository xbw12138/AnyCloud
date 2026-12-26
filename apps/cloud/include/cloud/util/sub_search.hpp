//
// cloud: online subtitle search (OpenSubtitles XMLAPI), used by the player's
// PLUS menu entry.
//

#pragma once

#include <functional>
#include <string>
#include <vector>

namespace cloud {

/// One search hit: display text plus the download url behind it.
struct OnlineSubtitle {
    std::string title;
    std::string url;
    /// Release / upload language pair, shown in the list.
    std::string language;
};

/// Searches OpenSubtitles for `query` (a movie / episode name) in `language`
/// (an ISO 639 code like "zh" or "en"). Runs off the UI thread; the callback
/// gets the hits on the main thread.
using SubSearchCallback =
    std::function<void(const std::vector<OnlineSubtitle>& hits,
                       const std::string& error)>;

void searchOnlineSubtitles(const std::string& query, const std::string& language,
                           SubSearchCallback callback);

/// Downloads one hit and converts it to UTF-8 srt text, stored under
/// dataPath("subtitles/"). Returns the path, empty on failure.
std::string downloadOnlineSubtitle(const OnlineSubtitle& subtitle);

}  // namespace cloud