//
// cloud: pick the fastest mirror of a live channel before playback starts.
//

#pragma once

#include <string>
#include <vector>

namespace cloud {

/// Speed of a single mirror in KB/s (0 when unreachable). Downloads a slice
/// of the first segment, so it reflects what playback will actually get.
double probeLiveLine(const std::string& url, int timeoutMs = 4000);

/// Probes every mirror in parallel and returns its speed in KB/s, in the same
/// order as `urls`. Safe to call from a worker thread; blocks up to
/// `timeoutMs` plus the playlist fetches.
std::vector<double> probeLiveLines(const std::vector<std::string>& urls,
                                   int timeoutMs = 4000);

/// Index of the fastest reachable mirror (0 when all fail).
size_t fastestLiveLine(const std::vector<std::string>& urls,
                       int timeoutMs = 4000);

}  // namespace cloud
