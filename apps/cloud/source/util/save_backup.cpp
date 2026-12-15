//
// cloud: game save backup (export a title's save data into a zip, restore it).
//

#include "cloud/util/save_backup.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "cloud/util/zip_extract.hpp"
#include "cloud/util/zip_writer.hpp"
#include "nxkit/paths.hpp"

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace cloud {

namespace {

/// Temporary on-device diagnostics for the save data path.
void saveLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/save_debug.log", "a");
#else
    FILE* file = fopen("/tmp/save_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fflush(file);
    fclose(file);
}

constexpr const char* kMountName = "gamesave";
/// Archives are held in memory while they are written / read. A save is
/// capped at a few tens of MB on the console, so anything past this is a
/// sign of a broken listing rather than a real save.
constexpr size_t kMaxSaveBytes = 256u * 1024u * 1024u;

bool fileExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dirExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

uint64_t sizeOf(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return 0;
    return (uint64_t)st.st_size;
}

bool readWholeFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)),
               std::istreambuf_iterator<char>());
    return true;
}

bool writeWholeFile(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), (std::streamsize)data.size());
    return out.good();
}

std::string joinPath(const std::string& left, const std::string& right) {
    if (left.empty()) return right;
    if (right.empty()) return left;
    return left.back() == '/' ? left + right : left + "/" + right;
}

/// Recursively collects the regular files under `root` (a path with a
/// trailing slash). Names in the archive are relative to `root`.
bool collectTree(const std::string& root, const std::string& relative,
                 std::vector<ZipWriteEntry>& entries, size_t& total,
                 std::string& error) {
    DIR* dir = opendir(root.c_str());
    if (!dir) return true;  // empty or unreadable directory

    std::vector<std::string> children;
    while (dirent* raw = readdir(dir)) {
        const std::string name = raw->d_name;
        if (name == "." || name == "..") continue;
        children.push_back(name);
    }
    closedir(dir);

    std::sort(children.begin(), children.end());
    bool ok = true;
    for (const std::string& name : children) {
        const std::string path = root + name;
        const std::string child = joinPath(relative, name);
        if (dirExists(path)) {
            if (!collectTree(path + "/", child, entries, total, error)) {
                ok = false;
                break;
            }
            continue;
        }
        if (!fileExists(path)) continue;

        ZipWriteEntry entry;
        entry.name = child;
        if (!readWholeFile(path, entry.data)) {
            error = "cloud/save/err_read";
            ok = false;
            break;
        }
        total += entry.data.size();
        if (total > kMaxSaveBytes) {
            error = "cloud/save/err_too_big";
            ok = false;
            break;
        }
        entries.push_back(std::move(entry));
    }
    return ok;
}

/// Deletes every entry below `root` (a path with a trailing slash), leaving
/// empty directories behind for the caller to remove.
void clearTree(const std::string& root) {
    DIR* dir = opendir(root.c_str());
    if (!dir) return;
    std::vector<std::string> children;
    while (dirent* raw = readdir(dir)) {
        const std::string name = raw->d_name;
        if (name == "." || name == "..") continue;
        children.push_back(name);
    }
    closedir(dir);

    for (const std::string& name : children) {
        const std::string path = root + name;
        if (dirExists(path)) {
            clearTree(path + "/");
            rmdir(path.c_str());
        } else {
            unlink(path.c_str());
        }
    }
}

/// Copies an extracted staging directory into the mounted save. Empty
/// directories are recreated too, so a save that ships placeholder folders
/// comes back unchanged.
bool copyTree(const std::string& from, const std::string& relative,
              const std::string& to) {
    DIR* dir = opendir(from.c_str());
    if (!dir) return false;

    std::vector<std::string> children;
    while (dirent* raw = readdir(dir)) {
        const std::string name = raw->d_name;
        if (name == "." || name == "..") continue;
        children.push_back(name);
    }
    closedir(dir);

    for (const std::string& name : children) {
        const std::string source = joinPath(from, name);
        const std::string child = joinPath(relative, name);
        const std::string target = to + child;
        if (dirExists(source)) {
            nxkit::ensureDirectory(target + "/");
            if (!copyTree(source, child, to)) return false;
            continue;
        }
        if (!fileExists(source)) continue;
        std::string data;
        if (!readWholeFile(source, data)) return false;
        const size_t slash = target.find_last_of('/');
        if (slash != std::string::npos)
            nxkit::ensureDirectory(target.substr(0, slash + 1));
        if (!writeWholeFile(target, data)) return false;
    }
    return true;
}

#ifdef __SWITCH__

std::string hexTitleId(uint64_t applicationId) {
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%016llx",
             (unsigned long long)applicationId);
    return buffer;
}

/// Title name from the installed NACP. The console reports the save data, not
/// the title, so without this every row would be a hex id. `ns` must already be
/// initialized (the whole listing shares one session).
std::string titleName(uint64_t applicationId) {
    saveLog("title " + hexTitleId(applicationId) + " call");
    void* raw = malloc(sizeof(NsApplicationControlData));
    if (!raw) {
        saveLog("title " + hexTitleId(applicationId) + " malloc failed");
        return std::string();
    }
    u64 actual = 0;
    const Result rc = nsGetApplicationControlData(
        NsApplicationControlSource_Storage, applicationId,
        (NsApplicationControlData*)raw, sizeof(NsApplicationControlData),
        &actual);
    std::string name;
    if (R_SUCCEEDED(rc)) {
        auto* data = (NsApplicationControlData*)raw;
        NacpLanguageEntry* entry = nullptr;
        if (R_SUCCEEDED(nsGetApplicationDesiredLanguage(&data->nacp, &entry)) &&
            entry && entry->name[0])
            name = entry->name;
    }
    saveLog("title " + hexTitleId(applicationId) + " nacp rc=" +
            std::to_string((unsigned long long)rc) + " name=" + name);
    free(raw);
    return name;
}

/// Account that owns the first save of `applicationId`. The info reader is
/// the only place the uid is available, so it is looked up on demand.
bool accountUidFor(uint64_t applicationId, AccountUid& uid) {
    FsSaveDataInfoReader reader;
    if (R_FAILED(fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User)))
        return false;

    bool found = false;
    FsSaveDataInfo infos[32];
    while (!found) {
        s64 read = 0;
        if (R_FAILED(fsSaveDataInfoReaderRead(&reader, infos, 32, &read)) ||
            read <= 0)
            break;
        for (s64 i = 0; i < read; i++) {
            if (infos[i].application_id != applicationId) continue;
            if (infos[i].save_data_type != FsSaveDataType_Account) continue;
            uid = infos[i].uid;
            found = true;
            break;
        }
    }
    fsSaveDataInfoReaderClose(&reader);
    return found;
}

bool mountSave(uint64_t applicationId) {
    AccountUid uid {};
    if (!accountUidFor(applicationId, uid)) return false;
    fsdevUnmountDevice(kMountName);
    return R_SUCCEEDED(fsdevMountSaveData(kMountName, applicationId, uid));
}

void unmountSave(bool commit) {
    if (commit) fsdevCommitDevice(kMountName);
    fsdevUnmountDevice(kMountName);
}

#endif  // __SWITCH__

}  // namespace

std::string saveBackupDirectory() { return nxkit::dataPath("save/"); }

std::string saveArchivePath(const GameSave& save, SaveSlot slot) {
    if (save.titleId.empty()) return std::string();
    const std::string directory = saveBackupDirectory() + save.titleId + "/";
    const std::string path = directory + (slot == SaveSlot::Latest
                                              ? "save.zip"
                                              : "save-prev.zip");
    return fileExists(path) ? path : std::string();
}

std::vector<GameSave> listGameSaves() {
    std::vector<GameSave> saves;
#ifdef __SWITCH__
    saveLog("list: begin");
    FsSaveDataInfoReader reader;
    const Result openRc =
        fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User);
    saveLog("list: reader rc=" + std::to_string((unsigned long long)openRc));
    if (R_FAILED(openRc)) return saves;

    // One ns session for the whole listing: opening / closing it per title is
    // what the first version did.
    const Result nsRc = nsInitialize();
    const bool nsReady = R_SUCCEEDED(nsRc);
    saveLog("list: ns rc=" + std::to_string((unsigned long long)nsRc));

    FsSaveDataInfo infos[32];
    while (true) {
        s64 read = 0;
        const Result rc = fsSaveDataInfoReaderRead(&reader, infos, 32, &read);
        saveLog("list: read rc=" + std::to_string((unsigned long long)rc) +
                " n=" + std::to_string((long long)read));
        if (R_FAILED(rc) || read <= 0) break;
        for (s64 i = 0; i < read; i++) {
            const FsSaveDataInfo& info = infos[i];
            if (info.save_data_type != FsSaveDataType_Account) continue;
            if (info.application_id == 0) continue;
            saveLog("item " + hexTitleId(info.application_id) + " type=" +
                    std::to_string((int)info.save_data_type) + " size=" +
                    std::to_string((unsigned long long)info.size));
            const bool known =
                std::any_of(saves.begin(), saves.end(),
                            [&info](const GameSave& save) {
                                return save.applicationId == info.application_id;
                            });
            if (known) continue;
            GameSave save;
            save.applicationId = info.application_id;
            save.titleId = hexTitleId(info.application_id);
            save.title = titleName(info.application_id);
            if (save.title.empty()) save.title = save.titleId;
            save.size = info.size;
            save.backupPath = saveArchivePath(save, SaveSlot::Latest);
            if (!save.backupPath.empty()) save.backupSize = sizeOf(save.backupPath);
            saves.push_back(std::move(save));
        }
    }
    fsSaveDataInfoReaderClose(&reader);
    if (nsReady) nsExit();

    std::sort(saves.begin(), saves.end(),
              [](const GameSave& a, const GameSave& b) {
                  return a.title < b.title;
              });
    saveLog("list: done n=" + std::to_string((long long)saves.size()));
#endif
    return saves;
}

SaveBackupResult exportGameSave(const GameSave& save) {
    SaveBackupResult result;
#ifndef __SWITCH__
    (void)save;
    result.error = "cloud/save/err_unsupported";
#else
    if (save.applicationId == 0) {
        result.error = "cloud/save/err_args";
        return result;
    }
    const std::string directory = saveBackupDirectory() + save.titleId + "/";
    nxkit::ensureDirectory(directory);
    const std::string latest = directory + "save.zip";
    const std::string previous = directory + "save-prev.zip";

    if (!mountSave(save.applicationId)) {
        result.error = "cloud/save/err_mount";
        return result;
    }
    std::vector<ZipWriteEntry> entries;
    size_t total = 0;
    std::string error;
    collectTree(std::string(kMountName) + ":/", std::string(), entries, total,
                error);
    unmountSave(false);

    if (!error.empty()) {
        result.error = error;
        return result;
    }
    if (entries.empty()) {
        result.error = "cloud/save/err_empty";
        return result;
    }

    // Keep the previous archive so a restore can be undone one step.
    if (fileExists(latest)) {
        unlink(previous.c_str());
        rename(latest.c_str(), previous.c_str());
    }
    if (!writeStoredZip(latest, entries)) {
        result.error = "cloud/save/err_write";
        return result;
    }
    result.ok = true;
    result.path = latest;
#endif
    return result;
}

SaveBackupResult importGameSaveArchive(const GameSave& save,
                                       const std::string& zipPath) {
    SaveBackupResult result;
#ifndef __SWITCH__
    (void)save;
    (void)zipPath;
    result.error = "cloud/save/err_unsupported";
#else
    if (save.applicationId == 0 || !fileExists(zipPath)) {
        result.error = "cloud/save/err_open";
        return result;
    }

    // Unpack next to the saves first: a truncated archive must fail before the
    // console's save data is touched.
    const std::string staging = nxkit::dataPath("save_staging/");
    nxkit::ensureDirectory(staging);
    clearTree(staging);
    const ZipExtractResult extracted = extractZip(zipPath, staging);
    if (!extracted.ok) {
        clearTree(staging);
        rmdir(staging.c_str());
        // zip_extract reports English technical strings; the page shows a
        // translated message instead.
        result.error = "cloud/save/err_extract";
        return result;
    }

    if (!mountSave(save.applicationId)) {
        clearTree(staging);
        rmdir(staging.c_str());
        result.error = "cloud/save/err_mount";
        return result;
    }
    const std::string root = std::string(kMountName) + ":/";
    clearTree(root);
    const bool copied = copyTree(staging, std::string(), root);
    unmountSave(copied);

    clearTree(staging);
    rmdir(staging.c_str());
    if (!copied) {
        result.error = "cloud/save/err_write";
        return result;
    }
    result.ok = true;
    result.path = zipPath;
#endif
    return result;
}

SaveBackupResult importGameSave(const GameSave& save, SaveSlot slot) {
    const std::string path = saveArchivePath(save, slot);
    if (path.empty()) {
        SaveBackupResult result;
        result.error = "cloud/save/err_no_backup";
        return result;
    }
    return importGameSaveArchive(save, path);
}

}  // namespace cloud
