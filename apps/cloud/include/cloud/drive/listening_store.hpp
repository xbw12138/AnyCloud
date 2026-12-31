//
// cloud: locally persisted "recently played" albums for the shelf.
//

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// One album (a folder of audio files) that was played as a queue.
struct ListeningAlbum {
    std::string key;
    std::string name;
    std::string providerId;
    std::string provider;
    std::string albumId;
    int64_t lastPlayedAt = 0;
    /// Entry of `tracks` that was playing, so A resumes where it stopped.
    size_t index = 0;
    /// Cover scraped by the player and cached on the SD card, empty when the
    /// lookup found no artwork.
    std::string coverPath;
    std::vector<DriveFile> tracks;
};

/// Records the audio queues the player opens, newest first, so the shelf can
/// offer a "recently played" strip. The full queue is stored (not just the
/// folder id) because local albums cannot be listed again from a provider.
/// Lives in <data dir>/listening.json, capped to 12 albums.
class ListeningStore {
public:
    static ListeningStore& instance();

    /// Recently played albums, newest first.
    std::vector<ListeningAlbum> albums() const;

    /// True when there is at least one album. Cheaper than asking albums()
    /// and testing emptiness: the latter copies the whole list, and the tab
    /// bar asks this every second.
    bool hasAlbums() const;

    /// Adds (or moves) the album of `playlist` to the front. `index` is the
    /// entry that is playing and becomes the resume point.
    void record(const std::shared_ptr<DriveProvider>& provider,
                const std::vector<DriveFile>& playlist, size_t index);

    /// Stores the scraped cover of the album that `playlist[index]` belongs
    /// to, so the shelf can show real artwork on the next visit.
    void setCover(const std::shared_ptr<DriveProvider>& provider,
                  const std::vector<DriveFile>& playlist, size_t index,
                  const std::string& coverPath);

    /// Drops one album and persists the list.
    void remove(const std::string& key);

    /// Drops every album and persists the list.
    void clear();

    /// Bumped whenever the list changes, so the shelf can refresh cheaply.
    uint64_t revision() const;

    /// Re-reads listening.json after a config import replaced it.
    void reload();

private:
    ListeningStore();

    void load();
    void save() const;

    mutable std::mutex mutex;
    std::vector<ListeningAlbum> entries;
    uint64_t revisionValue = 0;
};

}  // namespace cloud
