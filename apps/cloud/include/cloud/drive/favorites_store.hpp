//
// cloud: locally persisted list of favorited files and folders.
//

#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// One favorited file or folder plus the time it was starred.
struct FavoriteItem {
    DriveFile file;
    int64_t addedAt = 0;
};

/// Stores files and folders the user starred from the browser. Like the
/// recent list there is no server-side API, so the list lives in
/// <data dir>/favorites.json (newest first, capped at 500 entries).
class FavoritesStore {
public:
    static FavoritesStore& instance();

    /// Favorited files and folders, newest first.
    std::vector<DriveFile> files() const;

    /// Favorited entries with their star timestamps, newest first.
    std::vector<FavoriteItem> items() const;

    /// Adds (or moves) `file` to the front of the list. Folders are allowed.
    void add(const DriveFile& file);

    /// True when the same file/folder on the same drive is already starred.
    bool contains(const DriveFile& file) const;

    /// Drops one entry (matched by id and drive) and persists the list.
    void remove(const DriveFile& file);

    /// Drops every entry.
    void clear();

    /// Re-reads favorites.json after a config import replaced it.
    void reload();

private:
    FavoritesStore();

    void load();
    void save() const;

    mutable std::mutex mutex;
    std::vector<FavoriteItem> entries;
};

}  // namespace cloud
