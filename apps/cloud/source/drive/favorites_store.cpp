//
// cloud: locally persisted list of favorited files and folders.
//

#include "cloud/drive/favorites_store.hpp"

#include <ctime>
#include <fstream>

#include <nlohmann/json.hpp>

#include "cloud/drive/drive_manager.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

const size_t kMaxEntries = 500;
const char* kFileName = "favorites.json";

}  // namespace

FavoritesStore& FavoritesStore::instance() {
    static FavoritesStore store;
    return store;
}

FavoritesStore::FavoritesStore() { this->load(); }

std::vector<DriveFile> FavoritesStore::files() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    std::vector<DriveFile> files;
    files.reserve(this->entries.size());
    for (const FavoriteItem& item : this->entries)
        files.push_back(item.file);
    return files;
}

std::vector<FavoriteItem> FavoritesStore::items() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->entries;
}

void FavoritesStore::add(const DriveFile& input) {
    if (input.id.empty() || input.name.empty()) return;

    DriveFile file = input;
    // Star the drive the entry really came from: browser listings do not fill
    // providerId, so replaying the entry later must resolve the same drive.
    if (file.providerId.empty()) {
        if (auto provider = DriveManager::instance().findByNameOrId(
                file.provider)) {
            file.providerId = provider->id();
            file.provider = provider->name();
        } else if (auto current = DriveManager::instance().current()) {
            file.providerId = current->id();
            file.provider = current->name();
        }
    }

    std::lock_guard<std::mutex> lock(this->mutex);

    // Starring again refreshes the timestamp and moves the entry to the top
    // instead of failing; the folder/file itself keeps its own metadata.
    for (auto it = this->entries.begin(); it != this->entries.end(); ++it) {
        if (it->file.id == file.id && it->file.providerId == file.providerId) {
            this->entries.erase(it);
            break;
        }
    }

    this->entries.insert(this->entries.begin(),
                         FavoriteItem{std::move(file), (int64_t)time(nullptr)});
    if (this->entries.size() > kMaxEntries)
        this->entries.resize(kMaxEntries);

    this->save();
}

bool FavoritesStore::contains(const DriveFile& file) const {
    std::lock_guard<std::mutex> lock(this->mutex);
    for (const FavoriteItem& item : this->entries) {
        const bool sameDrive =
            item.file.providerId.empty() || file.providerId.empty()
                ? item.file.provider == file.provider
                : item.file.providerId == file.providerId;
        if (item.file.id == file.id && item.file.isDir == file.isDir &&
            sameDrive)
            return true;
    }
    return false;
}

void FavoritesStore::remove(const DriveFile& file) {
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

void FavoritesStore::clear() {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->entries.empty()) return;
    this->entries.clear();
    this->save();
}

void FavoritesStore::reload() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->entries.clear();
    this->load();
}

void FavoritesStore::load() {
    std::ifstream input(nxkit::dataPath(kFileName));
    if (!input.is_open()) return;

    nlohmann::json root = nlohmann::json::parse(input, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return;

    for (const auto& item : root) {
        if (this->entries.size() >= kMaxEntries) break;
        if (!item.is_object()) continue;

        DriveFile file;
        file.id = item.value("id", "");
        file.name = item.value("name", "");
        file.isDir = item.value("is_dir", false);
        file.size = item.value("size", (uint64_t)0);
        file.updatedAt = item.value("modified", (int64_t)0);
        file.thumb = item.value("thumb", "");
        file.parentId = item.value("parent", "");
        file.parentName = item.value("parent_name", std::string());
        file.providerId = item.value("provider_id", "");
        file.provider = item.value("provider", "");
        if (file.id.empty() || file.name.empty()) continue;
        // Records written before provider ids existed only stored the name.
        if (file.providerId.empty() && !file.provider.empty()) {
            if (auto provider =
                    DriveManager::instance().findByNameOrId(file.provider)) {
                file.providerId = provider->id();
                file.provider = provider->name();
            }
        }
        int64_t addedAt = item.value("added_at", (int64_t)0);
        if (addedAt > 100000000000LL) addedAt /= 1000;
        this->entries.push_back(FavoriteItem{std::move(file), addedAt});
    }
}

void FavoritesStore::save() const {
    nxkit::ensureDataDirectory();

    nlohmann::json root = nlohmann::json::array();
    for (const FavoriteItem& item : this->entries) {
        const DriveFile& file = item.file;
        root.push_back({{"id", file.id},
                        {"name", file.name},
                        {"is_dir", file.isDir},
                        {"size", file.size},
                        {"modified", file.updatedAt},
                        {"thumb", file.thumb},
                        {"provider_id", file.providerId},
                        {"provider", file.provider},
                        {"parent", file.parentId},
                        {"parent_name", file.parentName},
                        {"added_at", item.addedAt}});
    }

    std::ofstream output(nxkit::dataPath(kFileName), std::ios::trunc);
    if (!output.is_open()) return;
    output << root.dump(2);
}

}  // namespace cloud
