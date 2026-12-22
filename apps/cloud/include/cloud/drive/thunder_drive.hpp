//
// cloud: 迅雷云盘 provider (pan.xunlei.com).
//

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {

/// 迅雷云盘。只能手机号 + 短信验证码登录：登录域 xluser-ssl.xunlei.com，
/// 网盘接口 api-pan.xunlei.com/drive/v1（和 alist 的迅雷驱动同一套接口）。
class ThunderDrive : public DriveProvider {
public:
    explicit ThunderDrive(const Connection& connection);

    std::string id() const override { return "xunlei:" + this->connection.id; }
    std::string kind() const override { return "xunlei"; }
    std::string name() const override { return "迅雷云盘"; }
    /// 根目录的 parent_id 是空字符串。
    std::string rootId() const override { return ""; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

    /// 迅雷没有扫码登录，登录页会用手机号验证码表单。
    void qrToken(
        std::function<void(const std::string& qrContent, const std::string& token,
                           const std::string& error)> callback) override;
    void qrPoll(const std::string& token,
                std::function<void(QrStatus status, const std::string& error)>
                    callback) override;

    bool supportsSmsLogin() const override { return true; }
    void sendSmsCode(const std::string& phone, SmsCallback callback) override;
    void loginWithSmsCode(const std::string& phone, const std::string& code,
                          SmsCallback callback) override;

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
    /// 落盘 access_token / refresh_token / expires_at / user_id。
    void saveSession(const std::string& access, const std::string& refresh,
                     int64_t expiresAt, const std::string& userId);
    void clearSession();

    /// 调用网盘接口前确保 access_token 有效，过期就先用 refresh_token 换新的。
    bool ensureToken(std::string& token, std::string& error);

    /// 申领一次性 captcha 令牌（发码、登录各要一个，action 不同）。
    bool fetchCaptchaToken(const std::string& action,
                           const nlohmann::json& meta, std::string& token,
                           std::string& error);
    /// POST 一个 xluser 登录接口，返回解析后的 json。
    bool authPost(const std::string& path, const nlohmann::json& body,
                  const std::string& captchaToken, nlohmann::json& root,
                  std::string& error);

    /// 带 Authorization / x-client-id / x-device-id 的网盘请求客户端。
    nxkit::HttpClient driveClient(const std::string& token) const;

    /// 网盘接口还要一次人机校验令牌，失效（error_code 9）时按 action 重新申领。
    bool refreshCaptchaToken(const std::string& action, std::string& error);
    /// 网盘 GET：校验令牌失效时自动换一个再重试一次。
    bool driveGet(const std::string& token, const std::string& path,
                  const nxkit::Query& query, nlohmann::json& root,
                  std::string& error);

    /// 列表接口只给 next_page_token：按目录记下每页的起始 token 与已加载条数。
    std::string markerFor(const std::string& dirId, int page);
    void storeMarker(const std::string& dirId, int page,
                     const std::string& nextMarker);

    mutable std::mutex mutex;
    Connection connection;
    CredentialStore store;

    std::string accessToken;
    std::string refreshToken;
    std::string userId;
    std::string nickname;
    /// 网盘接口的 x-captcha-token：登录时可能顺带拿到，过期后现领现用。
    std::string captchaToken;
    int64_t expiresAt = 0;

    /// 验证码要跨两次调用（发码 -> 校验），这里记下发码时拿到的手机号与 id。
    std::string pendingPhone;
    std::string verificationId;

    std::unordered_map<std::string, std::vector<std::string>> markers;
    std::unordered_map<std::string, int> loadedCounts;
};

}  // namespace cloud
