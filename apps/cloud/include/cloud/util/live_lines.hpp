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

/// Probes every mirror and returns its speed in KB/s, in the same order as
/// `urls`. The probes run one after the other on the calling thread (each
/// parallel probe would cost a thread stack), so this blocks up to
/// `timeoutMs` times the number of mirrors: call it from a worker thread.
std::vector<double> probeLiveLines(const std::vector<std::string>& urls,
                                   int timeoutMs = 4000);

/// Index of the fastest reachable mirror (0 when all fail).
size_t fastestLiveLine(const std::vector<std::string>& urls,
                       int timeoutMs = 4000);

}  // namespace cloud
