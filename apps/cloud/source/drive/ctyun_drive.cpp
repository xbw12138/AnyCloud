//
// cloud: 天翼云盘 (cloud.189.cn) provider.
//
// 登录走天翼账号的扫码登录（open.e.189.cn 登录框），确认后用 redirectURL 换
// 一套 sessionKey / sessionSecret，之后所有请求走 api.cloud.189.cn，并按
// "SessionKey=..&Operate=..&RequestURI=..&Date=.." 用 sessionSecret 做
// HMAC-SHA1 签名。
//

#include "cloud/drive/ctyun_drive.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <map>

#include "cloud/util/crypto.hpp"
#include "cpr/async.h"

using json = nlohmann::json;

namespace cloud {

namespace {

const char* kApiBase = "https://api.cloud.189.cn";
const char* kLoginHost = "https://cloud.189.cn";
const char* kLogboxBase = "https://open.e.189.cn";
/// 天翼云盘在登录框里的 appId，扫码/状态接口都用它。
const char* kAppId = "9317140619";
const char* kReferer = "https://cloud.189.cn/";
const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
/// 客户端 api 的公共参数，缺一个都会被判 InvalidArgument。
const char* kApiVersion = "7.1.8.0";
const char* kApiChannel = "web_cloud.189.cn";
const char* kApiClientType = "TELEPC";

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::tm localNow(bool gmt) {
    std::time_t now = std::time(nullptr);
    std::tm parts{};
    if (gmt)
        gmtime_r(&now, &parts);
    else
        localtime_r(&now, &parts);
    return parts;
}

/// 签名里的 Date 头，服务端按收到的字符串重算，格式只要前后一致即可。
std::string httpDate() {
    // 自己拼而不是用 strftime：newlib 的本地化表不一定带英文缩写。
    static const char* days[] = {"Sun", "Mon", "Tue", "Wed",
                                 "Thu", "Fri", "Sat"};
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const std::tm parts = localNow(true);
    char buffer[64] = {};
    std::snprintf(buffer, sizeof(buffer), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                  days[parts.tm_wday % 7], parts.tm_mday,
                  months[parts.tm_mon % 12], parts.tm_year + 1900,
                  parts.tm_hour, parts.tm_min, parts.tm_sec);
    return buffer;
}

/// 登录状态接口要的 date 参数，本地时间 "YYYY-MM-DD HH:MM:SS"。
std::string localDateTime() {
    const std::tm parts = localNow(false);
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d",
                  parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday,
                  parts.tm_hour, parts.tm_min, parts.tm_sec);
    return buffer;
}

std::string uuid4() {
    static uint64_t counter = 0;
    const int64_t stamp = nowMs();
    unsigned char bytes[16];
    for (int i = 0; i < 8; i++)
        bytes[i] = (unsigned char)(stamp >> (8 * (7 - i)));
    for (int i = 8; i < 16; i++)
        bytes[i] = (unsigned char)((++counter * 37 + stamp) >> (8 * (i % 4)));
    bytes[6] = (unsigned char)((bytes[6] & 0x0f) | 0x40);
    bytes[8] = (unsigned char)((bytes[8] & 0x3f) | 0x80);
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
        out += hex[bytes[i] >> 4];
        out += hex[bytes[i] & 0xf];
    }
    return out;
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string percentDecode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); i++) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hexValue(value[i + 1]);
            const int lo = hexValue(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (value[i] == '+') {
            out += ' ';
            continue;
        }
        out += value[i];
    }
    return out;
}

/// 只取 query string 里的键值，登录跳转地址带 lt / reqId / appId。
std::map<std::string, std::string> parseQuery(const std::string& url) {
    std::map<std::string, std::string> out;
    const size_t mark = url.find('?');
    if (mark == std::string::npos) return out;
    size_t pos = mark + 1;
    while (pos < url.size()) {
        size_t end = url.find('&', pos);
        if (end == std::string::npos) end = url.size();
        const std::string pair = url.substr(pos, end - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos)
            out[percentDecode(pair.substr(0, eq))] =
                percentDecode(pair.substr(eq + 1));
        pos = end + 1;
    }
    return out;
}

std::string queryValue(const std::map<std::string, std::string>& query,
                       const std::string& key) {
    auto it = query.find(key);
    return it == query.end() ? std::string() : it->second;
}

std::string headerValue(const nxkit::HttpResult& result,
                        const std::string& name) {
    auto it = result.headers.find(name);
    return it == result.headers.end() ? std::string() : it->second;
}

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

/// "2024-01-02 15:04:05" / "2024-01-02T15:04:05" / 带毫秒、带时区都认，
/// 只到日期（"2024-01-02"）时按当天零点算。返回毫秒，认不出来返回 0。
int64_t parseTimeText(const std::string& raw) {
    if (raw.empty()) return 0;
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    // %*c 吃掉日期和时间之间的空格或 'T'。
    const int count =
        std::sscanf(raw.c_str(), "%d-%d-%d%*c%d:%d:%d", &year, &month, &day,
                    &hour, &minute, &second);
    if (count < 3 && std::sscanf(raw.c_str(), "%d-%d-%d", &year, &month, &day) != 3)
        return 0;
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) return 0;
    std::tm parts{};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    parts.tm_min = minute;
    parts.tm_sec = second;
    parts.tm_isdst = -1;
    return (int64_t)std::mktime(&parts) * 1000;
}

/// lastOpTime 天翼老接口回字符串时间（"2024-01-02 15:04:05"），新版接口回
/// 毫秒时间戳，两种都要认；`text` 是备用的另一个字段（updateDate 之类）。
int64_t parseOpTime(const json& value, const json& text) {
    const int64_t stamp = jsonInt(value);
    if (stamp > 0) return stamp > 100000000000LL ? stamp : stamp * 1000;
    const int64_t fromValue = parseTimeText(jsonString(value));
    if (fromValue > 0) return fromValue;
    return parseTimeText(jsonString(text));
}

std::string bodyMessage(const std::string& body) {
    // 老接口出错时回 XML：<error><code>..</code><message>..</message></error>
    auto extract = [&body](const std::string& tag) {
        const std::string begin = "<" + tag + ">";
        const std::string end = "</" + tag + ">";
        const size_t from = body.find(begin);
        if (from == std::string::npos) return std::string();
        const size_t to = body.find(end, from + begin.size());
        if (to == std::string::npos) return std::string();
        return body.substr(from + begin.size(), to - from - begin.size());
    };
    std::string message = extract("message");
    if (message.empty()) message = extract("msg");
    if (!message.empty()) return message;
    return body.substr(0, 120);
}

std::string apiError(const nxkit::HttpResult& result, const json& root) {
    if (!result.ok && result.code != 0) return result.error;
    if (root.is_discarded()) {
        if (!result.body.empty() && result.body[0] == '<')
            return bodyMessage(result.body);
        return result.ok ? "服务器返回了无法解析的数据" : result.error;
    }

    std::string code;
    std::string message;
    if (root.contains("errorCode") && root["errorCode"].is_string()) {
        code = root["errorCode"].get<std::string>();
        message = jsonString(root.value("errorMsg", json()));
    } else if (root.contains("res_code")) {
        code = jsonString(root["res_code"]);
        message = jsonString(root.value("res_message", json()));
    } else if (root.contains("code") && root["code"].is_string()) {
        code = root["code"].get<std::string>();
        message = jsonString(root.value("msg", json()));
    }
    if (code.empty() || code == "0" || code == "SUCCESS")
        return result.ok ? std::string() : result.error;

    if (code == "InvalidSessionKey" || code == "UserNotLogin" ||
        code == "InvalidSession")
        return "未登录，请重新扫码登录";
    if (message.empty()) message = code;
    return "天翼云盘: " + message;
}

/// cpr 的线程池，裸 detached thread 在 Switch 上会崩。
void runAsync(std::function<void()> task) {
    cpr::async([task = std::move(task)]() mutable {
        try {
            task();
        } catch (const std::exception&) {
        }
    });
}

}  // namespace

CtyunDrive::CtyunDrive(const Connection& connection)
    : connection(connection), store("189", connection.id) {}

void CtyunDrive::loadCredentials() {
    // 凭证直接放在 AuthStore 里，session() 每次现读，这里不需要预热。
}

CtyunDrive::Session CtyunDrive::session() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    Session value;
    value.key = this->store.get("session_key");
    value.secret = this->store.get("session_secret");
    value.loginName = this->store.get("login_name");
    return value;
}

std::string CtyunDrive::nickname() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    std::string name = this->store.get("nickname");
    if (name.empty()) name = this->store.get("login_name");
    return name;
}

bool CtyunDrive::isLoggedIn() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return !this->store.get("session_key").empty() &&
           !this->store.get("session_secret").empty();
}

void CtyunDrive::logout() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->store.remove("session_key");
    this->store.remove("session_secret");
    this->store.remove("login_name");
    this->store.remove("nickname");
}

std::string CtyunDrive::playbackHeaders() const {
    // 下载直链是签名地址，只补上播放器该带的 referer / UA。
    return std::string("Referer: ") + kReferer + "\r\nUser-Agent: " + kUserAgent;
}

// -----------------------------------------------------------------------------
// 扫码登录
// -----------------------------------------------------------------------------

void CtyunDrive::qrToken(
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    runAsync([callback] {
        nxkit::HttpClient client;
        client.setHeader("User-Agent", kUserAgent);
        client.setTimeout(20000);
        client.setFollowRedirects(false);

        // cloud.189.cn/unifyLoginForPC.action 会跳两次，最后一次落在登录框
        // 页面上，location 里带着 lt / reqId / appId。
        std::string current =
            std::string(kLoginHost) +
            "/unifyLoginForPC.action?appId=" + kAppId +
            "&clientType=10020&timeStamp=" + std::to_string(nowMs()) +
            "&returnURL=https%3A%2F%2Fm.cloud.189.cn%2Fzhuanti%2F2020%2F"
            "loginErrorPc%2Findex.html";
        std::string referer;
        for (int hop = 0; hop < 6; hop++) {
            nxkit::HttpResult result = client.get(current);
            const std::string location = headerValue(result, "location");
            if (location.empty()) break;
            const auto query = parseQuery(location);
            if (!queryValue(query, "lt").empty() &&
                !queryValue(query, "reqId").empty()) {
                referer = location;
                break;
            }
            current = location;
        }
        if (referer.empty())
            return callback("", "", "天翼云盘: 登录入口跳转失败");

        const auto query = parseQuery(referer);
        const std::string refId = queryValue(query, "reqId");
        const std::string refLt = queryValue(query, "lt");
        std::string appId = queryValue(query, "appId");
        if (appId.empty()) appId = kAppId;

        nxkit::HttpClient logbox;
        logbox.setHeader("User-Agent", kUserAgent);
        logbox.setHeader("Origin", kLogboxBase);
        logbox.setHeader("Referer", referer);
        logbox.setHeader("lt", refLt);
        logbox.setHeader("reqid", refId);
        logbox.setTimeout(20000);

        nxkit::HttpResult conf = logbox.post(
            std::string(kLogboxBase) + "/api/logbox/oauth2/appConf.do", {},
            {{"version", "2.0"}, {"appKey", appId}});
        json confRoot = conf.json();
        const std::string confError = apiError(conf, confRoot);
        if (!confError.empty()) return callback("", "", confError);
        json confData = confRoot.value("data", json::object());

        nxkit::HttpResult uuidResult = logbox.get(
            std::string(kLogboxBase) + "/api/logbox/oauth2/getUUID.do",
            {{"appId", appId}});
        json uuidRoot = uuidResult.json();
        const std::string uuidError = apiError(uuidResult, uuidRoot);
        if (!uuidError.empty()) return callback("", "", uuidError);

        const std::string content = jsonString(uuidRoot.value("uuid", json()));
        const std::string encryuuid =
            jsonString(uuidRoot.value("encryuuid", json()));
        if (content.empty() || encryuuid.empty())
            return callback("", "", "天翼云盘: 二维码获取失败");

        json token = {
            {"appId", appId},
            {"encryuuid", encryuuid},
            {"uuid", content},
            {"returnUrl", jsonString(confData.value("returnUrl", json()))},
            {"clientType", jsonString(confData.value("clientType", json()))},
            {"isOauth2", jsonString(confData.value("isOauth2", json()))},
            {"paramId", jsonString(confData.value("paramId", json()))},
            {"referer", referer},
        };
        callback(content, token.dump(), "");
    });
}

void CtyunDrive::qrPoll(
    const std::string& token,
    std::function<void(QrStatus, const std::string&)> callback) {
    runAsync([this, token, callback] {
        json data = json::parse(token, nullptr, false);
        if (data.is_discarded() || data.value("uuid", std::string()).empty())
            return callback(QrStatus::Expired, "天翼云盘: 登录状态已丢失");

        nxkit::Query query = {
            {"appId", data.value("appId", std::string())},
            {"encryuuid", data.value("encryuuid", std::string())},
            {"date", localDateTime()},
            {"uuid", data.value("uuid", std::string())},
            {"returnUrl", data.value("returnUrl", std::string())},
            {"clientType", data.value("clientType", std::string())},
            {"timeStamp", std::to_string(nowMs())},
            {"cb_SaveName", "0"},
            {"isOauth2", data.value("isOauth2", std::string())},
            {"state", ""},
            {"paramId", data.value("paramId", std::string())},
        };

        nxkit::HttpClient client;
        client.setHeader("User-Agent", kUserAgent);
        client.setHeader("Referer", data.value("referer", std::string()));
        client.setTimeout(20000);
        nxkit::HttpResult result = client.post(
            std::string(kLogboxBase) + "/api/logbox/oauth2/qrcodeLoginState.do",
            query, {});
        if (!result.ok) return callback(QrStatus::Waiting, result.error);
        json root = result.json();
        if (root.is_discarded()) return callback(QrStatus::Waiting, "");

        const int status = (int)jsonInt(root.value("status", json(0)));
        if (status == 0) {
            std::string error;
            if (!this->finishLogin(
                    jsonString(root.value("redirectUrl", json())), error))
                return callback(QrStatus::Expired, error);
            return callback(QrStatus::Success, "");
        }
        // -106 未扫码，-11002 已扫码待确认。
        if (status == -11002) return callback(QrStatus::Scanned, "");
        if (status == -106) return callback(QrStatus::Waiting, "");
        return callback(QrStatus::Expired, "");
    });
}

bool CtyunDrive::finishLogin(const std::string& redirectUrl,
                             std::string& error) {
    if (redirectUrl.empty()) {
        error = "天翼云盘: 登录返回缺少跳转地址";
        return false;
    }
    nxkit::HttpClient client;
    client.setBaseUrl(kApiBase);
    client.setHeader("User-Agent", "desktop");
    client.setHeader("Accept", "application/json;charset=UTF-8");
    client.setTimeout(20000);
    nxkit::HttpResult result = client.post(
        "/getSessionForPC.action",
        {{"rand", std::to_string(nowMs())},
         {"clientType", kApiClientType},
         {"version", kApiVersion},
         {"channelId", kApiChannel}},
        {{"redirectURL", redirectUrl}});
    json root = result.json();
    const std::string failure = apiError(result, root);
    if (!failure.empty()) {
        error = failure;
        return false;
    }
    const std::string key = jsonString(root.value("sessionKey", json()));
    const std::string secret = jsonString(root.value("sessionSecret", json()));
    if (key.empty() || secret.empty()) {
        error = "天翼云盘: 登录未拿到会话，请重试";
        return false;
    }
    const std::string loginName = jsonString(root.value("loginName", json()));
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->store.set("session_key", key);
        this->store.set("session_secret", secret);
        if (!loginName.empty()) {
            this->store.set("login_name", loginName);
            this->store.set("nickname", loginName);
        }
    }
    return true;
}

// -----------------------------------------------------------------------------
// 请求
// -----------------------------------------------------------------------------

nxkit::HttpResult CtyunDrive::call(const std::string& path,
                                   const nxkit::Query& query,
                                   const nxkit::Query& form) const {
    const Session current = this->session();
    nxkit::Query full = query;
    full.push_back({"rand", std::to_string(nowMs())});
    full.push_back({"clientType", kApiClientType});
    full.push_back({"version", kApiVersion});
    full.push_back({"channelId", kApiChannel});

    nxkit::HttpClient client;
    client.setBaseUrl(kApiBase);
    client.setHeader("User-Agent", "desktop");
    client.setHeader("Accept", "application/json;charset=UTF-8");
    client.setTimeout(20000);

    if (path != "/getSessionForPC.action") {
        if (current.key.empty() || current.secret.empty()) {
            nxkit::HttpResult result;
            result.error = "未登录，请重新扫码登录";
            return result;
        }
        const std::string date = httpDate();
        const std::string payload = "SessionKey=" + current.key + "&Operate=" +
                                    (form.empty() ? "GET" : "POST") +
                                    "&RequestURI=" + path + "&Date=" + date;
        client.setHeader("Date", date);
        client.setHeader("SessionKey", current.key);
        client.setHeader("Signature",
                         crypto::hmacSha1Hex(current.secret, payload));
        client.setHeader("X-Request-ID", uuid4());
    }

    if (form.empty()) return client.get(path, full);
    return client.post(path, full, form);
}

void CtyunDrive::apiCall(const std::string& path, const nxkit::Query& query,
                         const nxkit::Query& form, JsonCallback callback) {
    runAsync([this, path, query, form, callback] {
        nxkit::HttpResult result = this->call(path, query, form);
        json root = result.json();
        const std::string error = apiError(result, root);
        if (!error.empty()) return callback(json{}, error);
        callback(root, "");
    });
}

// -----------------------------------------------------------------------------
// 账号
// -----------------------------------------------------------------------------

void CtyunDrive::accountInfo(
    std::function<void(const AccountInfo&, const std::string&)> callback) {
    runAsync([this, callback] {
        AccountInfo info;
        info.nickname = this->nickname();
        nxkit::HttpResult result = this->call("/getUserInfo.action", {}, {});
        json root = result.json();
        const std::string error = apiError(result, root);
        if (!error.empty()) return callback(info, error);

        const uint64_t capacity = jsonUint(root.value("capacity", json()));
        const uint64_t available = jsonUint(root.value("available", json()));
        info.totalCapacity = capacity;
        info.usedCapacity = capacity > available ? capacity - available : 0;
        const std::string name = jsonString(root.value("nickName", json()));
        if (!name.empty()) info.nickname = name;
        callback(info, "");
    });
}

// -----------------------------------------------------------------------------
// 文件
// -----------------------------------------------------------------------------

void CtyunDrive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>&, int,
                       const std::string&)> callback) {
    const std::string folder = dirId.empty() ? this->rootId() : dirId;
    const int size = std::min(std::max(pageSize, 1), 100);
    nxkit::Query query = {
        {"folderId", folder},
        {"fileType", "0"},
        {"mediaType", "0"},
        {"mediaAttr", "0"},
        {"iconOption", "0"},
        {"orderBy", "filename"},
        {"descending", "true"},
        {"pageNum", std::to_string(std::max(page, 1))},
        {"pageSize", std::to_string(size)},
    };

    this->apiCall("/listFiles.action", query, {},
                  [callback](const json& root, const std::string& error) {
                      if (!error.empty())
                          return callback(std::vector<DriveFile>{}, -1,
                                          error);
                      const json listing =
                          root.value("fileListAO", json::object());
                      std::vector<DriveFile> files;

                      for (const auto& item :
                           listing.value("folderList", json::array())) {
                          DriveFile file;
                          file.id = jsonString(item.value("id", json()));
                          if (file.id.empty())
                              file.id = jsonString(item.value("fileId", json()));
                          file.name = jsonString(item.value("name", json()));
                          if (file.name.empty())
                              file.name =
                                  jsonString(item.value("fileName", json()));
                          file.isDir = true;
                          file.updatedAt =
                              parseOpTime(item.value("lastOpTime", json()),
                                          item.value("lastOpTimeStr", json()));
                          if (file.id.empty() || file.name.empty()) continue;
                          files.push_back(std::move(file));
                      }

                      for (const auto& item :
                           listing.value("fileList", json::array())) {
                          DriveFile file;
                          file.id = jsonString(item.value("id", json()));
                          if (file.id.empty())
                              file.id = jsonString(item.value("fileId", json()));
                          file.name = jsonString(item.value("name", json()));
                          if (file.name.empty())
                              file.name =
                                  jsonString(item.value("fileName", json()));
                          file.size = jsonUint(item.value("size", json()));
                          if (file.size == 0)
                              file.size = jsonUint(item.value("fileSize", json()));
                          file.updatedAt =
                              parseOpTime(item.value("lastOpTime", json()),
                                          item.value("lastOpTimeStr", json()));
                          const json icon = item.value("icon", json::object());
                          file.thumb =
                              jsonString(icon.value("smallUrl", json()));
                          if (file.thumb.rfind("//", 0) == 0)
                              file.thumb = "https:" + file.thumb;
                          if (file.id.empty() || file.name.empty()) continue;
                          files.push_back(std::move(file));
                      }

                      const int total =
                          (int)jsonUint(listing.value("count", json(0)));
                      callback(files, total, "");
                  });
}

void CtyunDrive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    this->apiCall(
        "/getFileDownloadUrl.action", {{"fileId", fileId}}, {},
        [this, callback](const json& root, const std::string& error) {
            if (!error.empty()) return callback("", "", error);
            std::string url =
                jsonString(root.value("fileDownloadUrl", json()));
            if (url.empty()) {
                const json info = root.value("fileInfo", json::object());
                url = jsonString(info.value("fileDownloadUrl", json()));
            }
            if (url.empty()) return callback("", "", "没有可用的下载地址");
            callback(url, this->playbackHeaders(), "");
        });
}

void CtyunDrive::videoStreams(
    const std::string&,
    std::function<void(const std::vector<VideoStream>&, const std::string&,
                       const std::string&)> callback) {
    // 天翼云盘没有转码流，播放器会回落到 downloadInfo()。
    callback({}, "", "");
}

// -----------------------------------------------------------------------------
// 文件操作
// -----------------------------------------------------------------------------

bool CtyunDrive::fileInfo(const std::string& fileId, json& info,
                          std::string& error) {
    nxkit::HttpResult result =
        this->call("/getFileInfo.action",
                   {{"fileId", fileId}, {"pathList", "1"}, {"iconOption", "0"}},
                   {});
    json root = result.json();
    error = apiError(result, root);
    if (!error.empty()) return false;
    info = root;
    return true;
}

void CtyunDrive::makeDir(const std::string& parentId, const std::string& name,
                         SimpleCallback callback) {
    const std::string parent = parentId.empty() ? this->rootId() : parentId;
    this->apiCall("/createFolder.action", {},
                  {{"folderName", name},
                   {"relativePath", ""},
                   {"parentFolderId", parent}},
                  [callback](const json&, const std::string& error) {
                      callback(error);
                  });
}

void CtyunDrive::rename(const std::string& fileId, const std::string& newName,
                        SimpleCallback callback) {
    runAsync([this, fileId, newName, callback] {
        nxkit::HttpResult result =
            this->call("/renameFile.action", {},
                       {{"fileId", fileId}, {"destFileName", newName}});
        if (apiError(result, result.json()).empty()) return callback("");

        nxkit::HttpResult folder =
            this->call("/renameFolder.action", {},
                       {{"folderId", fileId}, {"destFolderName", newName}});
        callback(apiError(folder, folder.json()));
    });
}

void CtyunDrive::remove(const std::vector<std::string>& fileIds,
                        SimpleCallback callback) {
    runAsync([this, fileIds, callback] {
        json taskInfos = json::array();
        for (const auto& id : fileIds) {
            json info;
            std::string error;
            if (!this->fileInfo(id, info, error)) return callback(error);
            const bool isDir =
                jsonString(info.value("md5", json())).empty() &&
                jsonInt(info.value("size", json(0))) == 0;
            taskInfos.push_back(
                {{"fileId", id},
                 {"fileName", jsonString(info.value("name", json()))},
                 {"isFolder", isDir ? 1 : 0}});
        }
        nxkit::HttpResult result = this->call(
            "/batch/createBatchTask.action", {},
            {{"type", "DELETE"},
             {"targetFolderId", ""},
             {"taskInfos", taskInfos.dump()}});
        callback(apiError(result, result.json()));
    });
}

void CtyunDrive::move(const std::vector<std::string>& fileIds,
                      const std::string& targetDirId, SimpleCallback callback) {
    runAsync([this, fileIds, targetDirId, callback] {
        json taskInfos = json::array();
        for (const auto& id : fileIds) {
            json info;
            std::string error;
            if (!this->fileInfo(id, info, error)) return callback(error);
            const bool isDir =
                jsonString(info.value("md5", json())).empty() &&
                jsonInt(info.value("size", json(0))) == 0;
            taskInfos.push_back(
                {{"fileId", id},
                 {"fileName", jsonString(info.value("name", json()))},
                 {"isFolder", isDir ? 1 : 0}});
        }
        nxkit::HttpResult result = this->call(
            "/batch/createBatchTask.action", {},
            {{"type", "MOVE"},
             {"targetFolderId", targetDirId},
             {"taskInfos", taskInfos.dump()}});
        callback(apiError(result, result.json()));
    });
}

}  // namespace cloud
