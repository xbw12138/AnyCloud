//
// cloud: 城通网盘 (ctfile.com) provider.
//

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// 城通网盘只有 rest.ctfile.com/v1 这一套接口：没有二维码，账号密码/短信接口
/// 又要求先在浏览器拿到 vc_checksum，所以登录走「手机网页配对」——Switch 在
/// 局域网起一个小网页，用户在手机上填手机号 + 短信验证码，主机替他把
/// /user/auth/login 走完，拿到的 token 就是之后每个请求要带的 session。
class CtfileDrive : public DriveProvider {
public:
    explicit CtfileDrive(const Connection& connection);
    ~CtfileDrive() override;

    std::string id() const override { return "ctfile:" + this->connection.id; }
    std::string kind() const override { return "ctfile"; }
    std::string name() const override { return "城通网盘"; }
    /// 城通网盘的根目录固定是 d0。
    std::string rootId() const override { return "d0"; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

    /// 没有二维码：登录页走 supportsPairing() 的分支，这两个只用来兜底。
    void qrToken(std::function<void(const std::string& qrContent,
                                    const std::string& token,
                                    const std::string& error)> callback) override;
    void qrPoll(const std::string& token,
                std::function<void(QrStatus status, const std::string& error)>
                    callback) override;

    bool supportsPairing() const override { return true; }
    std::string pairingUrl() const override;
    void startPairing(
        std::function<void(const std::string& error)> callback) override;
    void stopPairing() override;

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

private:
    std::string session() const;
    std::string nickname() const;

    /// 一次 POST JSON。`session` 为空时不带 session 字段（登录接口用），
    /// code 401 / 非 200 都翻成能直接给用户看的中文。
    bool postRaw(const std::string& session, const std::string& path,
                 const nlohmann::json& body, nlohmann::json& out,
                 std::string& error) const;
    /// 带当前账号 session 的请求。
    bool call(const std::string& path, const nlohmann::json& body,
              nlohmann::json& out, std::string& error) const;

    /// 配对网页的两步：发验证码、用验证码换 session，返回给网页的 JSON。
    nlohmann::json pairSendCode(const std::string& phone);
    nlohmann::json pairLogin(const std::string& phone, const std::string& code);

    /// 拉一整层（子目录 + 文件），成功时写进缓存。
    bool fetchFolder(const std::string& dirId, std::vector<DriveFile>& files,
                     std::string& error);

    mutable std::mutex mutex;
    Connection connection;
    CredentialStore store;
    /// 配对线程不该在 provider 已经销毁后再碰它。
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    std::function<void(const std::string& error)> pairCallback;
    /// 配对时发验证码拿到的校验信息，登录那一步要一起提交。
    std::string pendingPhone;
    std::string pendingTimestamp;
    std::string pendingChecksum;

    /// 城通一次返回整层目录，翻页时从缓存里切片，避免重复请求。
    mutable std::mutex cacheMutex;
    std::string cachedDir;
    std::vector<DriveFile> cachedFiles;
};

}  // namespace cloud
