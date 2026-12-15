//
// cloud: portable backup of config.json + playback / recent stores.
//

#include "cloud/util/config_backup.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "cloud/drive/playback_store.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/drive/favorites_store.hpp"
#include "cloud/util/zip_extract.hpp"
#include "cloud/util/zip_writer.hpp"
#include "nxkit/config.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

const char* const kFiles[] = {"config.json", "positions.json", "recent.json",
                              "favorites.json"};

bool fileExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

bool writeFile(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), (std::streamsize)data.size());
    return out.good();
}

/// Source path of one backup entry: config.json lives wherever Config was
/// loaded from, the stores next to it in the framework data directory.
std::string sourcePath(const std::string& name) {
    if (name == "config.json") {
        const std::string path = nxkit::Config::instance().path();
        return path.empty() ? nxkit::dataPath(name) : path;
    }
    return nxkit::dataPath(name);
}

std::string timeStamp() {
    const time_t now = time(nullptr);
    struct tm tmv {};
    localtime_r(&now, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmv);
    return buf;
}

/// Removes the three entries and the temporary directory an import created.
void cleanImportDirectory(const std::string& directory) {
    for (const char* name : kFiles)
        unlink((directory + name).c_str());
    rmdir(directory.c_str());
}

}  // namespace

std::string configBackupDirectory() {
#ifdef __SWITCH__
    return "sdmc:/switch/AnyCloud/backup/";
#else
    return nxkit::dataPath("backup/");
#endif
}

std::string configBackupPath() {
    return configBackupDirectory() + "anycloud-backup-" + timeStamp() + ".zip";
}

ConfigBackupResult exportConfigBackup(const std::string& zipPath) {
    ConfigBackupResult result;
    if (zipPath.empty()) {
        result.error = "cloud/backup/err_path";
        return result;
    }

    nxkit::ensureDirectory(configBackupDirectory());
    nxkit::ensureDataDirectory();
    // The in-memory config is the source of truth; make sure the file matches.
    nxkit::Config::instance().save();

    std::vector<ZipWriteEntry> items;
    for (const char* name : kFiles) {
        const std::string path = sourcePath(name);
        if (!fileExists(path)) continue;
        ZipWriteEntry item;
        item.name = name;
        item.data = readFile(path);
        items.push_back(std::move(item));
    }
    if (items.empty()) {
        result.error = "cloud/backup/err_nothing";
        return result;
    }

    if (!writeStoredZip(zipPath, items)) {
        result.error = "cloud/backup/err_write";
        return result;
    }
    result.ok = true;
    result.path = zipPath;
    return result;
}

ConfigBackupResult importConfigBackup(const std::string& zipPath) {
    ConfigBackupResult result;
    if (!fileExists(zipPath)) {
        result.error = "cloud/backup/err_open";
        return result;
    }

    // Never overwrite without a way back: keep the current state next to the
    // imported archive.
    nxkit::ensureDirectory(configBackupDirectory());
    const std::string safety =
        configBackupDirectory() + "pre-import-" + timeStamp() + ".zip";
    const ConfigBackupResult saved = exportConfigBackup(safety);
    if (!saved.ok) {
        result.error = saved.error;
        return result;
    }
    result.path = safety;

    const std::string staging = nxkit::dataPath("backup_import/");
    nxkit::ensureDirectory(staging);
    const ZipExtractResult extracted = extractZip(zipPath, staging);
    if (!extracted.ok) {
        cleanImportDirectory(staging);
        result.error = extracted.error.empty() ? "cloud/backup/err_extract"
                                               : extracted.error;
        return result;
    }

    if (!fileExists(staging + "config.json")) {
        cleanImportDirectory(staging);
        result.error = "cloud/backup/err_contents";
        return result;
    }
    // Reject a truncated or hand-edited config before it replaces the live
    // one; the account would otherwise be gone on the next launch.
    const nlohmann::json parsed =
        nlohmann::json::parse(readFile(staging + "config.json"), nullptr, false);
    if (parsed.is_discarded()) {
        cleanImportDirectory(staging);
        result.error = "cloud/backup/err_extract";
        return result;
    }

    int restored = 0;
    for (const char* name : kFiles) {
        const std::string from = staging + name;
        if (!fileExists(from)) continue;
        if (!writeFile(sourcePath(name), readFile(from))) {
            cleanImportDirectory(staging);
            result.error = "cloud/backup/err_write";
            return result;
        }
        restored++;
    }
    cleanImportDirectory(staging);

    if (restored == 0) {
        // The archive had none of our files: the safety copy already put the
        // current state back, so nothing was lost.
        result.error = "cloud/backup/err_contents";
        return result;
    }

    nxkit::Config::instance().load();
    PlaybackStore::instance().reload();
    RecentStore::instance().reload();
    FavoritesStore::instance().reload();
    result.ok = true;
    return result;
}

}  // namespace cloud
