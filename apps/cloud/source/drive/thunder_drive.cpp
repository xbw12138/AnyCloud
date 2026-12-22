//
// cloud: 迅雷云盘 provider (pan.xunlei.com).
//
// 登录只有一条路：手机号 + 短信验证码（xluser-ssl.xunlei.com）。
//   ① /v1/shield/captcha/init           拿 captcha_token
//   ② /v1/auth/verification             发短信，拿 verification_id
//   ③ /v1/auth/verification/verify      校验验证码，拿 verification_token
//   ④ /v1/shield/captcha/init           再拿一个 captcha_token（action 不同）
//   ⑤ /v1/auth/signin                   换 access_token / refresh_token
// 网盘接口照搬 alist 迅雷驱动的路径与字段（api-pan.xunlei.com/drive/v1）。
//

#include "cloud/drive/thunder_drive.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>

#include "cpr/async.h"

using json = nlohmann::json;

namespace cloud {

namespace {

const char* kLoginBase = "https://xluser-ssl.xunlei.com";
const char* kDriveBase = "https://api-pan.xunlei.com/drive/v1";
/// 迅雷网页版（pan.xunlei.com）的 client_id，登录与网盘接口都用它。
const char* kClientId = "Xqp0kJBXWhwaTpB6";
const char* kSdkVersion = "3.4.20";
const char* kProtocolVersion = "301";
/// 固定设备号：登录时的 captcha meta 与请求头必须始终一致。
const char* kDeviceId = "div1010000000000000000000000000000";
const char* kOrigin = "https://pan.xunlei.com";
const char* kReferer = "https://pan.xunlei.com/";
/// 不含逗号：mpv 把 http-header-fields 当逗号分隔列表处理。
const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
/// 只列已完成、未进回收站的文件，否则列表里会混进还在转存的任务。
const char* kFilters =
    "{\"phase\":{\"eq\":\"PHASE_TYPE_COMPLETE\"},\"trashed\":{\"eq\":false}}";

std::string jsonString(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_number_integer()) return std::to_string(value.get<int64_t>());
    if (value.is_number_unsigned())
        return std::to_string(value.get<uint64_t>());
    if (value.is_number_float()) {
        char buffer[64] = {};
        std::snprintf(buffer, sizeof(buffer), "%.0f", value.get<double>());
        return buffer;
    }
    if (value.is_boolean()) return value.get<bool>() ? "true" : "false";
    return std::string();
}

int64_t jsonInt(const json& value) {
    if (value.is_number()) return (int64_t)value.get<double>();
    if (value.is_string()) {
        try {
            return (int64_t)std::stoll(value.get<std::string>());
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

uint64_t jsonUint(const json& value) {
    if (value.is_number_unsigned()) return value.get<uint64_t>();
    if (value.is_number_integer()) {
        const int64_t number = value.get<int64_t>();
        return number > 0 ? (uint64_t)number : 0;
    }
    if (value.is_number_float()) return (uint64_t)value.get<double>();
    if (value.is_string()) {
        try {
            return (uint64_t)std::stoull(value.get<std::string>());
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

/// 迅雷的字段经常是 null，直接 value() 会抛 type_error，统一走这几个取值器。
std::string fieldString(const json& obj, const char* key) {
    if (!obj.is_object()) return std::string();
    const auto it = obj.find(key);
    return it == obj.end() ? std::string() : jsonString(*it);
}

int64_t fieldInt(const json& obj, const char* key, int64_t fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return fallback;
    return jsonInt(*it);
}

uint64_t fieldUint(const json& obj, const char* key) {
    if (!obj.is_object()) return 0;
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return 0;
    return jsonUint(*it);
}

bool fieldBool(const json& obj, const char* key, bool fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

json fieldArray(const json& obj, const char* key) {
    if (!obj.is_object()) return json::array();
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_array()) return json::array();
    return *it;
}

/// 讯雷要求手机号写成 "+86 13800000000"（+86 后一个空格），全程一致。
std::string formatPhone(const std::string& raw) {
    std::string digits;
    for (char c : raw) {
        if (c >= '0' && c <= '9') digits += c;
    }
    if (digits.size() == 13 && digits.compare(0, 2, "86") == 0)
        digits = digits.substr(2);
    if (digits.size() != 11) return std::string();
    return "+86 " + digits;
}

std::string networkError(const nxkit::HttpResult& result) {
    if (!result.error.empty())
        return "网络请求失败，请检查网络后重试（" + result.error + "）";
    return "网络请求失败，请检查网络后重试（HTTP " +
           std::to_string(result.status) + "）";
}

/// 登录接口的错误：{"error":"invalid_verification_code","error_code":4014,...}
std::string authErrorMessage(const json& root) {
    if (!root.is_object()) return std::string();
    const std::string code = fieldString(root, "error");
    const int64_t number = fieldInt(root, "error_code", 0);
    if (code.empty() && number == 0) return std::string();

    if (code == "invalid_verification_code" || number == 4014)
        return "迅雷云盘: 验证码错误或已过期，请重新获取";
    // 9 是验证码令牌过期（alist 里同样按这个错误码处理）。
    if (number == 9 || code.find("captcha") != std::string::npos)
        return "迅雷云盘: 人机校验已过期，请重新获取验证码";

    std::string message = fieldString(root, "error_description");
    if (message.empty()) message = fieldString(root, "error_message");
    if (message.empty()) message = code;
    if (message.empty()) message = "登录失败（" + std::to_string(number) + "）";
    return "迅雷云盘: " + message;
}

/// 网盘接口的错误：{"error":"...","error_code":...,"error_description":"..."}
std::string driveError(const nxkit::HttpResult& result, const json& root) {
    if (!result.ok) {
        // token 过期时网盘接口回 401，提示用户重新登录。
        if (result.status == 401) return "未登录，请重新登录迅雷云盘";
        // 其它 4xx 服务端会带上原因（例如参数不认识），显示出来便于排查。
        if (!root.is_object()) return networkError(result);
        std::string message = fieldString(root, "error_description");
        if (message.empty()) message = fieldString(root, "error_message");
        if (message.empty()) message = fieldString(root, "message");
        if (message.empty()) message = fieldString(root, "error");
        if (message.empty()) return networkError(result);
        return "迅雷云盘: " + message + "（HTTP " +
               std::to_string(result.status) + "）";
    }
    if (root.is_discarded())
        return "迅雷云盘: 服务器返回了无法解析的数据";

    const std::string code = fieldString(root, "error");
    const int64_t number = fieldInt(root, "error_code", 0);
    if (code.empty() && number == 0) return std::string();
    if (number == 401 || code == "unauthenticated" ||
        code.find("token_expired") != std::string::npos)
        return "未登录，请重新登录迅雷云盘";

    std::string message = fieldString(root, "error_description");
    if (message.empty()) message = fieldString(root, "error_message");
    if (message.empty()) message = code;
    if (message.empty()) message = "请求失败（" + std::to_string(number) + "）";
    return "迅雷云盘: " + message;
}

/// Days since 1970-01-01 for a proleptic Gregorian date.
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/// 迅雷的 modified_time 形如 "2024-03-05T12:34:56.000+08:00"，
/// 转成毫秒时间戳（0 表示解析失败）。
int64_t parseIsoTime(const std::string& value) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (std::sscanf(value.c_str(), "%d-%d-%d%*c%d:%d:%d", &year, &month, &day,
                    &hour, &minute, &second) != 6)
        return 0;
    int64_t stamp =
        (daysFromCivil(year, (unsigned)month, (unsigned)day) * 86400 +
         hour * 3600 + minute * 60 + second) *
        1000;

    // 时区后缀：带偏移的时间要换算成 UTC，否则排序会差几个小时。
    size_t pos = value.find('T');
    if (pos == std::string::npos) pos = value.find(' ');
    if (pos == std::string::npos) return stamp;
    pos += 9;  // 跳过 "HH:MM:SS"
    if (pos < value.size() && value[pos] == '.') {
        pos++;
        while (pos < value.size() && value[pos] >= '0' && value[pos] <= '9')
            pos++;
    }
    if (pos >= value.size() ||
        (value[pos] != '+' && value[pos] != '-'))
        return stamp;
    const int sign = value[pos] == '-' ? -1 : 1;
    int offsetHour = 0, offsetMinute = 0;
    if (std::sscanf(value.c_str() + pos + 1, "%d:%d", &offsetHour,
                    &offsetMinute) < 1)
        return stamp;
    stamp -= (int64_t)sign * (offsetHour * 60 + offsetMinute) * 60 * 1000;
    return stamp;
}

/// cpr 的线程池：裸 detached thread 在 Switch 上会崩。
void runAsync(std::function<void()> task) {
    cpr::async([task = std::move(task)]() mutable {
        try {
            task();
        } catch (const std::exception&) {
            // 兜底：网络层已经把失败都转成了错误文案。
        }
    });
}

}  // namespace

ThunderDrive::ThunderDrive(const Connection& connection)
    : connection(connection), store("xunlei", connection.id) {}

// -----------------------------------------------------------------------------
// 凭证
// -----------------------------------------------------------------------------

void ThunderDrive::loadCredentials() {
    std::lock_guard<std::mutex> lock(mutex);
    accessToken = this->store.get("access_token");
    refreshToken = this->store.get("refresh_token");
    userId = this->store.get("user_id");
    nickname = this->store.get("nickname");
    captchaToken = this->store.get("captcha_token");
    const std::string expires = this->store.get("expires_at");
    expiresAt = expires.empty() ? 0 : (int64_t)std::strtoll(expires.c_str(),
                                                            nullptr, 10);
}

bool ThunderDrive::isLoggedIn() const {
    std::lock_guard<std::mutex> lock(mutex);
    return !refreshToken.empty();
}

void ThunderDrive::logout() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        pendingPhone.clear();
        verificationId.clear();
    }
    clearSession();
}

void ThunderDrive::saveSession(const std::string& access,
                               const std::string& refresh, int64_t expires,
                               const std::string& user) {
    std::string savedAccess;
    std::string savedRefresh;
    std::string savedUser;
    int64_t savedExpires = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!access.empty()) accessToken = access;
        if (!refresh.empty()) refreshToken = refresh;
        if (!user.empty()) userId = user;
        if (expires > 0) expiresAt = expires;
        savedAccess = accessToken;
        savedRefresh = refreshToken;
        savedUser = userId;
        savedExpires = expiresAt;
    }
    if (!savedAccess.empty()) this->store.set("access_token", savedAccess);
    if (!savedRefresh.empty()) this->store.set("refresh_token", savedRefresh);
    if (!savedUser.empty()) this->store.set("user_id", savedUser);
    this->store.set("expires_at", std::to_string(savedExpires));
}

void ThunderDrive::clearSession() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        accessToken.clear();
        refreshToken.clear();
        userId.clear();
        nickname.clear();
        captchaToken.clear();
        expiresAt = 0;
        markers.clear();
        loadedCounts.clear();
    }
    this->store.remove("access_token");
    this->store.remove("refresh_token");
    this->store.remove("expires_at");
    this->store.remove("user_id");
    this->store.remove("nickname");
    this->store.remove("captcha_token");
}

bool ThunderDrive::ensureToken(std::string& token, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!accessToken.empty() && expiresAt > (int64_t)time(nullptr) + 60) {
            token = accessToken;
            return true;
        }
    }

    std::string refresh;
    {
        std::lock_guard<std::mutex> lock(mutex);
        refresh = refreshToken;
    }
    if (refresh.empty()) {
        error = "未登录，请使用手机号验证码登录迅雷云盘";
        return false;
    }

    nxkit::HttpClient client;
    client.setBaseUrl(kLoginBase);
    client.setHeader("User-Agent", kUserAgent);
    client.setHeader("x-client-id", kClientId);
    client.setTimeout(20000);
    nxkit::HttpResult result = client.postJson(
        "/v1/auth/token", {},
        {{"client_id", kClientId},
         {"grant_type", "refresh_token"},
         {"refresh_token", refresh}});
    if (!result.ok) {
        error = networkError(result);
        return false;
    }
    json root = result.json();
    const std::string access = fieldString(root, "access_token");
    if (access.empty()) {
        // refresh_token 也被拒了：只能重新做一次短信登录。
        error = "未登录，迅雷云盘登录已失效，请重新登录";
        clearSession();
        return false;
    }
    const std::string nextRefresh = fieldString(root, "refresh_token");
    const int64_t expiresIn = fieldInt(root, "expires_in", 7200);
    saveSession(access, nextRefresh.empty() ? refresh : nextRefresh,
                (int64_t)time(nullptr) + expiresIn - 60,
                fieldString(root, "user_id"));
    token = access;
    return true;
}

// -----------------------------------------------------------------------------
// 手机号 + 短信验证码登录
// -----------------------------------------------------------------------------

bool ThunderDrive::fetchCaptchaToken(const std::string& action,
                                     const json& meta, std::string& token,
                                     std::string& error) {
    nxkit::HttpClient client;
    client.setBaseUrl(kLoginBase);
    client.setHeader("Content-Type", "application/json");
    client.setHeader("x-client-id", kClientId);
    client.setHeader("x-device-id", kDeviceId);
    client.setHeader("User-Agent", kUserAgent);
    client.setTimeout(20000);

    json body = {{"client_id", kClientId},
                 {"action", action},
                 {"device_id", kDeviceId},
                 {"captcha_token", ""},
                 {"meta", meta}};
    nxkit::HttpResult result =
        client.postJson("/v1/shield/captcha/init", {}, body);
    if (!result.ok) {
        error = networkError(result);
        return false;
    }
    json root = result.json();
    if (root.is_discarded()) {
        error = "迅雷云盘: 服务器返回了无法解析的数据";
        return false;
    }
    token = fieldString(root, "captcha_token");
    if (token.empty()) {
        // 有些号码会被要求先过图形/滑块验证，客户端这边没法完成。
        const std::string url = fieldString(root, "url");
        error = url.empty() ? "迅雷云盘: 人机校验失败，请稍后重试"
                            : "迅雷云盘: 需要图形验证，请换个网络后重试";
        return false;
    }
    return true;
}

bool ThunderDrive::authPost(const std::string& path, const json& body,
                            const std::string& captchaToken, json& root,
                            std::string& error) {
    nxkit::HttpClient client;
    client.setBaseUrl(kLoginBase);
    client.setHeader("Content-Type", "application/json");
    client.setHeader("x-client-id", kClientId);
    client.setHeader("x-device-id", kDeviceId);
    client.setHeader("x-sdk-version", kSdkVersion);
    client.setHeader("x-protocol-version", kProtocolVersion);
    client.setHeader("User-Agent", kUserAgent);
    if (!captchaToken.empty())
        client.setHeader("x-captcha-token", captchaToken);
    client.setTimeout(20000);

    nxkit::HttpResult result = client.postJson(path, {}, body);
    if (!result.ok) {
        error = networkError(result);
        return false;
    }
    root = result.json();
    if (root.is_discarded()) {
        error = "迅雷云盘: 服务器返回了无法解析的数据";
        return false;
    }
    return true;
}

void ThunderDrive::sendSmsCode(const std::string& phone,
                               SmsCallback callback) {
    const std::string number = formatPhone(phone);
    if (number.empty()) return callback("迅雷云盘: 手机号格式不正确");

    runAsync([this, number, callback] {
        std::string error;
        std::string captcha;
        // 发码接口同样是受保护操作，先申领一次 captcha 令牌。
        if (!fetchCaptchaToken("POST:/v1/auth/verification",
                               json{{"phone_number", number}}, captcha, error))
            return callback(error);

        json root;
        // device_id 一定要带：网盘接口要靠它认出这个客户端，缺了登录后列表会被
        // 人机校验拦住（no client info found）。
        if (!authPost("/v1/auth/verification",
                      json{{"client_id", kClientId},
                           {"device_id", kDeviceId},
                           {"phone_number", number},
                           {"target", "ANY"},
                           {"usage", "SIGN_IN"}},
                      captcha, root, error))
            return callback(error);
        const std::string message = authErrorMessage(root);
        if (!message.empty()) return callback(message);

        const std::string id = fieldString(root, "verification_id");
        if (id.empty()) return callback("迅雷云盘: 验证码发送失败，请稍后重试");
        // is_user 为 false 说明这个手机号还没注册过迅雷，登录不可能成功。
        if (!fieldBool(root, "is_user", true))
            return callback("迅雷云盘: 该手机号未注册迅雷账号，请先注册");

        {
            std::lock_guard<std::mutex> lock(mutex);
            pendingPhone = number;
            verificationId = id;
        }
        callback("");
    });
}

void ThunderDrive::loginWithSmsCode(const std::string& phone,
                                    const std::string& code,
                                    SmsCallback callback) {
    const std::string number = formatPhone(phone);
    if (number.empty()) return callback("迅雷云盘: 手机号格式不正确");

    runAsync([this, number, code, callback] {
        std::string id;
        std::string expected;
        {
            std::lock_guard<std::mutex> lock(mutex);
            id = verificationId;
            expected = pendingPhone;
        }
        if (id.empty() || expected != number)
            return callback("迅雷云盘: 验证码已失效，请重新获取");

        std::string error;
        // ③ 校验验证码，换 verification_token。
        json verified;
        if (!authPost("/v1/auth/verification/verify",
                      json{{"client_id", kClientId},
                           {"verification_code", code},
                           {"verification_id", id}},
                      "", verified, error))
            return callback(error);
        std::string message = authErrorMessage(verified);
        if (!message.empty()) return callback(message);
        const std::string verificationToken =
            fieldString(verified, "verification_token");
        if (verificationToken.empty())
            return callback("迅雷云盘: 验证码校验失败，请重新获取");

        // ④ signin 也要 captcha，action 与发码时不同。
        std::string captcha;
        if (!fetchCaptchaToken("POST:/v1/auth/signin",
                               json{{"username", number},
                                    {"phone_number", number}},
                               captcha, error))
            return callback(error);

        // ⑤ 换 token。
        json signedIn;
        if (!authPost("/v1/auth/signin",
                      json{{"client_id", kClientId},
                           {"device_id", kDeviceId},
                           {"username", number},
                           {"verification_code", code},
                           {"verification_token", verificationToken}},
                      captcha, signedIn, error))
            return callback(error);
        message = authErrorMessage(signedIn);
        if (!message.empty()) return callback(message);

        const std::string access = fieldString(signedIn, "access_token");
        const std::string refresh = fieldString(signedIn, "refresh_token");
        const std::string user = fieldString(signedIn, "user_id");
        if (access.empty()) return callback("迅雷云盘: 登录失败，请稍后重试");
        // 提前 60 秒判过期，免得刚好卡在边界上。
        const int64_t expiresIn = fieldInt(signedIn, "expires_in", 7200);
        saveSession(access, refresh,
                    (int64_t)time(nullptr) + expiresIn - 60, user);
        // 登录响应如果顺带给了人机校验令牌，先留一个，省掉第一轮重试。
        std::string signedCaptcha = fieldString(signedIn, "captcha_token");
        if (signedCaptcha.empty()) signedCaptcha = captcha;
        if (!signedCaptcha.empty()) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                captchaToken = signedCaptcha;
            }
            this->store.set("captcha_token", signedCaptcha);
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            pendingPhone.clear();
            verificationId.clear();
        }
        callback("");
    });
}

// -----------------------------------------------------------------------------
// 扫码登录（迅雷不支持，登录页会走短信表单）
// -----------------------------------------------------------------------------

void ThunderDrive::qrToken(
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    callback("", "", "迅雷云盘: 请使用手机号验证码登录");
}

void ThunderDrive::qrPoll(
    const std::string&, std::function<void(QrStatus, const std::string&)>
                            callback) {
    callback(QrStatus::Expired, "迅雷云盘: 请使用手机号验证码登录");
}

// -----------------------------------------------------------------------------
// 账号
// -----------------------------------------------------------------------------

void ThunderDrive::accountInfo(
    std::function<void(const AccountInfo&, const std::string&)> callback) {
    runAsync([this, callback] {
        AccountInfo info;
        std::string token;
        std::string error;
        if (!ensureToken(token, error)) return callback(info, error);
        {
            std::lock_guard<std::mutex> lock(mutex);
            info.nickname = nickname.empty() ? userId : nickname;
        }

        // 昵称能拿到就用真实昵称，拿不到就沿用 user_id。
        nxkit::HttpClient client;
        client.setBaseUrl(kLoginBase);
        client.setHeader("User-Agent", kUserAgent);
        client.setHeader("x-client-id", kClientId);
        client.setBearerToken(token);
        client.setTimeout(15000);
        nxkit::HttpResult result = client.get("/v1/user/me");
        if (result.ok) {
            json root = result.json();
            if (!root.is_discarded()) {
                std::string name = fieldString(root, "nickname");
                if (name.empty()) name = fieldString(root, "name");
                if (name.empty()) name = fieldString(root, "user_name");
                if (!name.empty()) {
                    info.nickname = name;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        nickname = name;
                    }
                    this->store.set("nickname", name);
                }
            }
        }

        // 容量接口没有公开文档，取不到就留 0（页面会隐藏容量条）。
        callback(info, "");
    });
}

// -----------------------------------------------------------------------------
// 文件
// -----------------------------------------------------------------------------

nxkit::HttpClient ThunderDrive::driveClient(const std::string& token) const {
    std::string captcha;
    {
        std::lock_guard<std::mutex> lock(mutex);
        captcha = captchaToken;
    }

    nxkit::HttpClient client;
    client.setBaseUrl(kDriveBase);
    client.setHeader("Authorization", "Bearer " + token);
    client.setHeader("x-client-id", kClientId);
    // 网盘接口要求带上设备号，缺了会直接 400（device_id is empty）。
    client.setHeader("x-device-id", kDeviceId);
    if (!captcha.empty()) client.setHeader("x-captcha-token", captcha);
    client.setHeader("Origin", kOrigin);
    client.setHeader("Referer", kReferer);
    client.setHeader("User-Agent", kUserAgent);
    client.setTimeout(20000);
    return client;
}

bool ThunderDrive::refreshCaptchaToken(const std::string& action,
                                       std::string& error) {
    std::string user;
    {
        std::lock_guard<std::mutex> lock(mutex);
        user = userId;
    }
    json meta = json::object();
    if (!user.empty()) meta["user_id"] = user;

    std::string token;
    if (!this->fetchCaptchaToken(action, meta, token, error)) return false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        captchaToken = token;
    }
    this->store.set("captcha_token", token);
    return true;
}

bool ThunderDrive::driveGet(const std::string& token, const std::string& path,
                            const nxkit::Query& query, json& root,
                            std::string& error) {
    nxkit::HttpClient client = this->driveClient(token);
    nxkit::HttpResult result = client.get(path, query);
    root = result.json();
    error = driveError(result, root);
    if (error.empty()) return true;

    // error_code 9 = 人机校验令牌过期：重新领一个令牌再试一次。
    const bool captchaExpired =
        fieldInt(root, "error_code", 0) == 9 ||
        fieldString(root, "error") == "captcha_invalid";
    if (!captchaExpired) return false;

    std::string captchaError;
    if (!this->refreshCaptchaToken("GET:" + path, captchaError)) {
        error = captchaError;
        return false;
    }
    client = this->driveClient(token);
    result = client.get(path, query);
    root = result.json();
    error = driveError(result, root);
    return error.empty();
}

std::string ThunderDrive::markerFor(const std::string& dirId, int page) {
    const std::string key = dirId.empty() ? "root" : dirId;
    std::lock_guard<std::mutex> lock(mutex);
    if (page <= 1) {
        markers[key].clear();
        loadedCounts[key] = 0;
        return std::string();
    }
    const size_t index = (size_t)(page - 2);
    if (index >= markers[key].size()) return std::string();
    return markers[key][index];
}

void ThunderDrive::storeMarker(const std::string& dirId, int page,
                               const std::string& nextMarker) {
    if (nextMarker.empty()) return;
    const std::string key = dirId.empty() ? "root" : dirId;
    std::lock_guard<std::mutex> lock(mutex);
    auto& list = markers[key];
    if (list.size() == (size_t)(page - 1)) list.push_back(nextMarker);
}

void ThunderDrive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>&, int,
                       const std::string&)> callback) {
    runAsync([this, dirId, page, pageSize, callback] {
        std::string token;
        std::string error;
        if (!ensureToken(token, error))
            return callback(std::vector<DriveFile>{}, -1, error);

        // 根目录的 parent_id 就是空串，不需要替换。
        const std::string parent = dirId;
        const std::string pageToken = markerFor(parent, page);
        if (page > 1 && pageToken.empty()) {
            int loaded = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                loaded = loadedCounts[parent.empty() ? "root" : parent];
            }
            return callback(std::vector<DriveFile>{}, loaded, "");
        }

        int size = pageSize <= 0 ? 100 : pageSize;
        if (size > 100) size = 100;
        // 只发 alist 验证过的参数：迅雷这边多一个不认识的查询参数就会回 400
        // （page_size 就是踩过的坑），分页只认 limit + page_token。
        nxkit::Query query = {
            {"space", ""},
            {"__type", "drive"},
            {"refresh", "true"},
            {"__sync", "true"},
            {"parent_id", parent},
            {"page_token", pageToken},
            {"with_audit", "true"},
            {"limit", std::to_string(size)},
            {"filters", kFilters},
        };

        json root;
        if (!this->driveGet(token, "/files", query, root, error)) {
            if (isAuthError(error)) clearSession();
            return callback(std::vector<DriveFile>{}, -1, error);
        }

        std::vector<DriveFile> files;
        for (const auto& item : fieldArray(root, "files")) {
            DriveFile file;
            file.id = fieldString(item, "id");
            file.name = fieldString(item, "name");
            if (file.id.empty() || file.name.empty()) continue;
            // kind 为 drive#folder 表示目录，其余（drive#file）都是文件。
            file.isDir = fieldString(item, "kind") == "drive#folder";
            file.size = fieldUint(item, "size");
            file.updatedAt = parseIsoTime(fieldString(item, "modified_time"));
            file.thumb = fieldString(item, "thumbnail_link");
            if (file.thumb.empty()) file.thumb = fieldString(item, "icon_link");
            // 带 medias 的文件说明迅雷认识这个视频，主页可以按剧集分组。
            if (!fieldArray(item, "medias").empty()) file.category = 1;
            files.push_back(std::move(file));
        }

        const std::string next = fieldString(root, "next_page_token");
        storeMarker(parent, page, next);

        int loaded = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            loadedCounts[parent.empty() ? "root" : parent] += (int)files.size();
            loaded = loadedCounts[parent.empty() ? "root" : parent];
        }
        callback(files, next.empty() ? loaded : -1, "");
    });
}

void ThunderDrive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    runAsync([this, fileId, callback] {
        std::string token;
        std::string error;
        if (!ensureToken(token, error)) return callback("", "", error);

        json root;
        if (!this->driveGet(token, "/files/" + fileId, {}, root, error))
            return callback("", "", error);

        std::string url = fieldString(root, "web_content_link");
        if (url.empty()) {
            // 没有直链时退回转码/预览流，播放器同样能放。
            for (const auto& media : fieldArray(root, "medias")) {
                const json link = media.is_object() ? media.value("link", json())
                                                    : json();
                const std::string candidate = fieldString(link, "url");
                if (!candidate.empty()) {
                    url = candidate;
                    break;
                }
            }
        }
        if (url.empty()) return callback("", "", "迅雷云盘: 没有可用的下载地址");
        callback(url, playbackHeaders(), "");
    });
}

void ThunderDrive::videoStreams(
    const std::string&,
    std::function<void(const std::vector<VideoStream>&, const std::string&,
                       const std::string&)> callback) {
    // 迅雷没有公开的转码接口，播放器会回落到 downloadInfo() 的直链。
    callback({}, "", "");
}

// -----------------------------------------------------------------------------
// 文件操作
// -----------------------------------------------------------------------------

void ThunderDrive::makeDir(const std::string&, const std::string&,
                           SimpleCallback callback) {
    callback("迅雷云盘: 暂不支持该操作");
}

void ThunderDrive::rename(const std::string&, const std::string&,
                          SimpleCallback callback) {
    callback("迅雷云盘: 暂不支持该操作");
}

void ThunderDrive::remove(const std::vector<std::string>&,
                          SimpleCallback callback) {
    callback("迅雷云盘: 暂不支持该操作");
}

void ThunderDrive::move(const std::vector<std::string>&, const std::string&,
                        SimpleCallback callback) {
    callback("迅雷云盘: 暂不支持该操作");
}

// -----------------------------------------------------------------------------
// 播放头
// -----------------------------------------------------------------------------

std::string ThunderDrive::playbackHeaders() const {
    // 一行一个头：直链所在 CDN 会校验 Referer，UA 必须与请求接口时一致。
    return std::string("Referer: ") + kReferer + "\r\nUser-Agent: " + kUserAgent;
}

}  // namespace cloud
