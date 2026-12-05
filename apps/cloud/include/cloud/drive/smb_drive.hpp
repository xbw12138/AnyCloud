//
// cloud: SMB (CIFS) network share drive.
//

#pragma once

#include <mutex>
#include <string>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"
#include "cloud/drive/smb_session.hpp"

namespace cloud {

/// A windows/Samba share mounted through libsmb2. File ids are the absolute
/// path inside the share ("/" is the share root), which keeps rename, move and
/// delete trivial. Playback goes through SmbBridge, a localhost http server.
/// One instance is created per saved connection.
class SmbDrive : public DriveProvider {
public:
    explicit SmbDrive(const Connection& connection)
        : connection(connection) {}

    std::string id() const override { return "smb:" + connection.id; }
    std::string kind() const override { return "smb"; }
    // Shares are labelled with their type so they cannot be mistaken for a
    // cloud account with the same name. A browse connection (no share) names
    // the server, otherwise the label would keep the previous share.
    std::string name() const override {
        const SmbConfig current = this->config();
        if (current.share.empty() && !current.server.empty())
            return "smb:" + current.server;
        return connection.name.empty() ? "网络邻居(smb)"
                                       : "smb:" + connection.name;
    }
    std::string rootId() const override { return "/"; }

    /// Saved connection this drive belongs to.
    const std::string& connectionId() const { return connection.id; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

    /// There is no QR flow: LoginPage shows the share form instead.
    void qrToken(
        std::function<void(const std::string& qrContent, const std::string& token,
                           const std::string& error)> callback) override;
    void qrPoll(const std::string& token,
                std::function<void(QrStatus status, const std::string& error)>
                    callback) override;

    void accountInfo(
        std::function<void(const AccountInfo& info, const std::string& error)>
            callback) override;
    void listFiles(
        const std::string& dirId, int page, int pageSize,
        std::function<void(const std::vector<DriveFile>& files, int total,
                           const std::string& error)> callback) override;
    void downloadInfo(
        const std::string& fileId,
        std::function<void(const std::string& url, const std::string& headers,
                           const std::string& error)> callback) override;
    void videoStreams(
        const std::string& fileId,
        std::function<void(const std::vector<VideoStream>& streams,
                           const std::string& defaultResolution,
                           const std::string& error)> callback) override;

    void makeDir(const std::string& parentId, const std::string& name,
                 SimpleCallback callback) override;
    void rename(const std::string& fileId, const std::string& newName,
                SimpleCallback callback) override;
    void remove(const std::vector<std::string>& fileIds,
                SimpleCallback callback) override;
    void move(const std::vector<std::string>& fileIds,
              const std::string& targetDirId, SimpleCallback callback) override;

    bool supportsUpload() const override { return true; }
    void uploadFile(const std::string& parentId, const std::string& name,
                    const std::string& localPath, UploadCallback progress,
                    SimpleCallback callback) override;

    /// Credentials snapshot, safe to read from any thread.
    SmbConfig config() const;

private:
    /// "not logged in" makes the UI route back to the share form.
    std::string loginError() const;

    Connection connection;
    mutable std::mutex mutex;
    SmbConfig credentials;
    bool configured = false;
};

}  // namespace cloud
