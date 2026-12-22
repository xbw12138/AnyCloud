//
// cloud: provider abstraction for cloud drives (Quark, Aliyun, Baidu, ...).
//

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace cloud {

enum class MediaKind { None, Video, Audio, Image };

struct DriveFile {
    std::string id;
    std::string name;
    bool isDir = false;
    uint64_t size = 0;
    /// Milliseconds since epoch, 0 when unknown.
    int64_t updatedAt = 0;
    /// Provider specific category hint (Quark: 1 == video).
    int category = 0;
    std::string thumb;
    /// Filled in by the library scanner: the folder this file lives in, so the
    /// home screen can group a folder's videos into one series.
    std::string parentId;
    std::string parentName;
    /// Drive this entry belongs to. Only filled for locally stored entries
    /// such as the recent list: `providerId` is the stable id used to resolve
    /// the provider again, `provider` is the display name shown in the UI.
    std::string providerId;
    std::string provider;

    MediaKind mediaKind() const;
};

struct VideoStream {
    std::string resolution;  // "low", "normal", "high", "super", "2k", "4k"
    std::string url;         // playable m3u8, playbackHeaders() must be sent
    int width = 0;
    int height = 0;
    int64_t bitrate = 0;
    int64_t duration = 0;  // seconds
};

struct AccountInfo {
    std::string nickname;
    std::string memberType;
    std::string avatarUrl;
    uint64_t usedCapacity = 0;
    uint64_t totalCapacity = 0;
};

/// True when an error message means the stored credentials are no longer
/// accepted (expired cookie/token), so the user has to sign in again.
bool isAuthError(const std::string& error);

enum class QrStatus {
    Success,   // login finished, credentials are stored
    Waiting,   // not scanned yet
    Scanned,   // scanned, waiting for confirmation
    Expired,   // qr code expired, request a new one
};

/// A cloud drive backend. All methods are asynchronous: callbacks fire on a
/// worker thread, UI code must marshal back with brls::sync.
class DriveProvider {
public:
    virtual ~DriveProvider() = default;

    /// Stable identifier used in config keys, e.g. "quark:quark1" (or
    /// "smb:<connection>" for a saved share).
    virtual std::string id() const = 0;
    /// Id of the saved account behind this instance, "" when it has none.
    /// Account backed drives use "<kind>:<connectionId>" as their id.
    std::string connectionId() const {
        const std::string value = this->id();
        const size_t pos = value.find(':');
        return pos == std::string::npos ? std::string()
                                        : value.substr(pos + 1);
    }
    /// Drive type shared by every account of the same service, e.g. "smb".
    /// The drive picker lists one entry per kind.
    virtual std::string kind() const { return id(); }
    /// Human readable name, e.g. "AnyCloud".
    virtual std::string name() const = 0;
    /// Id of the root directory ("0" on Quark, "root" on Aliyun).
    virtual std::string rootId() const { return "0"; }

    /// Loads persisted credentials (AuthStore). Called once at startup.
    virtual void loadCredentials() = 0;
    virtual bool isLoggedIn() const = 0;
    virtual void logout() = 0;

    // --- QR code login -------------------------------------------------------
    /// Returns the content to encode as a QR code plus an opaque poll token.
    virtual void qrToken(
        std::function<void(const std::string& qrContent, const std::string& token,
                           const std::string& error)> callback) = 0;
    virtual void qrPoll(const std::string& token,
                        std::function<void(QrStatus status, const std::string& error)>
                            callback) = 0;
    /// True when qrToken() returns an image url instead of QR text content.
    virtual bool qrContentIsImage() const { return false; }

    // --- 短信验证码登录 ------------------------------------------------------
    /// 没有扫码入口的网盘（移动云盘、迅雷）改用手机号 + 短信验证码登录，
    /// 登录页会换成输入手机号的表单。
    using SmsCallback = std::function<void(const std::string& error)>;
    virtual bool supportsSmsLogin() const { return false; }
    /// 给手机号发一条登录验证码。
    virtual void sendSmsCode(const std::string& phone, SmsCallback callback) {
        (void)phone;
        callback("cloud/sms/unsupported");
    }
    /// 用验证码换登录凭证，成功后凭证已经落盘。
    virtual void loginWithSmsCode(const std::string& phone,
                                  const std::string& code,
                                  SmsCallback callback) {
        (void)phone;
        (void)code;
        callback("cloud/sms/unsupported");
    }

    // --- 手机网页配对 --------------------------------------------------------
    /// 既没有扫码入口、也没有能在 Switch 上敲的登录表单的网盘（城通）改用
    /// 手机网页配对：Switch 在局域网里起一个小网页，用户在手机上完成登录，
    /// 凭据直接写回主机，不用在手柄上输长串密钥。
    virtual bool supportsPairing() const { return false; }
    /// 手机要访问的地址，startPairing() 成功后才有值。
    virtual std::string pairingUrl() const { return std::string(); }
    /// 启动配对页并开始等待；登录完成时回调一次，error 为空表示成功。
    virtual void startPairing(
        std::function<void(const std::string& error)> callback) {
        (void)callback;
    }
    /// 关掉配对页（离开登录页时调用）。
    virtual void stopPairing() {}

    // --- Account -------------------------------------------------------------
    virtual void accountInfo(
        std::function<void(const AccountInfo& info, const std::string& error)>
            callback) = 0;

    // --- Files ---------------------------------------------------------------
    /// page starts at 1. total is -1 when unknown.
    virtual void listFiles(
        const std::string& dirId, int page, int pageSize,
        std::function<void(const std::vector<DriveFile>& files, int total,
                           const std::string& error)> callback) = 0;

    /// Name search inside one folder (case-insensitive substring). The default
    /// implementation walks the folder page by page, which is what network
    /// shares (SMB / WebDAV) do; drives with a search API override it.
    virtual void searchFiles(
        const std::string& dirId, const std::string& keyword,
        std::function<void(const std::vector<DriveFile>& files, int total,
                           const std::string& error)> callback);

    /// Direct download url of the original file. `headers` contains the extra
    /// http headers (cookie / referer / ua) the player must send.
    virtual void downloadInfo(
        const std::string& fileId,
        std::function<void(const std::string& url, const std::string& headers,
                           const std::string& error)> callback) = 0;

    /// Transcoded video streams, best quality first.
    virtual void videoStreams(
        const std::string& fileId,
        std::function<void(const std::vector<VideoStream>& streams,
                           const std::string& defaultResolution,
                           const std::string& error)> callback) = 0;

    /// Extra http headers the player must attach to every request it makes
    /// for this provider (cookie / referer / user agent). Quark's video CDN
    /// answers 412 Precondition Failed without the cookie, transcoded m3u8
    /// included.
    virtual std::string playbackHeaders() const { return std::string(); }

    /// Headers for cover/thumbnail images. Defaults to the playback set;
    /// drives whose thumbnails live on a different host override it.
    virtual std::string thumbnailHeaders() const { return playbackHeaders(); }

    // --- File operations -----------------------------------------------------
    using SimpleCallback = std::function<void(const std::string& error)>;
    virtual void makeDir(const std::string& parentId, const std::string& name,
                         SimpleCallback callback) = 0;
    virtual void rename(const std::string& fileId, const std::string& newName,
                        SimpleCallback callback) = 0;
    virtual void remove(const std::vector<std::string>& fileIds,
                        SimpleCallback callback) = 0;
    virtual void move(const std::vector<std::string>& fileIds,
                      const std::string& targetDirId, SimpleCallback callback) = 0;

    // --- Upload --------------------------------------------------------------
    using UploadCallback = std::function<void(uint64_t sent, uint64_t total)>;

    /// Whether this drive implements uploadFile(). Providers without a working
    /// upload API hide the upload entry instead of failing at the last step.
    virtual bool supportsUpload() const { return false; }

    /// Uploads one local file into `parentId`. Progress and completion
    /// callbacks fire on a worker thread.
    virtual void uploadFile(const std::string& parentId,
                            const std::string& name,
                            const std::string& localPath,
                            UploadCallback progress, SimpleCallback callback) {
        (void)parentId;
        (void)name;
        (void)localPath;
        (void)progress;
        callback("cloud/upload/unsupported");
    }
};

}  // namespace cloud
