//
// cloud: SMB network share drive.
//

#include "cloud/drive/smb_drive.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <vector>

#include <cpr/async.h>
#include <fcntl.h>

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>

#include "cloud/drive/smb_bridge.hpp"

namespace cloud {

namespace {

std::string lowerCase(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return out;
}

/// Directories first, then by name, so the list matches the other drives.
bool entryLess(const DriveFile& left, const DriveFile& right) {
    if (left.isDir != right.isDir) return left.isDir;
    return lowerCase(left.name) < lowerCase(right.name);
}

/// Last component of a share path ("/Movies/星际穿越" -> "星际穿越"). Used as
/// the poster lookup fallback when file names are generic ("47.mp4").
std::string folderLabel(const std::string& dir) {
    std::string path = dir;
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    if (path.empty() || path == "/") return std::string();
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

/// Session config attached to one concrete share. Browse mode (empty share)
/// resolves the share from the path, so every operation gets its own copy.
SmbConfig shareConfig(const SmbConfig& base, const std::string& share) {
    SmbConfig copy = base;
    copy.share = share;
    return copy;
}

bool resolvePath(const SmbConfig& base, const std::string& path,
                 SmbConfig& config, std::string& inner) {
    std::string share;
    if (!smbSplitShare(base, path, share, inner)) return false;
    config = shareConfig(base, share);
    return true;
}

bool writeAll(smb2_context* ctx, smb2fh* file, const char* data, size_t length,
              std::string& error) {
    size_t written = 0;
    while (written < length) {
        int count = smb2_write(ctx, file,
                               (const uint8_t*)data + written,
                               (uint32_t)(length - written));
        if (count <= 0) {
            error = "smb: write failed";
            const char* message = smb2_get_error(ctx);
            if (message && *message) error = std::string("smb: ") + message;
            return false;
        }
        written += (size_t)count;
    }
    return true;
}

}  // namespace

SmbConfig SmbDrive::config() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->credentials;
}

bool SmbDrive::isLoggedIn() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->configured && this->credentials.valid();
}

std::string SmbDrive::loginError() const { return "not logged in"; }

void SmbDrive::loadCredentials() {
    ConnectionStore& store = ConnectionStore::instance();
    const SmbConfig config = store.smbConfig(this->connection.id);
    const bool signedOut = store.smbSignedOut(this->connection.id);

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->credentials = config;
        this->configured = config.valid() && !signedOut;
    }
    // The bridge may be asked for a url before the settings page runs again.
    if (this->isLoggedIn()) {
        SmbBridge::instance().setConfig(this->connection.id, config);
        // Start the listener together with the restored share, so the first
        // media open after a restart does not have to pay for it.
        SmbBridge::instance().start();
    }
}

void SmbDrive::logout() {
    // Keep the share details so the form comes back filled in; only the
    // session ends and the stored "signed out" marker keeps it that way after
    // a restart.
    ConnectionStore::instance().setSmbSignedOut(this->connection.id, true);
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->configured = false;
    }
    SmbBridge::instance().removeConfig(this->connection.id);
}

void SmbDrive::qrToken(
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    callback("", "", "smb: use the share form");
}

void SmbDrive::qrPoll(
    const std::string&,
    std::function<void(QrStatus, const std::string&)> callback) {
    callback(QrStatus::Expired, "smb: use the share form");
}

void SmbDrive::accountInfo(
    std::function<void(const AccountInfo&, const std::string&)> callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(AccountInfo(), loginError());
        return;
    }
    cpr::async([config, callback] {
        SmbSession session(config);
        std::string error;
        if (!session.connect(error)) {
            callback(AccountInfo(), error);
            return;
        }

        AccountInfo info;
        if (config.share.empty()) {
            // Browse mode: the connection is the server, not one share.
            info.nickname = config.user.empty() ? "guest" : config.user;
            info.memberType = config.server;
        } else {
            info.nickname = config.user.empty() ? config.share + " (guest)"
                                                : config.user;
            info.memberType = config.server + " / " + config.share;
        }

        struct smb2_statvfs vfs;
        if (!config.share.empty() &&
            smb2_statvfs(session.handle(), "", &vfs) == 0) {
            uint64_t blockSize = vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize;
            info.totalCapacity = (uint64_t)vfs.f_blocks * blockSize;
            uint64_t free = (uint64_t)vfs.f_bavail * blockSize;
            if (free <= info.totalCapacity)
                info.usedCapacity = info.totalCapacity - free;
        }
        callback(info, "");
    });
}

void SmbDrive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>&, int,
                       const std::string&)> callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback({}, -1, loginError());
        return;
    }
    const std::string dir = smbNormalize(dirId);
    // Browse mode: the root lists the server's shares as folders. Entering one
    // turns the first path component into the share to connect to.
    if (config.share.empty() && dir == "/") {
        cpr::async([config, callback] {
            SmbSession session(config);
            std::string error;
            if (!session.connect(error)) {
                callback({}, -1, error);
                return;
            }
            std::vector<SmbEntry> shares;
            if (!session.enumShares(shares, error)) {
                callback({}, -1, error);
                return;
            }
            std::vector<DriveFile> files;
            files.reserve(shares.size());
            for (const SmbEntry& entry : shares) {
                DriveFile file;
                file.id = "/" + entry.name;
                file.name = entry.name;
                file.isDir = true;
                file.parentId = "/";
                files.push_back(std::move(file));
            }
            callback(files, (int)files.size(), "");
        });
        return;
    }

    SmbConfig sessionConfig = config;
    std::string inner;
    if (!resolvePath(config, dir, sessionConfig, inner)) {
        callback({}, -1, "smb: share is required");
        return;
    }

    cpr::async([sessionConfig, dir, inner, page, pageSize, callback] {
        SmbSession session(sessionConfig);
        std::string error;
        if (!session.connect(error)) {
            callback({}, -1, error);
            return;
        }
        std::vector<SmbEntry> entries;
        if (!session.list(inner, entries, error)) {
            callback({}, -1, error);
            return;
        }

        std::vector<DriveFile> files;
        files.reserve(entries.size());
        for (const SmbEntry& entry : entries) {
            DriveFile file;
            file.id = smbJoin(dir, entry.name);
            file.name = entry.name;
            file.isDir = entry.isDir;
            file.size = entry.size;
            file.updatedAt = entry.mtime * 1000;
            file.parentId = dir;
            if (!entry.isDir) file.parentName = folderLabel(dir);
            files.push_back(std::move(file));
        }
        std::sort(files.begin(), files.end(), entryLess);

        const int total = (int)files.size();
        const int size = pageSize > 0 ? pageSize : 100;
        const int first = (page > 1 ? (page - 1) : 0) * size;
        if (first >= total) {
            callback({}, total, "");
            return;
        }
        const int last = std::min(total, first + size);
        std::vector<DriveFile> slice(files.begin() + first,
                                     files.begin() + last);
        callback(slice, total, "");
    });
}

void SmbDrive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    if (!this->isLoggedIn()) {
        callback("", "", loginError());
        return;
    }
    // The share form starts the local bridge, so this is a plain lookup: no
    // worker hop and no thread creation while the player is opening a file.
    SmbConfig resolved = this->config();
    std::string inner;
    if (!resolvePath(this->config(), fileId, resolved, inner)) {
        callback("", "", "smb: share is required");
        return;
    }
    SmbBridge& bridge = SmbBridge::instance();
    bridge.setConfig(this->connection.id, resolved);
    const std::string url =
        bridge.urlFor(this->connection.id, smbNormalize(inner));
    if (url.empty()) {
        callback("", "", "smb: local bridge is not running");
        return;
    }
    callback(url, "", "");
}

void SmbDrive::videoStreams(
    const std::string&,
    std::function<void(const std::vector<VideoStream>&, const std::string&,
                       const std::string&)> callback) {
    // No transcoding: the player falls back to downloadInfo().
    callback({}, "", "");
}

void SmbDrive::makeDir(const std::string& parentId, const std::string& name,
                       SimpleCallback callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(loginError());
        return;
    }
    SmbConfig sessionConfig = config;
    std::string inner;
    if (!resolvePath(config, smbJoin(parentId, name), sessionConfig, inner)) {
        callback("smb: share is required");
        return;
    }
    const std::string target = smbApiPath(inner);

    cpr::async([sessionConfig, target, callback] {
        SmbSession session(sessionConfig);
        std::string error;
        if (!session.connect(error)) {
            callback(error);
            return;
        }
        if (smb2_mkdir(session.handle(), target.c_str()) != 0)
            callback(session.lastError());
        else
            callback("");
    });
}

void SmbDrive::rename(const std::string& fileId, const std::string& newName,
                      SimpleCallback callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(loginError());
        return;
    }
    SmbConfig sessionConfig = config;
    const std::string sourcePath = smbNormalize(fileId);
    const std::string targetPath = smbJoin(smbParent(sourcePath), newName);
    std::string share, sourceInner, targetShare, targetInner;
    if (!smbSplitShare(config, sourcePath, share, sourceInner) ||
        !smbSplitShare(config, targetPath, targetShare, targetInner) ||
        share != targetShare) {
        callback("smb: share is required");
        return;
    }
    sessionConfig.share = share;
    const std::string source = smbApiPath(sourceInner);
    const std::string target = smbApiPath(targetInner);
    cpr::async([sessionConfig, source, target, callback] {
        SmbSession session(sessionConfig);
        std::string error;
        if (!session.connect(error)) {
            callback(error);
            return;
        }
        if (smb2_rename(session.handle(), source.c_str(), target.c_str()) != 0)
            callback(session.lastError());
        else
            callback("");
    });
}

void SmbDrive::remove(const std::vector<std::string>& fileIds,
                      SimpleCallback callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(loginError());
        return;
    }
    std::vector<std::string> targets;
    targets.reserve(fileIds.size());
    std::string share;
    for (const std::string& id : fileIds) {
        std::string itemShare, inner;
        if (!smbSplitShare(config, id, itemShare, inner)) continue;
        // One session can only delete inside one share; the list normally
        // holds a single directory, so mixed selections are skipped.
        if (share.empty()) share = itemShare;
        if (itemShare != share) continue;
        targets.push_back(smbApiPath(inner));
    }
    if (targets.empty()) {
        callback("smb: share is required");
        return;
    }
    config.share = share;

    cpr::async([config, targets, callback] {
        SmbSession session(config);
        std::string error;
        if (!session.connect(error)) {
            callback(error);
            return;
        }
        for (const std::string& target : targets) {
            smb2_context* ctx = session.handle();
            // Files go through unlink, directories need rmdir.
            int rc = smb2_unlink(ctx, target.c_str());
            if (rc != 0) rc = smb2_rmdir(ctx, target.c_str());
            if (rc != 0) {
                callback(session.lastError());
                return;
            }
        }
        callback("");
    });
}

void SmbDrive::move(const std::vector<std::string>& fileIds,
                    const std::string& targetDirId, SimpleCallback callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(loginError());
        return;
    }
    const std::string targetPath = smbNormalize(targetDirId);
    SmbConfig sessionConfig = config;
    std::string targetShare, targetInner;
    if (!smbSplitShare(config, targetPath, targetShare, targetInner)) {
        callback("smb: share is required");
        return;
    }
    sessionConfig.share = targetShare;
    const std::string targetDir = smbApiPath(targetInner);
    std::vector<std::string> targets;
    targets.reserve(fileIds.size());
    for (const std::string& id : fileIds) {
        std::string share, inner;
        if (!smbSplitShare(config, id, share, inner)) continue;
        if (share != targetShare) continue;
        targets.push_back(smbApiPath(inner));
    }

    cpr::async([sessionConfig, targetDir, targets, callback] {
        SmbSession session(sessionConfig);
        std::string error;
        if (!session.connect(error)) {
            callback(error);
            return;
        }
        for (const std::string& source : targets) {
            const std::string destination =
                smbApiPath(smbJoin(targetDir, smbBaseName(source)));
            if (smb2_rename(session.handle(), source.c_str(),
                            destination.c_str()) != 0) {
                callback(session.lastError());
                return;
            }
        }
        callback("");
    });
}

void SmbDrive::uploadFile(const std::string& parentId, const std::string& name,
                          const std::string& localPath, UploadCallback progress,
                          SimpleCallback callback) {
    SmbConfig config = this->config();
    if (!config.valid()) {
        callback(loginError());
        return;
    }
    SmbConfig sessionConfig = config;
    std::string inner;
    if (!resolvePath(config, smbJoin(parentId, name), sessionConfig, inner)) {
        callback("smb: share is required");
        return;
    }
    const std::string target = smbApiPath(inner);

    cpr::async([sessionConfig, target, localPath, progress, callback] {
        FILE* local = fopen(localPath.c_str(), "rb");
        if (!local) {
            callback("cannot open local file");
            return;
        }
        fseek(local, 0, SEEK_END);
        uint64_t total = (uint64_t)ftell(local);
        fseek(local, 0, SEEK_SET);

        SmbSession session(sessionConfig);
        std::string error;
        if (!session.connect(error)) {
            fclose(local);
            callback(error);
            return;
        }
        smb2_context* ctx = session.handle();
        smb2fh* file = smb2_open(ctx, target.c_str(),
                                 O_WRONLY | O_CREAT | O_TRUNC);
        if (!file) {
            fclose(local);
            callback(session.lastError());
            return;
        }

        std::vector<char> buffer(256 * 1024);
        uint64_t sent = 0;
        bool ok = true;
        while (ok) {
            size_t count = fread(buffer.data(), 1, buffer.size(), local);
            if (count == 0) break;
            if (!writeAll(ctx, file, buffer.data(), count, error)) {
                ok = false;
                break;
            }
            sent += count;
            if (progress) progress(sent, total);
        }
        fclose(local);
        session.closeFile(file);

        if (!ok) {
            // Do not leave a half uploaded file behind.
            smb2_unlink(ctx, target.c_str());
            callback(error.empty() ? "smb: upload failed" : error);
            return;
        }
        if (progress) progress(total, total);
        callback("");
    });
}

}  // namespace cloud
