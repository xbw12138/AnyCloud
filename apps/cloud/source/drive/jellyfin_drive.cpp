//
// cloud: Jellyfin / Emby media server drive.
//

#include "cloud/drive/jellyfin_drive.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include <cpr/async.h>
#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include "nxkit/auth_store.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {

namespace {

struct ApiResult {
    bool ok = false;
    long status = 0;
    std::string body;
    std::string error;
};

/// Errors are technical strings on purpose: the UI logs them, and
/// isAuthError() turns the 401 family into "sign in again".
std::string describe(const ApiResult& result) {
    if (!result.error.empty()) return result.error;
    return "http " + std::to_string(result.status);
}

ApiResult apiGet(const std::string& url) {
    cpr::Session session;
    session.SetUrl(cpr::Url{url});
    session.SetOption(cpr::Timeout{25000});
    session.SetOption(cpr::ConnectTimeout{15000});
    session.SetOption(cpr::Redirect{true});
    nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
    session.SetOption(cpr::VerifySsl{false});
#endif
    const cpr::Response response = session.Get();

    ApiResult result;
    result.status = response.status_code;
    result.body = response.text;
    result.ok = response.error.code == cpr::ErrorCode::OK &&
                response.status_code >= 200 && response.status_code < 300;
    if (!result.ok) {
        result.error = response.error.message;
        if (result.error.empty() && result.ok == false &&
            response.status_code == 0)
            result.error = "network error";
    }
    return result;
}

/// Jellyfin expects the client identity in this header for every auth call.
const char* kAuthHeader =
    "MediaBrowser Client=\"AnyCloud\", Device=\"Switch\", "
    "DeviceId=\"anycloud-switch\", Version=\"1.0.0\"";

bool hasImage(const nlohmann::json& item) {
    if (!item.contains("ImageTags")) return false;
    const nlohmann::json& tags = item["ImageTags"];
    return tags.is_object() && tags.contains("Primary");
}

std::string text(const nlohmann::json& item, const char* key) {
    if (!item.contains(key)) return std::string();
    const nlohmann::json& value = item[key];
    return value.is_string() ? value.get<std::string>() : std::string();
}

bool isVideoType(const std::string& type) {
    return type == "Movie" || type == "Episode" || type == "Video" ||
           type == "MusicVideo" || type == "Trailer";
}

bool isFolderType(const std::string& type) {
    return type == "Series" || type == "Season" || type == "BoxSet" ||
           type == "CollectionFolder" || type == "Folder" ||
           type == "MusicAlbum" || type == "UserView" || type == "PhotoAlbum";
}

/// "S01E02 " prefix so episode ordering and the playlist sorter see a number.
std::string episodeName(const std::string& name, int season, int number) {
    if (number <= 0) return name;
    char prefix[24];
    snprintf(prefix, sizeof(prefix), "S%02dE%02d ", season, number);
    return std::string(prefix) + name;
}

}  // namespace

std::string jellyfinNormalizeUrl(const std::string& url) {
    std::string value = url;
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return std::string();
    const size_t end = value.find_last_not_of(" \t\r\n");
    value = value.substr(begin, end - begin + 1);

    std::string lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    // A bare "192.168.1.5:8096" is what users type; assume http.
    if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0)
        value = "http://" + value;
    while (!value.empty() && value.back() == '/') value.pop_back();
    return value;
}

JellyfinDrive::JellyfinDrive(const Connection& connection)
    : connection(connection), store("jellyfin", connection.id) {}

JellyfinConfig JellyfinDrive::config() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->credentials;
}

bool JellyfinDrive::isLoggedIn() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->configured && this->credentials.valid();
}

std::string JellyfinDrive::loginError() const { return "not logged in"; }

void JellyfinDrive::loadCredentials() {
    JellyfinConfig config;
    config.url = jellyfinNormalizeUrl(this->store.get("url"));
    config.user = this->store.get("user");
    config.password = this->store.get("password");
    config.token = this->store.get("token");
    config.userId = this->store.get("user_id");
    // Set when the user signs out; the address stays so the form prefills.
    const bool signedOut = this->store.get("signed_out") == "1";

    std::lock_guard<std::mutex> lock(this->mutex);
    this->credentials = config;
    this->configured = config.valid() && !signedOut;
}

void JellyfinDrive::applyConfig(const JellyfinConfig& in) {
    JellyfinConfig config = in;
    config.url = jellyfinNormalizeUrl(config.url);

    this->store.set("url", config.url);
    this->store.set("user", config.user);
    this->store.set("password", config.password);
    this->store.set("token", config.token);
    this->store.set("user_id", config.userId);
    this->store.remove("signed_out");

    std::lock_guard<std::mutex> lock(this->mutex);
    this->credentials = config;
    this->configured = config.valid();
}

void JellyfinDrive::login(
    const JellyfinConfig& in,
    std::function<void(bool, const JellyfinConfig&, const std::string&)>
        callback) {
    JellyfinConfig config = in;
    config.url = jellyfinNormalizeUrl(config.url);

    cpr::async([config, callback] {
        cpr::Session session;
        session.SetUrl(cpr::Url{config.url + "/Users/AuthenticateByName"});
        session.SetOption(cpr::Header{{"Content-Type", "application/json"},
                                      {"X-Emby-Authorization", kAuthHeader}});
        nlohmann::json body;
        body["Username"] = config.user;
        body["Pw"] = config.password;
        session.SetBody(cpr::Body{body.dump()});
        session.SetOption(cpr::Timeout{25000});
        session.SetOption(cpr::ConnectTimeout{15000});
        nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
        session.SetOption(cpr::VerifySsl{false});
#endif
        const cpr::Response response = session.Post();

        ApiResult result;
        result.status = response.status_code;
        result.body = response.text;
        result.ok = response.error.code == cpr::ErrorCode::OK &&
                    response.status_code >= 200 && response.status_code < 300;
        if (!result.ok) {
            result.error = response.error.message;
            if (result.error.empty() && response.status_code == 0)
                result.error = "network error";
            callback(false, config, describe(result));
            return;
        }

        const nlohmann::json parsed =
            nlohmann::json::parse(result.body, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            callback(false, config, "bad reply");
            return;
        }
        JellyfinConfig out = config;
        if (parsed.contains("AccessToken") && parsed["AccessToken"].is_string())
            out.token = parsed["AccessToken"].get<std::string>();
        if (parsed.contains("User") && parsed["User"].is_object())
            out.userId = text(parsed["User"], "Id");
        if (out.userId.empty() && parsed.contains("User") &&
            parsed["User"].is_object())
            out.userId = text(parsed["User"], "ServerId");
        if (out.token.empty() || out.userId.empty()) {
            callback(false, config, "bad reply");
            return;
        }
        callback(true, out, std::string());
    });
}

void JellyfinDrive::logout() {
    // Keep the address / account so the form comes back filled in.
    this->store.set("signed_out", "1");
    std::lock_guard<std::mutex> lock(this->mutex);
    this->configured = false;
}

void JellyfinDrive::qrToken(
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    callback("", "", "jellyfin: use the address form");
}

void JellyfinDrive::qrPoll(
    const std::string&,
    std::function<void(QrStatus, const std::string&)> callback) {
    callback(QrStatus::Expired, "jellyfin: use the address form");
}

void JellyfinDrive::accountInfo(
    std::function<void(const AccountInfo&, const std::string&)> callback) {
    const JellyfinConfig config = this->config();
    if (!config.valid()) {
        callback(AccountInfo(), loginError());
        return;
    }
    AccountInfo info;
    info.nickname = config.user.empty() ? "Jellyfin" : config.user;
    info.memberType = config.url;
    callback(info, "");
}

void JellyfinDrive::listFiles(
    const std::string& dirId, int page, int pageSize,
    std::function<void(const std::vector<DriveFile>&, int,
                       const std::string&)> callback) {
    const JellyfinConfig config = this->config();
    if (!config.valid()) {
        callback({}, -1, loginError());
        return;
    }

    const bool root = dirId.empty() || dirId == this->rootId();
    const int size = pageSize > 0 ? pageSize : 100;
    std::string url;
    if (root) {
        url = config.url + "/Users/" + config.userId + "/Views?api_key=" +
              config.token;
    } else {
        const int start = (page > 1 ? page - 1 : 0) * size;
        url = config.url + "/Users/" + config.userId + "/Items?ParentId=" +
              dirId + "&StartIndex=" + std::to_string(start) +
              "&Limit=" + std::to_string(size) +
              "&SortBy=SortName&SortOrder=Ascending"
              "&Fields=ImageTags,ProductionYear,IndexNumber,"
              "ParentIndexNumber,SeriesName"
              "&api_key=" + config.token;
    }
    const int requestedPage = page;

    cpr::async([config, root, url, requestedPage, size, callback] {
        const ApiResult result = apiGet(url);
        if (!result.ok) {
            callback({}, -1, describe(result));
            return;
        }
        const nlohmann::json parsed =
            nlohmann::json::parse(result.body, nullptr, false);
        if (parsed.is_discarded() || !parsed.contains("Items")) {
            callback({}, -1, "bad reply");
            return;
        }

        std::vector<DriveFile> files;
        for (const auto& item : parsed["Items"]) {
            if (!item.is_object()) continue;
            const std::string id = text(item, "Id");
            const std::string type = text(item, "Type");
            if (id.empty()) continue;

            DriveFile file;
            file.id = id;
            bool folder = root || isFolderType(type);
            if (item.contains("IsFolder") && item["IsFolder"].is_boolean())
                folder = folder || item["IsFolder"].get<bool>();
            if (folder) {
                file.isDir = true;
                file.name = text(item, "Name");
            } else if (isVideoType(type)) {
                file.name = text(item, "Name");
                if (type == "Episode")
                    file.name = episodeName(
                        file.name,
                        item.value("ParentIndexNumber", 0),
                        item.value("IndexNumber", 0));
                else if (type == "Movie") {
                    const int year = item.value("ProductionYear", 0);
                    if (year > 0)
                        file.name += " (" + std::to_string(year) + ")";
                }
                // Every playable item is a video for the browser; the player
                // resolves the real stream url from the id.
                file.category = 1;
            } else {
                // Audio, photos and other library kinds are not browsable in
                // this build.
                continue;
            }
            if (hasImage(item))
                file.thumb = config.url + "/Items/" + id +
                             "/Images/Primary?maxHeight=440&quality=90&api_key=" +
                             config.token;
            files.push_back(std::move(file));
        }

        int total = (int)files.size();
        if (!root && parsed.contains("TotalRecordCount") &&
            parsed["TotalRecordCount"].is_number())
            total = parsed["TotalRecordCount"].get<int>();
        // Paging is done by the server, so the slice is what it returned.
        (void)requestedPage;
        (void)size;
        callback(files, total, "");
    });
}

void JellyfinDrive::downloadInfo(
    const std::string& fileId,
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> callback) {
    const JellyfinConfig config = this->config();
    if (!config.valid() || !this->isLoggedIn()) {
        callback("", "", loginError());
        return;
    }
    // static=true hands mpv the original file, so no transcoding is involved.
    callback(config.url + "/Videos/" + fileId + "/stream?static=true&api_key=" +
                 config.token,
             "", "");
}

void JellyfinDrive::videoStreams(
    const std::string&,
    std::function<void(const std::vector<VideoStream>&, const std::string&,
                       const std::string&)> callback) {
    // No transcode ladder: the player falls back to downloadInfo().
    callback({}, "", "");
}

void JellyfinDrive::makeDir(const std::string&, const std::string&,
                            SimpleCallback callback) {
    callback("cloud/jellyfin/readonly");
}

void JellyfinDrive::rename(const std::string&, const std::string&,
                           SimpleCallback callback) {
    callback("cloud/jellyfin/readonly");
}

void JellyfinDrive::remove(const std::vector<std::string>&,
                           SimpleCallback callback) {
    callback("cloud/jellyfin/readonly");
}

void JellyfinDrive::move(const std::vector<std::string>&, const std::string&,
                         SimpleCallback callback) {
    callback("cloud/jellyfin/readonly");
}

}  // namespace cloud
