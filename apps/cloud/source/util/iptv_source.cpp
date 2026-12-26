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
constexpr const char* kEpgCacheFile = "epg_cache.json";
constexpr int kTimeoutMs = 8000;
constexpr int kCacheMinutes = 30;
constexpr size_t kMaxChannels = 500;
constexpr size_t kMaxLinesPerChannel = 4;

/// 节目单接口：那份 xml 有 7 MB 量级，让真机去下不划算（十几秒还吃堆），改成
/// 服务端抓 + 缓存，客户端只拉「每个台现在在播什么」这份几十 KB 的 JSON。
constexpr const char* kEpgApiUrl = "https://ecfun.cc/api/v1/tv/epg";

std::mutex gMutex;
/// Configured source, mirrored from the config file on first use.
std::string gSource;
IptvSnapshot gSnapshot;
bool gLoaded = false;
/// When the last fetch attempt ran; a failed attempt also counts so a broken
/// source is not retried on every page view.
std::chrono::steady_clock::time_point gFetchedAt{};

/// 播放列表声明的 guide 地址（m3u 头部的 x-tvg-url），空就走接口自己的默认源。
std::string gEpgGuide;
/// channelId -> 正在播的那一条。空 map 表示还没拉过 / 拉失败过。
std::map<std::string, IptvProgramme> gProgrammes;
/// 上一次成功拉节目单的时刻。节目名几十分钟就过期，跟播放列表一样按 30 分钟
/// 算新鲜度 —— 只靠缓存会让行上挂着几小时前的节目。
std::chrono::steady_clock::time_point gEpgFetchedAt{};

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

std::string epgCachePath() { return nxkit::dataPath(kEpgCacheFile); }

/// 频道 id 的规范化键。节目单的写法跟着源走：iptv-api 容器产出的是 "CCTV-1"
/// （跟 m3u 的 tvg-name 一致），fanmingming 的 e.xml 是 "CCTV1"。去掉横杠两边就
/// 对得上了 —— 服务端按同一条规则存，这里按同一条规则查。
std::string epgKey(const std::string& id) {
    std::string key;
    key.reserve(id.size());
    for (char c : id)
        if (c != '-') key += c;
    return key;
}

/// Percent-encodes the characters that would break out of a query value.
std::string urlEncodeQuery(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '/' || c == ':') {
            out += c;
            continue;
        }
        out += '%';
        out += kHex[(unsigned char)c >> 4];
        out += kHex[(unsigned char)c & 0x0F];
    }
    return out;
}

/// 节目单接口那份 JSON：{"programs": {"CCTV1": {"title":…,"start":…,"stop":…}}}
/// 频道键就是 m3u 的 tvg-name，跟 IptvChannel::epgId 对得上。
void parseGuideJson(const std::string& text,
                    std::map<std::string, IptvProgramme>& out) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(text);
    } catch (...) {
        return;
    }
    const auto items = doc.find("programs");
    if (items == doc.end() || !items->is_object()) return;
    for (auto it = items->begin(); it != items->end(); ++it) {
        const nlohmann::json& item = it.value();
        if (!item.is_object()) continue;
        IptvProgramme programme;
        programme.title = item.value("title", std::string());
        programme.start = item.contains("start") ? item["start"].get<time_t>() : 0;
        programme.stop = item.contains("stop") ? item["stop"].get<time_t>() : 0;
        if (programme.title.empty()) continue;
        out[epgKey(it.key())] = programme;
    }
}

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

/// `x-tvg-url="…"` out of the #EXTM3U header line: the playlist declares where
/// its programme guide lives. Empty when it does not declare one.
std::string attrOfHeader(const std::string& text, const char* key) {
    const size_t header = text.find("#EXTM3U");
    if (header == std::string::npos) return std::string();
    const size_t end = text.find('\n', header);
    const std::string line = text.substr(
        header, end == std::string::npos ? std::string::npos : end - header);
    return attrValue(line, key);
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
    std::string pendingLogo;
    std::string pendingEpgId;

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
                            channel.logo = pendingLogo;
                            channel.epgId = pendingEpgId;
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
            // tvg-name 是节目单里的 id（"CCTV1"），台名是 "CCTV-1"：两个都得
            // 留着，覆盖掉前者就查不到节目了。
            pendingEpgId = attrValue(line, "tvg-name");
            pendingName = pendingEpgId;
            pendingLogo = attrValue(line, "tvg-logo");
            const size_t comma = line.find_last_of(',');
            if (comma != std::string::npos) {
                const std::string display = trim(line.substr(comma + 1));
                if (!display.empty()) pendingName = display;
            }
            if (pendingEpgId.empty()) pendingEpgId = pendingName;
            pending = !isPseudoChannel(pendingGroup, pendingName);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
}

bool downloadSource(const std::string& url, std::string& text,
                    std::string& error, int timeoutMs = kTimeoutMs) {
    cpr::Session session;
    session.SetUrl(cpr::Url{url});
    session.SetHeader(cpr::Header{{"User-Agent", kUserAgent}});
    session.SetTimeout(cpr::Timeout{timeoutMs});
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
    const std::string guide = doc.value("epg_guide", std::string());
    if (!guide.empty()) gEpgGuide = guide;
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
        channel.logo = item.value("logo", std::string());
        channel.epgId = item.value("epg", std::string());
        if (channel.name.empty()) continue;
        if (channel.epgId.empty()) channel.epgId = channel.name;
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
        item["logo"] = channel.logo;
        item["epg"] = channel.epgId;
        item["urls"] = channel.urls;
        channels.push_back(std::move(item));
    }
    nlohmann::json doc;
    doc["source"] = gSnapshot.source;
    doc["epg_guide"] = gEpgGuide;
    doc["updated"] = gSnapshot.updatedAt;
    doc["channels"] = std::move(channels);

    nxkit::ensureDataDirectory();
    std::ofstream out(cachePath(), std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << doc.dump();
}

void loadEpgCacheLocked() {
    std::ifstream in(epgCachePath(), std::ios::binary);
    if (!in) return;
    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return;
    }
    if (!doc.is_object()) return;
    const std::string guide = doc.value("epg_guide", std::string());
    if (!guide.empty()) gEpgGuide = guide;

    const auto items = doc.find("programs");
    if (items == doc.end() || !items->is_object()) return;
    const time_t now = time(nullptr);
    for (auto it = items->begin(); it != items->end(); ++it) {
        const nlohmann::json& item = it.value();
        if (!item.is_array() || item.size() < 3) continue;
        IptvProgramme programme;
        programme.start = item[0].get<time_t>();
        programme.stop = item[1].get<time_t>();
        programme.title = item[2].get<std::string>();
        // 播完的条目没用了：丢掉，好让下一次 epgFetch() 去拉新的。
        if (programme.stop != 0 && programme.stop <= now) continue;
        gProgrammes[epgKey(it.key())] = programme;
    }
}

void saveEpgCacheLocked() {
    if (gProgrammes.empty()) return;
    nlohmann::json programs = nlohmann::json::object();
    for (const auto& entry : gProgrammes) {
        programs[entry.first] = nlohmann::json::array(
            {entry.second.start, entry.second.stop, entry.second.title});
    }
    nlohmann::json doc;
    doc["epg_guide"] = gEpgGuide;
    doc["updated"] = localStamp();
    doc["programs"] = std::move(programs);

    nxkit::ensureDataDirectory();
    std::ofstream out(epgCachePath(), std::ios::binary | std::ios::trunc);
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
    // 节目单也一样：上次那份留着，打开就能看到当前节目，后台再拉新的。
    loadEpgCacheLocked();
    // A local m3u never changes on its own: the cached copy stays valid, so
    // opening the page shows the list right away instead of waiting for the
    // first fetch. (An http source keeps its one synchronous fetch.)
    if (!gSource.empty() && !startsWith(gSource, "http://") &&
        !startsWith(gSource, "https://") && !gSnapshot.channels.empty()) {
        gFetchedAt = std::chrono::steady_clock::now();
    }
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
    // 播放列表自己声明节目单在哪：用户导入的 m3u 可能指向别家的 guide，把它当
    // ?url= 传给接口，服务端去抓。
    gEpgGuide = attrOfHeader(text, "x-tvg-url");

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

std::string stripEmoji(const std::string& text) {
    static const unsigned long kKeep[] = {
        0x0020, 0x2060,  // ASCII, Latin and general punctuation
        0x3000, 0x3130,  // CJK punctuation, kana, compatibility jamo
        0x3400, 0x9FFF,  // CJK ideographs
        0xAC00, 0xD7AF,  // Hangul
        0xF900, 0xFAFF,  // CJK compatibility ideographs
        0xFF00, 0xFFEF,  // half / full width forms
        0x20000, 0x2FFFF // CJK extension B
    };
    std::string out;
    for (size_t i = 0; i < text.size();) {
        const unsigned char lead = (unsigned char)text[i];
        size_t length = lead < 0x80   ? 1
                       : lead < 0xE0  ? 2
                       : lead < 0xF0  ? 3
                                      : 4;
        if (i + length > text.size()) length = text.size() - i;
        unsigned long code = 0;
        if (length == 1) {
            code = lead;
        } else {
            const unsigned char* bytes = (const unsigned char*)text.data() + i;
            const unsigned mask =
                length == 2 ? 0x1F : (length == 3 ? 0x0F : 0x07);
            code = bytes[0] & mask;
            for (size_t k = 1; k < length; k++)
                code = (code << 6) | (bytes[k] & 0x3F);
        }
        bool keep = false;
        // sizeof 是字节数：unsigned long 在 64 位上是 8 字节，拿它当元素个数
        // 用会读过数组尾巴，读到什么都算数（📺 就是这么漏过去的）。
        for (size_t k = 0; k + 1 < sizeof(kKeep) / sizeof(kKeep[0]); k += 2)
            if (code >= kKeep[k] && code <= kKeep[k + 1]) keep = true;
        if (keep) out.append(text, i, length);
        i += length;
    }
    const size_t begin = out.find_first_not_of(" \t");
    return begin == std::string::npos ? std::string() : out.substr(begin);
}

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

IptvGrouping groupChannels(const std::vector<IptvChannel>& channels) {
    IptvGrouping grouping;
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < channels.size(); i++) {
        if (isPseudoChannel(channels[i].group, channels[i].name)) continue;
        const std::string& group = channels[i].group;
        auto found = index.find(group);
        if (found == index.end()) {
            index[group] = grouping.groups.size();
            grouping.groups.push_back(group);
            grouping.members.push_back(std::vector<size_t>{i});
        } else {
            grouping.members[found->second].push_back(i);
        }
    }
    return grouping;
}

int neighbourChannel(const std::vector<IptvChannel>& channels, int from,
                     int step) {
    const int total = (int)channels.size();
    if (total == 0) return -1;
    if (from < 0 || from >= total) {
        // Nothing playing yet: the first (or last) playable channel.
        for (int i = 0; i < total; i++) {
            const int index = step > 0 ? i : total - 1 - i;
            if (!channels[(size_t)index].urls.empty()) return index;
        }
        return -1;
    }
    for (int walk = 0; walk < total; walk++) {
        const int index = ((from + step * (walk + 1)) % total + total) % total;
        if (!channels[(size_t)index].urls.empty()) return index;
    }
    return -1;
}

void tvRecordWatched(const IptvChannel& channel, int groupIndex) {
    if (channel.name.empty()) return;
    auto& config = nxkit::Config::instance();
    // 记住这次看的台、分组和台标地址：下次打开直接落回它上面，「我的」页面那
    // 张入口卡也要用台标地址画最近看过的台。
    config.setString("player.tv_last_channel", channel.name);
    config.setString("player.tv_last_logo", channel.logo);
    config.setInt("player.tv_last_group", groupIndex);
    // 最近看过的台：最新的置顶、去掉重名的，最多留 3 个（卡片只画 3 块）。
    // 分组剥掉 emoji 再存 —— 卡片是 NanoVG 画的，留着 emoji 就是一排豆腐块。
    nlohmann::json recent = nlohmann::json::array();
    recent.push_back({{"n", channel.name},
                      {"l", channel.logo},
                      {"g", stripEmoji(channel.group)}});
    const nlohmann::json& root = config.data();
    if (root.contains("player") && root["player"].contains("tv_recent")) {
        for (const nlohmann::json& item : root["player"]["tv_recent"]) {
            if (recent.size() >= 3) break;
            if (!item.is_object()) continue;
            if (item.value("n", std::string()) == channel.name) continue;
            recent.push_back(item);
        }
    }
    config.setValue("player.tv_recent", recent);
    config.save();
}

/// "player.tv_lines" 是一个 {台名: 线路下标} 的对象，跟 tv_recent 一样直接读写
/// config 的 json 树。
nlohmann::json tvLinesLocked() {
    const nlohmann::json& root = nxkit::Config::instance().data();
    if (root.contains("player") && root["player"].contains("tv_lines") &&
        root["player"]["tv_lines"].is_object())
        return root["player"]["tv_lines"];
    return nlohmann::json::object();
}

size_t tvLastLine(const std::string& channelName, size_t lineCount) {
    if (channelName.empty() || lineCount < 2) return 0;
    std::lock_guard<std::mutex> lock(gMutex);
    const nlohmann::json lines = tvLinesLocked();
    const auto found = lines.find(channelName);
    if (found == lines.end() || !found->is_number_integer()) return 0;
    const size_t index = (size_t)found->get<int>();
    return index < lineCount ? index : 0;
}

void tvRecordLine(const std::string& channelName, size_t index) {
    if (channelName.empty()) return;
    std::lock_guard<std::mutex> lock(gMutex);
    nlohmann::json lines = tvLinesLocked();
    lines[channelName] = index;
    nxkit::Config::instance().setValue("player.tv_lines", lines);
    nxkit::Config::instance().save();
}

bool epgNeedsFetch() {
    std::lock_guard<std::mutex> lock(gMutex);
    ensureLoadedLocked();
    if (gEpgFetchedAt == std::chrono::steady_clock::time_point{}) return true;
    return std::chrono::steady_clock::now() - gEpgFetchedAt >
           std::chrono::minutes(kCacheMinutes);
}

void epgFetch() {
    std::string url;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        ensureLoadedLocked();
        // 播放列表自带 guide 就把它交给接口去抓；没带就用接口自己的默认源。
        url = gEpgGuide.empty() ? kEpgApiUrl
                                : std::string(kEpgApiUrl) +
                                      "?url=" + urlEncodeQuery(gEpgGuide);
    }
    std::string text;
    std::string error;
    if (!downloadSource(url, text, error)) return;

    std::map<std::string, IptvProgramme> programmes;
    parseGuideJson(text, programmes);
    std::lock_guard<std::mutex> lock(gMutex);
    gProgrammes = std::move(programmes);
    gEpgFetchedAt = std::chrono::steady_clock::now();
    saveEpgCacheLocked();
}

IptvProgramme epgNow(const std::string& channelId) {
    if (channelId.empty()) return IptvProgramme();
    std::lock_guard<std::mutex> lock(gMutex);
    const auto found = gProgrammes.find(epgKey(channelId));
    return found == gProgrammes.end() ? IptvProgramme() : found->second;
}

}  // namespace cloud
