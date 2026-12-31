//
// cloud: locally persisted list of recently opened media files.
//

#include "cloud/drive/recent_store.hpp"

#include <ctime>
#include <fstream>
#include <map>

#include <nlohmann/json.hpp>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

const size_t kMaxEntries = 50;
const char* kFileName = "recent.json";

/// File servers address entries by posix path ("/D/Video/1.mkv"); cloud drives
/// use opaque ids, so a leading slash identifies a share.
bool looksLikePathId(const std::string& id) {
    return !id.empty() && id[0] == '/';
}

/// Directory part of a posix path id, used to group entries of one folder.
std::string folderOf(const std::string& id) {
    const size_t slash = id.find_last_of('/');
    return slash == std::string::npos ? std::string() : id.substr(0, slash);
}

}  // namespace

RecentStore& RecentStore::instance() {
    static RecentStore store;
    return store;
}

RecentStore::RecentStore() { this->load(); }

std::vector<DriveFile> RecentStore::files() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    std::vector<DriveFile> files;
    files.reserve(this->entries.size());
    for (const RecentItem& item : this->entries)
        files.push_back(item.file);
    return files;
}

std::vector<RecentItem> RecentStore::items() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->entries;
}

bool RecentStore::hasVideo() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    for (const RecentItem& item : this->entries)
        if (item.file.mediaKind() == MediaKind::Video) return true;
    return false;
}

void RecentStore::add(const DriveFile& input) {
    if (input.isDir || input.id.empty() || input.name.empty()) return;

    DriveFile file = input;
    // Keep the drive the entry really came from: replaying an old entry while
    // another drive is active must not relabel it.
    if (file.providerId.empty()) {
        if (auto provider = DriveManager::instance().findByNameOrId(
                file.provider)) {
            file.providerId = provider->id();
            file.provider = provider->name();
        } else if (!looksLikePathId(file.id)) {
            // Posix path ids only exist on file servers. Claiming the active
            // cloud drive here is what turned SMB entries opened from the
            // starred list into unplayable "Baidu" records.
            if (auto current = DriveManager::instance().current()) {
                file.providerId = current->id();
                file.provider = current->name();
            }
        }
    }

    std::lock_guard<std::mutex> lock(this->mutex);

    for (auto it = this->entries.begin(); it != this->entries.end(); ++it) {
        if (it->file.id == file.id &&
            it->file.providerId == file.providerId &&
            it->file.provider == file.provider) {
            this->entries.erase(it);
            break;
        }
    }

    this->entries.insert(this->entries.begin(),
                         RecentItem{std::move(file), (int64_t)time(nullptr)});
    if (this->entries.size() > kMaxEntries)
        this->entries.resize(kMaxEntries);

    this->save();
}

void RecentStore::remove(const DriveFile& file) {
    std::lock_guard<std::mutex> lock(this->mutex);
    for (auto it = this->entries.begin(); it != this->entries.end(); ++it) {
        const bool sameDrive =
            it->file.providerId.empty() || file.providerId.empty()
                ? it->file.provider == file.provider
                : it->file.providerId == file.providerId;
        if (it->file.id == file.id && sameDrive) {
            this->entries.erase(it);
            this->save();
            return;
        }
    }
}

void RecentStore::clear() {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->entries.empty()) return;
    this->entries.clear();
    this->save();
}

void RecentStore::reload() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->entries.clear();
    this->load();
}

void RecentStore::load() {
    std::ifstream input(nxkit::dataPath(kFileName));
    if (!input.is_open()) return;

    nlohmann::json root = nlohmann::json::parse(input, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return;

    bool repaired = false;
    for (const auto& item : root) {
        if (this->entries.size() >= kMaxEntries) break;
        if (!item.is_object()) continue;

        DriveFile file;
        file.id = item.value("id", "");
        file.name = item.value("name", "");
        file.size = item.value("size", (uint64_t)0);
        file.updatedAt = item.value("modified", (int64_t)0);
        file.thumb = item.value("thumb", "");
        file.category = item.value("category", 0);
        file.parentId = item.value("parent", "");
        file.parentName = item.value("parent_name", std::string());
        // Older records only stored the parent path; derive the folder name so
        // the home wall can scrape a poster for generic names like "47.mp4".
        if (file.parentName.empty() && !file.parentId.empty() &&
            file.parentId[0] == '/') {
            std::string path = file.parentId;
            while (path.size() > 1 && path.back() == '/') path.pop_back();
            const size_t slash = path.find_last_of('/');
            file.parentName =
                slash == std::string::npos ? path : path.substr(slash + 1);
            if (file.parentName == "/") file.parentName.clear();
        }
        file.providerId = item.value("provider_id", "");
        file.provider = item.value("provider", "");
        file.isDir = false;
        if (file.id.empty() || file.name.empty()) continue;
        // Records written before drives kept several accounts stored the bare
        // type ("jellyfin") instead of one account. Resolving those against the
        // active account pairs the item with another server, which Emby and
        // Jellyfin reject with "itemId is not valid"; the old single account is
        // the first one of that type, so bind the record to it.
        if (file.providerId.find(':') == std::string::npos &&
            !file.providerId.empty()) {
            const auto connections =
                ConnectionStore::instance().byProvider(file.providerId);
            if (!connections.empty()) {
                file.providerId += ":" + connections.front().id;
                repaired = true;
            }
        } else if (const size_t colon = file.providerId.find(':');
                   colon != std::string::npos) {
            // The account this file was opened from is gone, so the entry can
            // never play again: drop it instead of leaving a dead tile behind.
            // An empty connection list means the saved accounts are not known
            // yet, and then nothing is dropped.
            const std::string kind = file.providerId.substr(0, colon);
            if (!ConnectionStore::instance().byProvider(kind).empty() &&
                !ConnectionStore::instance()
                     .find(file.providerId.substr(colon + 1))
                     .valid())
                continue;
        }
        // Records written before provider ids existed only stored the name.
        if (file.providerId.empty() && !file.provider.empty()) {
            if (auto provider =
                    DriveManager::instance().findByNameOrId(file.provider)) {
                file.providerId = provider->id();
                file.provider = provider->name();
            }
        }
        // Jellyfin / Emby items are named without a file extension, so only the
        // video hint makes them show up on the recent wall. Records written
        // before the hint was persisted get it back here.
        if (file.category == 0 && file.providerId.rfind("jellyfin", 0) == 0) {
            file.category = 1;
            repaired = true;
        }
        // Entries written before "opened_at" existed only carry the file's
        // modification time in milliseconds. Everything on the timeline is
        // compared in seconds, so normalise file values. A missing timestamp
        // stays 0 so the caller can fall back to the stored order.
        int64_t openedAt = item.value("opened_at", (int64_t)0);
        if (openedAt > 100000000000LL) openedAt /= 1000;
        this->entries.push_back(RecentItem{std::move(file), openedAt});
    }

    // Records written before the browsed drive was stamped carry the active
    // cloud drive ("baidu") although their id is a posix path. Only a file
    // server can serve such an id, so those entries borrow the provider of a
    // sibling entry from the same folder. When the connections are not loaded
    // yet nothing is rewritten: the repair runs again on the next start.
    std::map<std::string, std::string> folderProvider;
    for (const RecentItem& item : this->entries) {
        const DriveFile& file = item.file;
        if (!looksLikePathId(file.id) ||
            file.providerId.rfind("smb", 0) != 0)
            continue;
        if (DriveManager::instance().find(file.providerId))
            folderProvider.emplace(folderOf(file.id), file.providerId);
    }
    if (folderProvider.empty()) {
        if (repaired) this->save();
        return;
    }
    for (RecentItem& item : this->entries) {
        DriveFile& file = item.file;
        if (!looksLikePathId(file.id)) continue;
        if (file.providerId.rfind("smb", 0) == 0) continue;
        const auto hit = folderProvider.find(folderOf(file.id));
        if (hit == folderProvider.end()) continue;
        file.providerId = hit->second;
        if (auto provider = DriveManager::instance().find(file.providerId))
            file.provider = provider->name();
        repaired = true;
    }
    if (repaired) this->save();
}

void RecentStore::save() const {
    nxkit::ensureDataDirectory();

    nlohmann::json root = nlohmann::json::array();
    for (const RecentItem& item : this->entries) {
        const DriveFile& file = item.file;
        root.push_back({{"id", file.id},
                        {"name", file.name},
                        {"size", file.size},
                        {"modified", file.updatedAt},
                        {"thumb", file.thumb},
                        {"category", file.category},
                        {"provider_id", file.providerId},
                        {"provider", file.provider},
                        {"parent", file.parentId},
                        {"parent_name", file.parentName},
                        {"opened_at", item.openedAt}});
    }

    std::ofstream output(nxkit::dataPath(kFileName), std::ios::trunc);
    if (!output.is_open()) return;
    output << root.dump(2);
}

}  // namespace cloud
