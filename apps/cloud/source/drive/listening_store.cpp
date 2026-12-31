//
// cloud: locally persisted "recently played" albums for the shelf.
//

#include "cloud/drive/listening_store.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>

#include <nlohmann/json.hpp>

#include "cloud/drive/drive_manager.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

const size_t kMaxAlbums = 12;
/// A single folder rarely holds more tracks than this; the cap keeps
/// listening.json small even for huge audiobook directories.
const size_t kMaxTracks = 200;
const char* kFileName = "listening.json";

std::string directoryOf(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    if (pos == std::string::npos) return std::string();
    return path.substr(0, pos);
}

std::string nameOf(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    if (pos == std::string::npos) return path;
    return path.substr(pos + 1);
}

bool looksLikePath(const std::string& value) {
    return value.find('/') != std::string::npos ||
           value.find('\\') != std::string::npos;
}

}  // namespace

ListeningStore& ListeningStore::instance() {
    static ListeningStore store;
    return store;
}

ListeningStore::ListeningStore() { this->load(); }

std::vector<ListeningAlbum> ListeningStore::albums() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->entries;
}

bool ListeningStore::hasAlbums() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return !this->entries.empty();
}

uint64_t ListeningStore::revision() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->revisionValue;
}

void ListeningStore::record(const std::shared_ptr<DriveProvider>& provider,
                            const std::vector<DriveFile>& playlist,
                            size_t index) {
    if (playlist.empty()) return;
    const size_t at = index < playlist.size() ? index : 0;
    const DriveFile& current = playlist[at];
    if (current.id.empty()) return;

    ListeningAlbum album;
    album.providerId = provider ? provider->id() : current.providerId;
    album.provider = provider ? provider->name() : current.provider;

    // The folder is the album identity. Cloud providers fill parentId through
    // the file list; local files fall back to their directory path.
    album.albumId = current.parentId;
    if (album.albumId.empty()) {
        for (const DriveFile& file : playlist) {
            if (!file.parentId.empty()) {
                album.albumId = file.parentId;
                break;
            }
        }
    }
    if (album.albumId.empty()) album.albumId = directoryOf(current.id);
    if (album.albumId.empty()) album.albumId = current.id;

    album.name = current.parentName;
    if (album.name.empty()) {
        for (const DriveFile& file : playlist) {
            if (!file.parentName.empty()) {
                album.name = file.parentName;
                break;
            }
        }
    }
    if (album.name.empty() && looksLikePath(album.albumId))
        album.name = nameOf(album.albumId);
    if (album.name.empty())
        album.name = album.provider.empty() ? current.name : album.provider;

    album.key = album.providerId + "|" + album.albumId;
    album.lastPlayedAt = (int64_t)time(nullptr);
    album.tracks = playlist;
    if (album.tracks.size() > kMaxTracks) album.tracks.resize(kMaxTracks);
    album.index = std::min(at, album.tracks.size() - 1);

    std::lock_guard<std::mutex> lock(this->mutex);

    // The artwork is scraped later by the player; keep the one already stored
    // when the same album is played again.
    for (auto it = this->entries.begin(); it != this->entries.end(); ++it) {
        if (it->key == album.key) {
            album.coverPath = it->coverPath;
            this->entries.erase(it);
            break;
        }
    }
    this->entries.insert(this->entries.begin(), std::move(album));
    if (this->entries.size() > kMaxAlbums)
        this->entries.resize(kMaxAlbums);
    this->revisionValue++;
    this->save();
}

void ListeningStore::setCover(const std::shared_ptr<DriveProvider>& provider,
                              const std::vector<DriveFile>& playlist,
                              size_t index, const std::string& coverPath) {
    if (playlist.empty() || coverPath.empty()) return;
    const size_t at = index < playlist.size() ? index : 0;
    const DriveFile& current = playlist[at];
    const std::string providerId =
        provider ? provider->id() : current.providerId;

    // Same identity rules as record(), so the cover lands on the entry the
    // shelf already shows.
    std::string albumId = current.parentId;
    if (albumId.empty()) {
        for (const DriveFile& file : playlist) {
            if (!file.parentId.empty()) {
                albumId = file.parentId;
                break;
            }
        }
    }
    if (albumId.empty()) albumId = directoryOf(current.id);
    if (albumId.empty()) albumId = current.id;
    const std::string key = providerId + "|" + albumId;

    std::lock_guard<std::mutex> lock(this->mutex);
    for (ListeningAlbum& entry : this->entries) {
        if (entry.key != key) continue;
        if (entry.coverPath == coverPath) return;
        entry.coverPath = coverPath;
        this->revisionValue++;
        this->save();
        return;
    }
}

void ListeningStore::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(this->mutex);
    for (auto it = this->entries.begin(); it != this->entries.end(); ++it) {
        if (it->key != key) continue;
        this->entries.erase(it);
        this->revisionValue++;
        this->save();
        return;
    }
}

void ListeningStore::clear() {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->entries.empty()) return;
    this->entries.clear();
    this->revisionValue++;
    this->save();
}

void ListeningStore::reload() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->entries.clear();
    this->load();
    this->revisionValue++;
}

void ListeningStore::load() {
    std::ifstream input(nxkit::dataPath(kFileName));
    if (!input.is_open()) return;

    nlohmann::json root = nlohmann::json::parse(input, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return;

    for (const auto& item : root) {
        if (this->entries.size() >= kMaxAlbums) break;
        if (!item.is_object()) continue;

        ListeningAlbum album;
        album.key = item.value("key", std::string());
        album.name = item.value("name", std::string());
        album.providerId = item.value("provider_id", std::string());
        album.provider = item.value("provider", std::string());
        album.albumId = item.value("album_id", std::string());
        album.lastPlayedAt = item.value("played_at", (int64_t)0);
        album.index = item.value("index", (size_t)0);
        album.coverPath = item.value("cover", std::string());

        const auto tracks = item.find("tracks");
        if (tracks != item.end() && tracks->is_array()) {
            for (const auto& entry : *tracks) {
                if (album.tracks.size() >= kMaxTracks) break;
                if (!entry.is_object()) continue;
                DriveFile file;
                file.id = entry.value("id", std::string());
                file.name = entry.value("name", std::string());
                file.size = entry.value("size", (uint64_t)0);
                file.updatedAt = entry.value("modified", (int64_t)0);
                file.thumb = entry.value("thumb", std::string());
                file.parentId = entry.value("parent_id", std::string());
                file.parentName = entry.value("parent_name", std::string());
                file.providerId = entry.value("provider_id", std::string());
                file.provider = entry.value("provider", std::string());
                if (file.id.empty() || file.name.empty()) continue;
                album.tracks.push_back(std::move(file));
            }
        }
        if (album.key.empty()) {
            if (album.albumId.empty()) continue;
            album.key = album.providerId + "|" + album.albumId;
        }
        if (album.name.empty()) album.name = album.provider;
        if (album.name.empty() || album.tracks.empty()) continue;
        if (album.index >= album.tracks.size()) album.index = 0;
        this->entries.push_back(std::move(album));
    }
}

void ListeningStore::save() const {
    nxkit::ensureDataDirectory();

    nlohmann::json root = nlohmann::json::array();
    for (const ListeningAlbum& album : this->entries) {
        nlohmann::json tracks = nlohmann::json::array();
        for (const DriveFile& file : album.tracks) {
            tracks.push_back({{"id", file.id},
                              {"name", file.name},
                              {"size", file.size},
                              {"modified", file.updatedAt},
                              {"thumb", file.thumb},
                              {"parent_id", file.parentId},
                              {"parent_name", file.parentName},
                              {"provider_id", file.providerId},
                              {"provider", file.provider}});
        }
        root.push_back({{"key", album.key},
                        {"name", album.name},
                        {"provider_id", album.providerId},
                        {"provider", album.provider},
                        {"album_id", album.albumId},
                        {"played_at", album.lastPlayedAt},
                        {"index", album.index},
                        {"cover", album.coverPath},
                        {"tracks", std::move(tracks)}});
    }

    std::ofstream output(nxkit::dataPath(kFileName), std::ios::trunc);
    if (!output.is_open()) return;
    output << root.dump(2);
}

}  // namespace cloud
