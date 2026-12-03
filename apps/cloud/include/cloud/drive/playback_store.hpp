//
// cloud: remembers the last playback position of each file.
//

#pragma once

#include <map>
#include <mutex>
#include <string>

namespace cloud {

/// Persists "where the user stopped watching" per file id, so reopening a
/// video continues from that point instead of the beginning.
/// The data lives in <data dir>/positions.json.
class PlaybackStore {
public:
    static PlaybackStore& instance();

    /// Seconds remembered for `id`, 0 when unknown.
    double position(const std::string& id) const;

    /// Total length remembered for `id`, 0 when unknown.
    double duration(const std::string& id) const;

    /// Remembers `seconds` for `id`. Positions at the very beginning or very
    /// close to the end are dropped (there is nothing worth resuming).
    void update(const std::string& id, double seconds, double duration);

    /// Re-reads positions.json after a config import replaced it.
    void reload();

private:
    PlaybackStore();

    struct Entry {
        double position = 0;
        double duration = 0;
    };

    void load();
    void save() const;

    mutable std::mutex mutex;
    std::map<std::string, Entry> entries;
};

}  // namespace cloud
