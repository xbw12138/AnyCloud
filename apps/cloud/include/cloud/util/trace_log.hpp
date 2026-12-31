//
// cloud: in-memory playback / network breadcrumb ring.
//

#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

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

    /// Stops the worker thread and joins it. instance() is a function-local
    /// static, so this runs after main — a joinable std::thread destroyed
    /// without joining calls std::terminate, which is exactly where "quit
    /// crashes" landed.
    ~TraceLog();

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

    /// Lines added but not yet on the card. A worker thread drains them so that
    /// add() never touches the card itself: while a download is running the card
    /// is saturated by the sysmodule, and a write-through add() on the UI thread
    /// stalls the whole main loop behind it.
    std::deque<std::string> pending;
    std::condition_variable drained;
    std::thread worker;
    bool workerStarted = false;
    /// Set by the destructor: the worker drains what is left, then returns.
    bool stopping = false;

    void workerLoop();
};

}  // namespace cloud
