//
// cloud: IPTV playlist (m3u) source used by the LAN share "TV" tab.
//

#include "cloud/util/iptv_source.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr const char* kConfigKey = "share.iptv_source";
constexpr const char* kUserAgent = "AnyCloud/2.1.0";
constexpr const char* kCacheFile = "iptv_cache.json";
constexpr int kTimeoutMs = 8000;
constexpr int kCacheMinutes = 30;
constexpr size_t kMaxChannels = 500;
constexpr size_t kMaxLinesPerChannel = 4;

std::mutex gMutex;
/// Configured source, mirrored from the config file on first use.
std::string gSource;
IptvSnapshot gSnapshot;
bool gLoaded = false;
/// When the last fetch attempt ran; a failed attempt also counts so a broken
/// source is not retried on every page view.
std::chrono::steady_clock::time_point gFetchedAt{};

std::string trim(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() &&
           std::isspace((unsigned char)text[begin]) != 0)
        begin++;
    size_t end = text.size();
    while (end > begin && std::isspace((unsigned char)text[end - 1]) != 0) end--;
    return text.substr(begin, end - begin);
}

bool startsWith(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

std::string localStamp() {
    const time_t now = time(nullptr);
    struct tm tmv {};
    localtime_r(&now, &tmv);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &tmv);
    return buffer;
}

std::string cachePath() { return nxkit::dataPath(kCacheFile); }

/// "key=\"value\"" out of an #EXTINF line, empty when the attribute is absent.
std::string attrValue(const std::string& line, const char* key) {
    const std::string needle = std::string(key) + "=\"";
    const size_t pos = line.find(needle);
    if (pos == std::string::npos) return std::string();
    const size_t begin = pos + needle.size();
    const size_t end = line.find('"', begin);
    if (end == std::string::npos) return std::string();
    return trim(line.substr(begin, end - begin));
}

/// Some lists carry a pseudo entry that only reports when the playlist itself
/// was generated ("更新时间" in a group, or a bare timestamp as the name). It
/// has no stream behind it and must not show up as a channel.
bool isPseudoChannel(const std::string& group, const std::string& name) {
    if (group.find("更新时间") != std::string::npos) return true;
    if (name == "更新时间") return true;
    // Date prefix "YYYY-M-D" (one or two digits for month / day).
    size_t cursor = 0;
    for (int part = 0; part < 3; part++) {
        const size_t begin = cursor;
        while (cursor < name.size() &&
               std::isdigit((unsigned char)name[cursor]) != 0)
            cursor++;
        const size_t digits = cursor - begin;
        if (part == 0 ? digits != 4 : (digits < 1 || digits > 2)) return false;
        if (part < 2) {
            if (cursor >= name.size() || name[cursor] != '-') return false;
            cursor++;
        }
    }
    return true;
}

/// Splits an m3u into channels. Every #EXTINF opens an entry, the first
/// http(s) line right after it becomes the stream; a later #EXTINF with the
/// same group and name adds one more line to that channel instead.
void parsePlaylist(const std::string& text,
                   std::vector<IptvChannel>& channels) {
    std::map<std::string, size_t> index;  // group + '\n' + name -> channel
    bool pending = false;
    std::string pendingGroup;
    std::string pendingName;

    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find('\n', start);
        std::string line = text.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line = trim(line);
        if (!line.empty() && line[0] != '#') {
            if (!startsWith(line, "http://") && !startsWith(line, "https://")) {
                // Not a playable stream (udp://, rtmp://, junk): drop the entry
                // so it cannot bind to a later url.
                pending = false;
            } else if (pending) {
                pending = false;
                if (!pendingName.empty()) {
                    const std::string key = pendingGroup + '\n' + pendingName;
                    auto found = index.find(key);
                    if (found == index.end()) {
                        if (channels.size() < kMaxChannels) {
                            IptvChannel channel;
                            channel.group = pendingGroup;
                            channel.name = pendingName;
                            channel.urls.push_back(line);
                            index[key] = channels.size();
                            channels.push_back(std::move(channel));
                        }
                    } else {
                        IptvChannel& channel = channels[found->second];
                        const auto duplicate =
                            std::find(channel.urls.begin(), channel.urls.end(),
                                      line);
                        if (channel.urls.size() < kMaxLinesPerChannel &&
                            duplicate == channel.urls.end())
                            channel.urls.push_back(line);
                    }
                }
            }
        } else if (line.rfind("#EXTINF", 0) == 0) {
            pendingGroup = attrValue(line, "group-title");
            pendingName = attrValue(line, "tvg-name");
            const size_t comma = line.find_last_of(',');
            if (comma != std::string::npos) {
                const std::string display = trim(line.substr(comma + 1));
                if (!display.empty()) pendingName = display;
            }
            pending = !isPseudoChannel(pendingGroup, pendingName);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
}

bool downloadSource(const std::string& url, std::string& text,
                    std::string& error) {
    cpr::Session session;
    session.SetUrl(cpr::Url{url});
    session.SetHeader(cpr::Header{{"User-Agent", kUserAgent}});
    session.SetTimeout(cpr::Timeout{kTimeoutMs});
    session.SetOption(cpr::Redirect{true});
    nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
    // No system trust store and the console clock is usually wrong, so
    // verification would reject every https source.
    session.SetOption(cpr::VerifySsl{false});
#endif
    const cpr::Response response = session.Get();
    if (response.error.code != cpr::ErrorCode::OK) {
        error = "无法连接到源，请检查地址";
        return false;
    }
    if (response.status_code < 200 || response.status_code >= 300) {
        error = "源返回异常（HTTP " + std::to_string(response.status_code) + "）";
        return false;
    }
    text = response.text;
    return true;
}

bool readSource(const std::string& source, std::string& text,
                std::string& error) {
    if (startsWith(source, "http://") || startsWith(source, "https://"))
        return downloadSource(source, text, error);

    // Local file on the card. The page tells the user to type "sdcard:", the
    // console meanwhile mounts the card as "sdmc:".
    std::string path = source;
    if (path.rfind("sdcard:", 0) == 0) path = "sdmc:" + path.substr(7);

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "无法读取本地 m3u 文件，请检查路径";
        return false;
    }
    text.assign(std::istreambuf_iterator<char>(in),
                std::istreambuf_iterator<char>());
    return true;
}

void loadCacheLocked() {
    std::ifstream in(cachePath(), std::ios::binary);
    if (!in) return;
    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return;
    }
    if (!doc.is_object()) return;
    // Channels of another source would be stale: only reuse a matching cache.
    if (doc.value("source", std::string()) != gSource) return;
    const auto items = doc.find("channels");
    if (items == doc.end() || !items->is_array()) return;

    IptvSnapshot snapshot;
    snapshot.source = gSource;
    snapshot.updatedAt = doc.value("updated", std::string());
    for (const auto& item : *items) {
        if (snapshot.channels.size() >= kMaxChannels) break;
        if (!item.is_object()) continue;
        IptvChannel channel;
        channel.group = item.value("group", std::string());
        channel.name = item.value("name", std::string());
        if (channel.name.empty()) continue;
        const auto urls = item.find("urls");
        if (urls != item.end() && urls->is_array()) {
            for (const auto& url : *urls) {
                if (channel.urls.size() >= kMaxLinesPerChannel) break;
                if (url.is_string())
                    channel.urls.push_back(url.get<std::string>());
            }
        }
        snapshot.channels.push_back(std::move(channel));
    }
    gSnapshot = std::move(snapshot);
}

void saveCacheLocked() {
    if (gSnapshot.channels.empty()) return;

    nlohmann::json channels = nlohmann::json::array();
    for (const auto& channel : gSnapshot.channels) {
        nlohmann::json item;
        item["group"] = channel.group;
        item["name"] = channel.name;
        item["urls"] = channel.urls;
        channels.push_back(std::move(item));
    }
    nlohmann::json doc;
    doc["source"] = gSnapshot.source;
    doc["updated"] = gSnapshot.updatedAt;
    doc["channels"] = std::move(channels);

    nxkit::ensureDataDirectory();
    std::ofstream out(cachePath(), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << doc.dump();
}

void ensureLoadedLocked() {
    if (gLoaded) return;
    gLoaded = true;
    gSource = trim(nxkit::Config::instance().getString(kConfigKey, ""));
    gSnapshot = IptvSnapshot();
    gSnapshot.source = gSource;
    // Show the playlists of the previous run right away; the timestamp stays
    // empty so the next snapshot() still tries the network once.
    if (!gSource.empty()) loadCacheLocked();
}

void fetchLocked() {
    gFetchedAt = std::chrono::steady_clock::now();
    gSnapshot.source = gSource;

    std::string text;
    std::string error;
    if (!readSource(gSource, text, error)) {
        gSnapshot.error = error;
        return;
    }
    if (text.find("#EXTINF") == std::string::npos) {
        gSnapshot.error = "返回内容不是有效的 m3u";
        return;
    }

    std::vector<IptvChannel> channels;
    parsePlaylist(text, channels);
    if (channels.empty()) {
        gSnapshot.error = "播放列表里没有可播放的频道";
        return;
    }
    // Success: replace the list and clear the previous error.
    gSnapshot.channels = std::move(channels);
    gSnapshot.updatedAt = localStamp();
    gSnapshot.error.clear();
    saveCacheLocked();
}

}  // namespace

std::string iptvSource() {
    std::lock_guard<std::mutex> lock(gMutex);
    ensureLoadedLocked();
    return gSource;
}

void iptvSetSource(const std::string& source) {
    const std::string value = trim(source);
    std::lock_guard<std::mutex> lock(gMutex);
    ensureLoadedLocked();
    gSource = value;
    gFetchedAt = std::chrono::steady_clock::time_point{};
    gSnapshot = IptvSnapshot();
    gSnapshot.source = value;
    std::remove(cachePath().c_str());

    auto& config = nxkit::Config::instance();
    config.setString(kConfigKey, value);
    config.save();
}

IptvSnapshot iptvSnapshot(bool forceRefresh) {
    std::lock_guard<std::mutex> lock(gMutex);
    ensureLoadedLocked();
    if (gSource.empty()) {
        gSnapshot = IptvSnapshot();
        gSnapshot.error = "cloud/tv/err_nosource";
        return gSnapshot;
    }

    const bool changed = gSnapshot.source != gSource;
    const bool expired =
        gFetchedAt == std::chrono::steady_clock::time_point{} ||
        std::chrono::steady_clock::now() - gFetchedAt >
            std::chrono::minutes(kCacheMinutes);
    if (forceRefresh || changed || expired) fetchLocked();
    return gSnapshot;
}

void iptvSaveCache() {
    std::lock_guard<std::mutex> lock(gMutex);
    ensureLoadedLocked();
    saveCacheLocked();
}

}  // namespace cloud
