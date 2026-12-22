//
// cloud: 天翼云盘 (cloud.189.cn) provider.
//

#pragma once

#include <mutex>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {

class CtyunDrive : public DriveProvider {
public:
    explicit CtyunDrive(const Connection& connection);

    std::string id() const override { return "189:" + this->connection.id; }
    std::string kind() const override { return "189"; }
    std::string name() const override { return "天翼云盘"; }
    /// 天翼云盘的根目录 id 固定是 -11。
    std::string rootId() const override { return "-11"; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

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

    std::string playbackHeaders() const override;

    using JsonCallback =
        std::function<void(const nlohmann::json& json, const std::string& error)>;

private:
    struct Session {
        std::string key;
        std::string secret;
        std::string loginName;
    };

    Session session() const;
    std::string nickname() const;

    /// 一次带签名的 api.cloud.189.cn 请求（同步，调用方自己跑在 worker 线程）。
    nxkit::HttpResult call(const std::string& path, const nxkit::Query& query,
                           const nxkit::Query& form) const;
    void apiCall(const std::string& path, const nxkit::Query& query,
                 const nxkit::Query& form, JsonCallback callback);

    /// 扫码确认后用 redirectURL 换取 sessionKey / sessionSecret。
    bool finishLogin(const std::string& redirectUrl, std::string& error);

    /// 删改接口需要名字和是否为目录，单独查一次文件信息。
    bool fileInfo(const std::string& fileId, nlohmann::json& info,
                  std::string& error);

    mutable std::mutex mutex;
    Connection connection;
    CredentialStore store;
};

}  // namespace cloud
