//
// cloud: 中国移动云盘 (yun.139.com) provider.
//
// 登录：/user/sms/getSmsCode 发码，/user/thirdlogin 换票据。登录响应的 data 是
// AES-128-ECB 的 hex 密文，解出来才有 token / account。之后所有文件接口走
// 「个人云」host（首次用 /user/route/qryRoutePolicy 取到并缓存），带 mcloud-sign：
//   sorted = 对 body 做 encodeURIComponent 后按字符升序排序
//   sign   = upper(MD5(MD5(base64(sorted)) + MD5(ts + ":" + rnd)))
//

#include "cloud/drive/yun139_drive.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <exception>
#include <random>
#include <utility>

#include "cloud/util/crypto.hpp"
#include "cpr/async.h"

using json = nlohmann::json;

namespace cloud {

namespace {

const char* kUserBase = "https://user-njs.yun.139.com";
const char* kReferer = "https://yun.139.com/w/";
const char* kPlaybackReferer = "https://yun.139.com/";
// 逗号在 mpv 的 http-header-fields 里会拆行，这里按 Quark/Aliyun 的做法一个头
// 一行输出（见 playbackHeaders）。
const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
/// 登录响应里 data 的 AES-128 密钥，客户端内置。
const char* kLoginAesKey = "qPqDw263XgFgL3u8";
/// 客户端版本头，服务端会校验。
const char* kClientVersion = "7.14.0";
const char* kDeviceInfo =
    "||9|7.14.0|chrome|120.0.0.0|||windows 10||zh-CN|||";
/// 游标分页只在每页条数稳定时才能按 (目录, 页码) 缓存，所以固定 100 条。
const int kListPageSize = 100;

// 临时诊断：真机上没有控制台，只能写日志文件（与其它网盘驱动一致）。
void netDebugLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fclose(file);
}

std::string snippet(const std::string& body, size_t limit = 200) {
    return body.size() <= limit ? body : body.substr(0, limit) + "...";
}

void runAsync(std::function<void()> task) {
    // 走 cpr 的线程池：Switch 上 detached thread 会崩，异常也必须吞掉。
    cpr::async([task = std::move(task)]() mutable {
        try {
            task();
        } catch (const std::exception& e) {
            netDebugLog(std::string("139: exception ") + e.what());
        }
    });
}

int64_t nowMs() {
    return (int64_t)time(nullptr) * 1000;
}

/// 本地时间 "YYYY-MM-DD HH:MM:SS"，签名里的 ts 必须是本地时区。
std::string localDateTime() {
    std::time_t now = std::time(nullptr);
    std::tm parts{};
    localtime_r(&now, &parts);
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d",
                  parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday,
                  parts.tm_hour, parts.tm_min, parts.tm_sec);
    return buffer;
}

/// JS 的 encodeURIComponent：保留 A-Za-z0-9 - _ . ! ~ * ' ( )，其余按 UTF-8 字节转义。
std::string encodeUriComponent(const std::string& value) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() + value.size() / 4);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '!' || c == '~' || c == '*' || c == '\'' || c == '(' ||
            c == ')') {
            out += (char)c;
            continue;
        }
        out += '%';
        out += hex[c >> 4];
        out += hex[c & 0xf];
    }
    return out;
}

std::string randomToken(size_t length) {
    static const char* chars =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<int> pick(0, 61);
    std::string out;
    out.reserve(length);
    for (size_t i = 0; i < length; i++) out += chars[pick(rng)];
    return out;
}

std::string upperHex(std::string value) {
    for (char& c : value)
        if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    return value;
}

/// header mcloud-sign 的值：ts,rnd,sign
std::string mcloudSign(const std::string& body) {
    const std::string ts = localDateTime();
    const std::string rnd = randomToken(16);
    std::string encoded = encodeUriComponent(body);
    // 服务端也按升序排一遍，顺序错了签名就对不上。
    std::sort(encoded.begin(), encoded.end(), [](char a, char b) {
        return (unsigned char)a < (unsigned char)b;
    });
    const std::string digest = crypto::md5Hex(crypto::base64Encode(encoded));
    const std::string sign =
        crypto::md5Hex(digest + crypto::md5Hex(ts + ":" + rnd));
    return ts + "," + rnd + "," + upperHex(sign);
}

std::string networkError(const nxkit::HttpResult& result) {
    std::string detail = result.error;
    if (detail.empty()) detail = "HTTP " + std::to_string(result.status);
    return "网络失败: " + detail;
}

/// 只取字符串字段；个别字段（size / nextPageCursor）服务端会给数字。
std::string stringValue(const json& value, const char* key) {
    if (!value.is_object() || !value.contains(key)) return std::string();
    const json& item = value[key];
    if (item.is_string()) return item.get<std::string>();
    if (item.is_number()) return item.dump();
    return std::string();
}

json objectValue(const json& value, const char* key) {
    if (!value.is_object() || !value.contains(key)) return json::object();
    const json& item = value[key];
    return item.is_object() ? item : json::object();
}

uint64_t sizeValue(const json& value, const char* key) {
    const std::string text = stringValue(value, key);
    if (text.empty()) return 0;
    try {
        return (uint64_t)std::stoull(text);
    } catch (...) {
        return 0;
    }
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

/// "2024-01-02T15:04:05.999+08:00" -> 毫秒；时区偏移要减掉才是 UTC。
int64_t parseUpdatedAt(const std::string& value) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    double sec = 0;
    if (sscanf(value.c_str(), "%d-%d-%dT%d:%d:%lf", &y, &mo, &d, &h, &mi,
               &sec) != 6)
        return 0;
    int64_t offset = 0;
    const size_t mark = value.find('T');
    if (mark != std::string::npos) {
        for (size_t i = mark; i < value.size(); i++) {
            if (value[i] != '+' && value[i] != '-') continue;
            int oh = 0, om = 0;
            if (sscanf(value.c_str() + i + 1, "%d:%d", &oh, &om) >= 1)
                offset = (int64_t)(oh * 3600 + om * 60) *
                         (value[i] == '-' ? -1 : 1);
            break;
        }
    }
    return (daysFromCivil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 +
            mi * 60 + (int64_t)sec - offset) *
           1000;
}

/// 列表项里的封面地址：优先 Large，没有就取第一个可用的。
std::string pickThumbnail(const json& item) {
    std::string fallback;
    for (const auto& thumb : item.value("thumbnails", json::array())) {
        const std::string url = stringValue(thumb, "url");
        if (url.empty()) continue;
        if (stringValue(thumb, "style") == "Large") return url;
        if (fallback.empty()) fallback = url;
    }
    return fallback;
}

}  // namespace

Yun139Drive::Yun139Drive(const Connection& connection)
    : connection(connection), store("139", connection.id) {}

// -----------------------------------------------------------------------------
// Credentials
// -----------------------------------------------------------------------------

void Yun139Drive::loadCredentials() {
    std::lock_guard<std::mutex> lock(mutex);
    auth = store.get("authorization");
    account = store.get("account");
    host = store.get("host");
}

bool Yun139Drive::isLoggedIn() const {
    std::lock_guard<std::mutex> lock(mutex);
    return !auth.empty();
}

void Yun139Drive::logout() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        auth.clear();
        account.clear();
        host.clear();
        cursors.clear();
        loadedCounts.clear();
    }
    store.remove("authorization");
    store.remove("account");
    store.remove("host");
    store.remove("nickname");
}

std::string Yun139Drive::authValue() const {
    std::lock_guard<std::mutex> lock(mutex);
    return auth;
}

std::string Yun139Drive::accountValue() const {
    std::lock_guard<std::mutex> lock(mutex);
    return account;
}

std::string Yun139Drive::cursorFor(const std::string& dirId, int page) {
    const std::string key = dirId.empty() ? kRootId : dirId;
    std::lock_guard<std::mutex> lock(mutex);
    if (page <= 1) {
        cursors[key].clear();
        loadedCounts[key] = 0;
        return std::string();
    }
    const size_t index = (size_t)(page - 2);
    if (index < cursors[key].size()) return cursors[key][index];
    return std::string();
}

void Yun139Drive::storeCursor(const std::string& dirId, int page,
                              const std::string& nextCursor) {
    if (nextCursor.empty()) return;
    const std::string key = dirId.empty() ? kRootId : dirId;
    std::lock_guard<std::mutex> lock(mutex);
    auto& list = cursors[key];
    if (list.size() == (size_t)(page - 1)) list.push_back(nextCursor);
}

// -----------------------------------------------------------------------------
// HTTP
// -----------------------------------------------------------------------------

bool Yun139Drive::userPost(const std::string& path, const json& body,
                           json& root, std::string& error) {
    nxkit::HttpClient client;
    client.setBaseUrl(kUserBase);
    client.setTimeout(20000);
    client.setHeader("Accept", "application/json, text/plain, */*");
    client.setHeader("caller", "web");
    client.setHeader("CMS-DEVICE", "default");
    client.setHeader("mcloud-channel", "1000101");
    client.setHeader("mcloud-client", "10701");
    client.setHeader("mcloud-version", kClientVersion);
    client.setHeader("Origin", "https://yun.139.com");
    client.setHeader("Referer", kReferer);
    client.setHeader("x-DeviceInfo", kDeviceInfo);
    client.setHeader("x-huawei-channelSrc", "10000034");
    client.setHeader("x-inner-ntwk", "2");
    client.setHeader("x-m4c-caller", "PC");
    client.setHeader("x-m4c-src", "10002");
    client.setHeader("x-SvcType", "1");
    client.setHeader("Inner-Hcy-Router-Https", "1");
    const std::string authHeader = this->authValue();
    if (!authHeader.empty()) client.setHeader("Authorization", "Basic " + authHeader);

    // 发码 / 登录 / route policy 实测不校验 mcloud-sign。
    nxkit::HttpResult result = client.postJson(path, {}, body);
    if (!result.ok) {
        netDebugLog("139: " + path + " failed status=" +
                    std::to_string(result.status) + " error=" + result.error +
                    " body=" + snippet(result.body));
        error = networkError(result);
        return false;
    }
    root = result.json();
    if (root.is_discarded()) {
        error = "移动云盘: 响应解析失败";
        return false;
    }
    if (root.contains("success") && root["success"].is_boolean() &&
        !root["success"].get<bool>()) {
        error = stringValue(root, "message");
        if (error.empty()) error = "移动云盘: 请求失败";
        netDebugLog("139: " + path + " rejected " + snippet(root.dump()));
        return false;
    }
    return true;
}

bool Yun139Drive::cloudPost(const std::string& path, const json& body,
                            json& root, std::string& error) {
    std::string base;
    if (!this->ensureHost(base, error)) return false;
    const std::string payload = body.dump();

    nxkit::HttpClient client;
    client.setTimeout(25000);
    client.setHeader("Accept", "application/json, text/plain, */*");
    client.setHeader("Caller", "web");
    client.setHeader("CMS-DEVICE", "default");
    client.setHeader("Mcloud-Route", "001");
    client.setHeader("mcloud-channel", "1000101");
    client.setHeader("mcloud-client", "10701");
    client.setHeader("mcloud-sign", mcloudSign(payload));
    client.setHeader("mcloud-version", kClientVersion);
    client.setHeader("Origin", "https://yun.139.com");
    client.setHeader("Referer", kReferer);
    client.setHeader("X-Yun-Api-Version", "v1");
    client.setHeader("X-Yun-App-Channel", "10000034");
    client.setHeader("X-Yun-Channel-Source", "10000034");
    client.setHeader("X-Yun-Client-Info",
                     "||13|7.14.0|chrome|120.0.0.0|||windows 10||zh-CN|||"
                     "dW5kZWZpbmVk||");
    client.setHeader("X-Yun-Module-Type", "100");
    client.setHeader("X-Yun-Svc-Type", "1");
    client.setHeader("x-DeviceInfo", kDeviceInfo);
    client.setHeader("x-huawei-channelSrc", "10000034");
    client.setHeader("x-inner-ntwk", "2");
    client.setHeader("x-m4c-caller", "PC");
    client.setHeader("x-m4c-src", "10002");
    client.setHeader("x-SvcType", "1");
    client.setHeader("Inner-Hcy-Router-Https", "1");
    const std::string authHeader = this->authValue();
    if (!authHeader.empty()) client.setHeader("Authorization", "Basic " + authHeader);

    nxkit::HttpResult result = client.postJson(base + path, {}, body);
    if (!result.ok) {
        netDebugLog("139: personal " + path + " failed status=" +
                    std::to_string(result.status) + " error=" + result.error +
                    " body=" + snippet(result.body));
        error = networkError(result);
        return false;
    }
    root = result.json();
    if (root.is_discarded()) {
        error = "移动云盘: 响应解析失败";
        return false;
    }
    if (root.contains("success") && root["success"].is_boolean() &&
        !root["success"].get<bool>()) {
        error = stringValue(root, "message");
        if (error.empty()) error = "移动云盘: 请求失败";
        netDebugLog("139: personal " + path + " rejected " +
                    snippet(root.dump()));
        return false;
    }
    return true;
}

bool Yun139Drive::ensureHost(std::string& host, std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        host = this->host;
    }
    if (!host.empty()) return true;

    const std::string account = this->accountValue();
    if (account.empty()) {
        error = "未登录";
        return false;
    }

    json root;
    json body = {{"userInfo",
                  {{"userType", 1},
                   {"accountType", 1},
                   {"accountName", account}}},
                 {"modAddrType", 1}};
    if (!this->userPost("/user/route/qryRoutePolicy", body, root, error))
        return false;

    std::string url;
    const json data = objectValue(root, "data");
    for (const auto& policy : data.value("routePolicyList", json::array())) {
        if (stringValue(policy, "modName") != "personal") continue;
        url = stringValue(policy, "httpsUrl");
        break;
    }
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.empty()) {
        netDebugLog("139: route policy without personal host " +
                    snippet(root.dump()));
        error = "移动云盘: 无法获取个人云地址";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        this->host = url;
    }
    store.set("host", url);
    host = url;
    return true;
}

// -----------------------------------------------------------------------------
// 短信验证码登录
// -----------------------------------------------------------------------------

void Yun139Drive::sendSmsCode(const std::string& phone, SmsCallback callback) {
    runAsync([this, phone, callback] {
        if (phone.size() < 11) {
            callback("移动云盘: 请输入 11 位手机号");
            return;
        }
        json body = {{"clientType", 670},
                     {"nationCode", "+86"},
                     {"phoneNumber", phone},
                     {"reqType", 3},
                     {"random", std::to_string(nowMs())}};
        json root;
        std::string error;
        if (!this->userPost("/user/sms/getSmsCode", body, root, error)) {
            callback(error);
            return;
        }
        callback("");
    });
}

void Yun139Drive::loginWithSmsCode(const std::string& phone,
                                   const std::string& code,
                                   SmsCallback callback) {
    runAsync([this, phone, code, callback] {
        if (phone.size() < 11 || code.empty()) {
            callback("移动云盘: 请填写手机号和验证码");
            return;
        }
        json body = {
            {"msisdn", phone},
            {"random", ""},
            {"dycpwd", code},
            {"cpid", 292},
            {"clienttype", 670},
            {"version", "mCloud_4.3.0_536"},
            // pintype=5 才会按短信验证码校验，secinfo 是验证码的 SHA1。
            {"pintype", 5},
            {"secinfo", upperHex(crypto::sha1Hex("fetion.com.cn:" + code))},
            {"verType", 2},
            {"loginMode", "0"},
            {"extInfo", {{"ifOpenAccount", "1"}}},
        };
        json root;
        std::string error;
        if (!this->userPost("/user/thirdlogin", body, root, error)) {
            callback(error);
            return;
        }

        json data = root.contains("data") ? root["data"] : json();
        if (data.is_string()) {
            // data 是 hex 密文，解出来才是 JSON 字符串。
            const std::string plain = crypto::aes128EcbDecryptHex(
                data.get<std::string>(), kLoginAesKey);
            data = json::parse(plain, nullptr, false);
            if (data.is_discarded()) {
                netDebugLog("139: login decrypt failed len=" +
                            std::to_string(plain.size()) + " plain=" +
                            snippet(plain));
                callback("移动云盘: 登录响应解析失败");
                return;
            }
        }
        if (!data.is_object()) {
            netDebugLog("139: login without data " + snippet(root.dump()));
            callback("移动云盘: 登录响应缺少数据");
            return;
        }

        std::string token = stringValue(data, "token");
        if (token.empty()) token = stringValue(data, "authToken");
        std::string account = stringValue(data, "account");
        if (account.empty()) {
            // encryptAccount 是手机号的 base64，解不出来就用输入的号码。
            const std::string encrypted = stringValue(data, "encryptAccount");
            if (!encrypted.empty()) account = crypto::base64Decode(encrypted);
        }
        if (account.empty()) account = phone;
        if (token.empty()) {
            netDebugLog("139: login missing token " + snippet(data.dump()));
            callback("移动云盘: 登录凭证缺失");
            return;
        }

        const std::string value =
            crypto::base64Encode("pc:" + account + ":" + token);
        {
            std::lock_guard<std::mutex> lock(mutex);
            auth = value;
            this->account = account;
            // host 跟着账号走，换号后重新取一次。
            host.clear();
            cursors.clear();
            loadedCounts.clear();
        }
        store.set("authorization", value);
        store.set("account", account);
        store.set("nickname", account);
        store.remove("host");
        netDebugLog("139: login ok account=" + account);
        callback("");
    });
}

// -----------------------------------------------------------------------------
// 二维码登录（移动云盘不支持）
// -----------------------------------------------------------------------------

void Yun139Drive::qrToken(
    std::function<void(const std::string& qrContent, const std::string& token,
                       const std::string& error)> callback) {
    callback("", "", "移动云盘: 请使用手机号登录");
}

void Yun139Drive::qrPoll(
    const std::string& token,
    std::function<void(QrStatus status, const std::string& error)> callback) {
    (void)token;
    callback(QrStatus::Expired, "");
}

// -----------------------------------------------------------------------------
// Account
// -----------------------------------------------------------------------------

void Yun139Drive::accountInfo(
    std::function<void(const AccountInfo& info, const std::string& error)>
        callback) {
    runAsync([this, callback] {
        AccountInfo info;
        const std::string account = this->accountValue();
        if (account.empty()) {
            callback(info, "未登录");
            return;
        }
        info.nickname = account;
        // 容量接口不稳定，先确认登录态还活着：拉一次根目录，失败就把错误透传。
        json root;
        std::string error;
        json body = {{"imageThumbnailStyleList", json::array({"Small", "Large"})},
                     {"orderBy", "updated_at"},
                     {"orderDirection", "DESC"},
                     {"pageInfo",
                      {{"pageCursor", ""}, {"pageSize", kListPageSize}}},
                     {"parentFileId", kRootId}};
        if (!this->cloudPost("/file/list", body, root, error)) {
            callback(info, error);
            return;
        }
        store.set("nickname", account);
        callback(info, "");
    });
}

// -----------------------------------------------------------------------------
// Files
// -----------------------------------------------------------------------------

void Yun139Drive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>& files, int total,
                       const std::string& error)> callback) {
    (void)pageSize;  // 固定 100 条，游标缓存才对得上页码
    runAsync([this, dirId, page, callback] {
        if (!this->isLoggedIn()) {
            callback(std::vector<DriveFile>{}, -1, "未登录");
            return;
        }
        const std::string parent = dirId.empty() ? kRootId : dirId;
        const int current = page < 1 ? 1 : page;
        const std::string cursor = this->cursorFor(parent, current);
        if (current > 1 && cursor.empty()) {
            int loaded = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                loaded = loadedCounts[parent];
            }
            callback(std::vector<DriveFile>{}, loaded, "");
            return;
        }

        json body = {{"imageThumbnailStyleList", json::array({"Small", "Large"})},
                     {"orderBy", "updated_at"},
                     {"orderDirection", "DESC"},
                     {"pageInfo",
                      {{"pageCursor", cursor}, {"pageSize", kListPageSize}}},
                     {"parentFileId", parent}};
        json root;
        std::string error;
        if (!this->cloudPost("/file/list", body, root, error)) {
            callback(std::vector<DriveFile>{}, -1, error);
            return;
        }

        const json data = objectValue(root, "data");
        std::vector<DriveFile> files;
        for (const auto& item : data.value("items", json::array())) {
            DriveFile file;
            file.id = stringValue(item, "fileId");
            if (file.id.empty()) continue;
            file.name = stringValue(item, "name");
            file.isDir = stringValue(item, "type") == "folder";
            file.size = sizeValue(item, "size");
            file.updatedAt = parseUpdatedAt(stringValue(item, "updatedAt"));
            file.thumb = pickThumbnail(item);
            files.push_back(std::move(file));
        }

        const std::string next = stringValue(data, "nextPageCursor");
        this->storeCursor(parent, current, next);

        int loaded = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            loadedCounts[parent] += (int)files.size();
            loaded = loadedCounts[parent];
        }
        callback(files, next.empty() ? loaded : -1, "");
    });
}

void Yun139Drive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string& url, const std::string& headers,
                       const std::string& error)> callback) {
    runAsync([this, fileId, callback] {
        if (!this->isLoggedIn()) {
            callback("", "", "未登录");
            return;
        }
        json root;
        std::string error;
        if (!this->cloudPost("/file/getDownloadUrl", {{"fileId", fileId}}, root,
                             error)) {
            callback("", "", error);
            return;
        }
        const json data = objectValue(root, "data");
        std::string url = stringValue(data, "cdnUrl");
        if (url.empty()) url = stringValue(data, "url");
        if (url.empty()) {
            netDebugLog("139: download url missing " + snippet(root.dump()));
            callback("", "", "移动云盘: 没有可用的下载地址");
            return;
        }
        callback(url, this->playbackHeaders(), "");
    });
}

void Yun139Drive::videoStreams(
    const std::string& fileId,
    std::function<void(const std::vector<VideoStream>& streams,
                       const std::string& defaultResolution,
                       const std::string& error)> callback) {
    (void)fileId;
    // 没有转码接口，调用方会退回去播原文件。
    callback(std::vector<VideoStream>{}, "", "");
}

std::string Yun139Drive::playbackHeaders() const {
    // CDN 直链要带 Referer，否则 403；一个头一行，mpv 按行解析。
    return std::string("Referer: ") + kPlaybackReferer +
           "\r\nUser-Agent: " + kUserAgent;
}

// -----------------------------------------------------------------------------
// File operations
// -----------------------------------------------------------------------------

void Yun139Drive::makeDir(const std::string& parentId, const std::string& name,
                          SimpleCallback callback) {
    (void)parentId;
    (void)name;
    callback("移动云盘: 暂不支持该操作");
}

void Yun139Drive::rename(const std::string& fileId, const std::string& newName,
                         SimpleCallback callback) {
    (void)fileId;
    (void)newName;
    callback("移动云盘: 暂不支持该操作");
}

void Yun139Drive::remove(const std::vector<std::string>& fileIds,
                         SimpleCallback callback) {
    (void)fileIds;
    callback("移动云盘: 暂不支持该操作");
}

void Yun139Drive::move(const std::vector<std::string>& fileIds,
                       const std::string& targetDirId, SimpleCallback callback) {
    (void)fileIds;
    (void)targetDirId;
    callback("移动云盘: 暂不支持该操作");
}

}  // namespace cloud
