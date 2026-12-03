//
// cloud: in-memory playback / network breadcrumb ring.
//

#pragma once

#include <chrono>
#include <deque>
#include <mutex>
#include <string>

namespace cloud {

/// Keeps the last events of the current session in memory and only writes them
/// to the SD card when something goes wrong or the app exits. The old single
/// line logger opened the file for every entry, which is far too heavy for
/// per-frame player events.
class TraceLog {
public:
    static TraceLog& instance();

    /// Appends one event. Cheap: no file access.
    void add(const std::string& event);

    /// Writes the whole ring to <data dir>/player_trace.log, prefixed with the
    /// reason (error / degrade / exit / terminate). Safe to call repeatedly.
    void flush(const std::string& reason);

    /// Most recent lines, newest last, for the uploaded crash report.
    std::string tail(size_t maxLines) const;

private:
    TraceLog() = default;

    mutable std::mutex mutex;
    std::deque<std::string> lines;
    std::chrono::steady_clock::time_point lastFlushAt{};
};

}  // namespace cloud
