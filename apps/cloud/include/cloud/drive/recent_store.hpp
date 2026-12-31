//
// cloud: locally persisted list of recently opened media files.
//

#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// One recently opened media file plus the time it was opened, so the Recent
/// tab can interleave videos and albums on a single timeline.
struct RecentItem {
    DriveFile file;
    int64_t openedAt = 0;
};

/// Stores the media files opened from the browser (newest first).
/// There is no server-side "recent" API, so the list lives in
/// <data dir>/recent.json and is capped to 50 entries.
class RecentStore {
public:
    static RecentStore& instance();

    /// Recently opened files, newest first.
    std::vector<DriveFile> files() const;

    /// Recently opened files with their open timestamps, newest first.
    std::vector<RecentItem> items() const;

    /// True when something video-shaped is in the list.
    ///
    /// 「最近」标签要不要显示，每秒都要问一次；照着 items() 问就得每秒整份拷贝
    /// 一遍（连字符串一起），而这里只要一个 bool。
    bool hasVideo() const;

    /// Adds (or moves) `file` to the front of the list.
    void add(const DriveFile& file);

    /// Drops one entry (matched by id and drive) and persists the list.
    void remove(const DriveFile& file);

    /// Drops every entry.
    void clear();

    /// Re-reads recent.json after a config import replaced it.
    void reload();

private:
    RecentStore();

    void load();
    void save() const;

    mutable std::mutex mutex;
    std::vector<RecentItem> entries;
};

}  // namespace cloud
