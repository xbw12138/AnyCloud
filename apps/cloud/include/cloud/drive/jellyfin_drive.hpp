//
// cloud: Jellyfin / Emby media server drive.
//

#pragma once

#include <functional>
#include <mutex>
#include <string>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// Login of a Jellyfin (or Emby) server. The access token is obtained once by
/// AuthenticateByName and then reused for every request, so playback and
/// browsing never need the password again.
struct JellyfinConfig {
    /// Normalized server address, e.g. "http://192.168.1.5:8096".
    std::string url;
    std::string user;
    std::string password;
    std::string token;
    std::string userId;

    bool valid() const {
        return !url.empty() && !token.empty() && !userId.empty();
    }
};

/// Browses movies / shows of a media server as a read-only drive. The listing
/// root holds one entry per library ("Movies", "TV Shows", ...), and the
/// player streams the original file with /Videos/<id>/stream?static=true.
class JellyfinDrive : public DriveProvider {
public:
    explicit JellyfinDrive(const Connection& connection);

    std::string id() const override { return "jellyfin:" + this->connection.id; }
    std::string kind() const override { return "jellyfin"; }
    std::string name() const override { return "Jellyfin / Emby"; }
    std::string rootId() const override { return "views"; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

    /// There is no QR flow: LoginPage shows the address form instead.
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

    /// Direct stream url plus the api key embedded in it; no headers needed.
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

    /// Credentials snapshot, safe to read from any thread.
    JellyfinConfig config() const;

    /// Verifies the account against the server. On success `config` comes back
    /// with the access token and user id filled in; nothing is persisted, so
    /// the caller can store it from the UI thread via applyConfig().
    /// The callback runs on a worker thread.
    void login(const JellyfinConfig& config,
               std::function<void(bool ok, const JellyfinConfig& config,
                                  const std::string& error)> callback);

    /// Persists and activates an account that was verified by login().
    void applyConfig(const JellyfinConfig& config);

private:
    std::string loginError() const;

    mutable std::mutex mutex;
    Connection connection;
    CredentialStore store;
    JellyfinConfig credentials;
    bool configured = false;
};

/// Trims, adds "http://" when no scheme was typed and drops trailing slashes.
std::string jellyfinNormalizeUrl(const std::string& url);

}  // namespace cloud
