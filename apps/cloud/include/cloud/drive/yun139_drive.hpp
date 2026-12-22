//
// cloud: 中国移动云盘 (yun.139.com) provider.
//
// 没有扫码入口，登录用手机号 + 短信验证码：user-njs.yun.139.com 发码、换票据，
// 之后文件接口走「个人云」host（首次用 route policy 取地址并缓存），每个请求
// 带 mcloud-sign。
//

#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_provider.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {

class Yun139Drive : public DriveProvider {
public:
    explicit Yun139Drive(const Connection& connection);

    std::string id() const override { return "139:" + this->connection.id; }
    std::string kind() const override { return "139"; }
    std::string name() const override { return "移动云盘"; }
    std::string rootId() const override { return kRootId; }

    void loadCredentials() override;
    bool isLoggedIn() const override;
    void logout() override;

    /// 移动云盘只有短信登录，登录页会换成手机号表单。
    bool supportsSmsLogin() const override { return true; }
    void sendSmsCode(const std::string& phone, SmsCallback callback) override;
    void loginWithSmsCode(const std::string& phone, const std::string& code,
                          SmsCallback callback) override;

    /// 没有二维码登录，登录页不会走这两个入口。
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

    std::string playbackHeaders() const override;

    void makeDir(const std::string& parentId, const std::string& name,
                 SimpleCallback callback) override;
    void rename(const std::string& fileId, const std::string& newName,
                SimpleCallback callback) override;
    void remove(const std::vector<std::string>& fileIds,
                SimpleCallback callback) override;
    void move(const std::vector<std::string>& fileIds,
              const std::string& targetDirId, SimpleCallback callback) override;

private:
    /// 根目录 id，实测是 "root"。
    static constexpr const char* kRootId = "root";

    /// 个人云 host，第一次用时取到并存进凭证，之后直接用。
    bool ensureHost(std::string& host, std::string& error);

    /// user-njs 上的请求（发码 / 登录 / route policy），无需签名。
    bool userPost(const std::string& path, const nlohmann::json& body,
                  nlohmann::json& root, std::string& error);
    /// 个人云 host 上带 mcloud-sign 的请求。调用方必须已经在 worker 线程。
    bool cloudPost(const std::string& path, const nlohmann::json& body,
                   nlohmann::json& root, std::string& error);

    /// 当前凭证（"Basic " 后面的 base64 串）。
    std::string authValue() const;
    std::string accountValue() const;

    /// 游标分页：记住 (目录, 页码) 对应的 cursor，第 1 页从空串开始。
    std::string cursorFor(const std::string& dirId, int page);
    void storeCursor(const std::string& dirId, int page,
                     const std::string& nextCursor);

    mutable std::mutex mutex;
    Connection connection;
    CredentialStore store;
    std::string auth;
    std::string account;
    std::string host;

    std::map<std::string, std::vector<std::string>> cursors;
    std::map<std::string, int> loadedCounts;
};

}  // namespace cloud
