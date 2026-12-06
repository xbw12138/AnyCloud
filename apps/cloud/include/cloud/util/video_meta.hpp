//
// cloud: poster lookup for video files that have no provider thumbnail.
//

#pragma once

#include <functional>
#include <string>

namespace cloud {

/// Looks up a poster for a video by its file name (with the containing folder
/// as an episode hint) and caches the jpeg on the SD card. The callback runs
/// on the UI thread with the encoded image bytes, or an empty string when
/// nothing matched. Results and misses are remembered, so each title is
/// queried once.
void fetchVideoCover(const std::string& name, const std::string& folder,
                     std::function<void(const std::string&)> onDone);

}  // namespace cloud
