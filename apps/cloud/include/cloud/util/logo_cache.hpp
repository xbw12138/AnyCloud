//
// cloud: station logos (the playlist's tvg-logo) fetched once, kept on disk.
//

#pragma once

#include <functional>
#include <string>

namespace cloud {

/// Cache file of a logo URL: the URL's hash is the file name, so a long URL
/// never has to double as one.
std::string logoCachePath(const std::string& url);

/// The cached bytes, empty when this logo was never fetched.
std::string readCachedLogo(const std::string& url);

/// Gets a logo: disk cache first, download only on a miss. `done` runs on the
/// UI thread with the bytes (empty when the logo could not be had).
void fetchLogo(const std::string& url,
               std::function<void(const std::string&)> done);

}  // namespace cloud