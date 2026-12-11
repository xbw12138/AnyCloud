//
// cloud: live channel mirrors differ wildly in throughput (the same channel
// can be 1Mbps on one mirror and 8Mbps on another), so the app measures the
// first segment of every mirror and starts the fastest one.
//

#include "cloud/util/live_lines.hpp"

#include <chrono>
#include <thread>

#include "cloud/util/trace_log.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {
namespace {

constexpr size_t kProbeBytes = 512 * 1024;

/// Absolute url for `uri` found inside the playlist served from `base`.
std::string resolveUrl(const std::string& base, const std::string& uri) {
    if (uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0)
        return uri;
    const size_t schemeEnd = base.find("://");
    if (schemeEnd == std::string::npos) return uri;
    const size_t hostEnd = base.find('/', schemeEnd + 3);
    const std::string root =
        hostEnd == std::string::npos ? base : base.substr(0, hostEnd);
    if (!uri.empty() && uri[0] == '/') return root + uri;
    const size_t slash = base.rfind('/');
    if (slash == std::string::npos || slash < schemeEnd) return root + "/" + uri;
    return base.substr(0, slash + 1) + uri;
}

/// First non-tag line of a playlist, i.e. the first media uri.
std::string firstUri(const std::string& playlist) {
    size_t pos = 0;
    while (pos < playlist.size()) {
        const size_t end = playlist.find('\n', pos);
        std::string line = playlist.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (!line.empty() && line[0] != '#') return line;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return "";
}

/// Url of the first media segment behind a mirror (following one master
/// playlist level). Empty when the playlist cannot be read.
std::string firstSegment(const std::string& lineUrl, int timeoutMs) {
    nxkit::HttpClient client;
    client.setTimeout(timeoutMs);
    client.setMaxBodyBytes(512 * 1024);
    const auto playlist = client.get(lineUrl);
    if (playlist.body.empty()) return "";
    const std::string uri = firstUri(playlist.body);
    if (uri.empty()) return "";
    const std::string next = resolveUrl(lineUrl, uri);
    if (playlist.body.find("#EXT-X-STREAM-INF") == std::string::npos)
        return next;

    nxkit::HttpClient variant;
    variant.setTimeout(timeoutMs);
    variant.setMaxBodyBytes(512 * 1024);
    const auto inner = variant.get(next);
    if (inner.body.empty()) return "";
    const std::string innerUri = firstUri(inner.body);
    return innerUri.empty() ? "" : resolveUrl(next, innerUri);
}

}  // namespace

double probeLiveLine(const std::string& url, int timeoutMs) {
    const std::string segment = firstSegment(url, timeoutMs);
    if (segment.empty()) return 0.0;

    nxkit::HttpClient client;
    client.setFollowRedirects(true);
    client.setTimeout(timeoutMs);
    // Ask for a slice: a mirror that ignores Range still gets cut off by the
    // body cap instead of streaming a whole segment into memory.
    client.setHeader("Range", "bytes=0-" + std::to_string(kProbeBytes - 1));
    client.setMaxBodyBytes(kProbeBytes);
    const auto start = std::chrono::steady_clock::now();
    const auto result = client.get(segment);
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    if (result.body.size() < 32 * 1024 || seconds <= 0.01) return 0.0;
    return (double)result.body.size() / 1024.0 / seconds;
}

std::vector<double> probeLiveLines(const std::vector<std::string>& urls,
                                   int timeoutMs) {
    std::vector<double> speeds(urls.size(), 0.0);
    if (urls.empty()) return speeds;
    std::vector<std::thread> workers;
    workers.reserve(urls.size());
    for (size_t i = 0; i < urls.size(); i++) {
        // Each mirror gets its own connection so the probes do not queue
        // behind each other (that is the whole point of the measurement).
        workers.emplace_back(
            [&urls, &speeds, i, timeoutMs] { speeds[i] = probeLiveLine(urls[i], timeoutMs); });
    }
    for (auto& worker : workers) worker.join();
    for (size_t i = 0; i < speeds.size(); i++) {
        TraceLog::instance().add("live: line " + std::to_string(i + 1) +
                                 " speed=" + std::to_string((int)speeds[i]) +
                                 "KB/s");
    }
    return speeds;
}

size_t fastestLiveLine(const std::vector<std::string>& urls, int timeoutMs) {
    const std::vector<double> speeds = probeLiveLines(urls, timeoutMs);
    size_t best = 0;
    for (size_t i = 1; i < speeds.size(); i++)
        if (speeds[i] > speeds[best]) best = i;
    return best;
}

}  // namespace cloud
