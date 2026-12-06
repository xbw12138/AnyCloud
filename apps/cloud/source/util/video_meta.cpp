//
// cloud: poster lookup for video files that have no provider thumbnail.
//
// SMB / WebDAV shares list no artwork, so a folder of movies used to show a
// generic badge. The file name is cleaned of release tags and looked up on
// Douban (Chinese titles), Bangumi (anime / live-action) and the free iTunes
// Search API. The jpeg and "nothing found" answers are cached on the SD card,
// so each title is queried at most once.
//

#include "cloud/util/video_meta.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <borealis.hpp>
#include <cpr/async.h>
#include <nlohmann/json.hpp>

#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr const char* kDoubanSuggest = "https://movie.douban.com/j/subject_suggest";
constexpr const char* kBangumiSearch = "https://api.bgm.tv/v0/search/subjects";
constexpr const char* kItunesSearch = "https://itunes.apple.com/search";
constexpr const char* kUserAgent = "AnyCloud/2.4 (Nintendo Switch)";
/// Douban answers an empty list to non-browser clients, so the suggest call
/// uses a browser identity (the app UA keeps the other sources working).
constexpr const char* kBrowserUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/120.0 Safari/537.36";
/// Cache namespace. Bumping it invalidates answers produced by older,
/// broken lookups (the iTunes movie filter used to return nothing).
constexpr const char* kCacheVersion = "v2";

struct LookupState {
    std::mutex mutex;
    /// Key -> local cover path; an empty value means "looked up, no match".
    std::unordered_map<std::string, std::string> done;
    std::unordered_map<std::string,
                       std::vector<std::function<void(const std::string&)>>>
        pending;
};

LookupState& lookups() {
    static LookupState state;
    return state;
}

/// FNV-1a: stable across runs, unlike std::hash.
std::string cacheKey(const std::string& text) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%016llx", (unsigned long long)hash);
    return buffer;
}

std::string cacheDirectory() {
    const std::string directory = nxkit::dataPath("meta/");
    nxkit::ensureDirectory(directory);
    return directory;
}

bool readFile(const std::string& path, std::string& out) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    char buffer[4096];
    size_t read = 0;
    while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0)
        out.append(buffer, read);
    fclose(file);
    return true;
}

bool fileExists(const std::string& path) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    fclose(file);
    return true;
}

bool writeFile(const std::string& path, const std::string& body) {
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;
    const bool ok = fwrite(body.data(), 1, body.size(), file) == body.size();
    fclose(file);
    return ok;
}

std::string lowerCopy(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text)
        out.push_back((char)std::tolower(c));
    return out;
}

std::string trimSpaces(const std::string& text) {
    size_t begin = text.find_first_not_of(' ');
    if (begin == std::string::npos) return std::string();
    size_t end = text.find_last_not_of(' ');
    return text.substr(begin, end - begin + 1);
}

bool isAllDigits(const std::string& text) {
    if (text.empty()) return false;
    for (unsigned char c : text)
        if (std::isdigit(c) == 0) return false;
    return true;
}

/// Release tags that end the meaningful part of "Movie.Name.2019.2160p...".
bool isReleaseTag(const std::string& lower) {
    static const char* kTags[] = {
        "2160p", "1080p", "720p",   "480p",   "576p",  "4k",      "8k",
        "uhd",   "hdr",   "hdr10",  "hdr10+", "dv",    "dolby",   "vision",
        "web",   "webrip","web-dl", "webdl",  "bluray","blu-ray", "bdrip",
        "brrip", "remux", "dvdrip", "hdtv",   "hdrip", "x264",    "x265",
        "h264",  "h265",  "hevc",   "avc",    "av1",   "aac",     "ac3",
        "eac3",  "dts",   "ddp",    "dd+",    "atmos", "truehd",  "flac",
        "10bit", "8bit",  "60fps",  "hq",     "chs",   "cht",     "eng",
        "jpn",   "kor",   "国语",   "中字",   "中英",  "双语",    "内嵌",
        "外挂",  "无删减","完整版", "高清",   "蓝光",  "抢先版",  "tc",
        "ts",    "cam",
    };
    for (const char* tag : kTags)
        if (lower == tag) return true;
    return false;
}

/// "s01e02", "ep05", "e07", "第12集".
bool isEpisodeTag(const std::string& lower) {
    if (lower.empty()) return false;
    if (lower.compare(0, 2, "ep") == 0 && lower.size() > 2) {
        for (size_t i = 2; i < lower.size(); i++)
            if (std::isdigit((unsigned char)lower[i]) == 0) return false;
        return true;
    }
    if (lower[0] == 's') {
        const size_t e = lower.find('e', 1);
        if (e != std::string::npos && e > 1 && e + 1 < lower.size()) {
            bool ok = true;
            for (size_t i = 1; i < lower.size() && ok; i++) {
                if (i == e) continue;
                if (std::isdigit((unsigned char)lower[i]) == 0) ok = false;
            }
            if (ok) return true;
        }
    }
    return false;
}

/// "第12集" / "第十二话"; a season marker such as "第一季" is part of the
/// title and must be kept.
bool isChineseEpisodeTag(const std::string& word) {
    const size_t at = word.find("第");
    if (at == std::string::npos) return false;
    size_t i = at + std::string("第").size();
    if (i >= word.size()) return false;
    if (std::isdigit((unsigned char)word[i]) != 0) {
        while (i < word.size() && std::isdigit((unsigned char)word[i]) != 0) i++;
    } else {
        // "第十二集": consume up to three Chinese numerals.
        static const char* kNumerals[] = {"零", "一", "二", "三", "四", "五",
                                          "六", "七", "八", "九", "十"};
        bool matched = false;
        for (int count = 0; count < 3; count++) {
            bool advanced = false;
            for (const char* numeral : kNumerals) {
                const std::string token(numeral);
                if (word.compare(i, token.size(), token) == 0) {
                    i += token.size();
                    matched = true;
                    advanced = true;
                    break;
                }
            }
            if (!advanced) break;
        }
        if (!matched) return false;
    }
    const std::string tail = word.substr(i);
    return tail == "集" || tail == "话" || tail == "期" || tail == "回";
}

/// True when the text contains a CJK character (rough UTF-8 lead-byte test).
bool hasCjk(const std::string& text) {
    for (unsigned char byte : text)
        if (byte >= 0xE4 && byte <= 0xE9) return true;
    return false;
}

/// "S01" / "Season": everything after it is episode metadata.
bool isSeasonTag(const std::string& lower) {
    if (lower == "season") return true;
    if (lower.size() > 1 && lower[0] == 's') {
        for (size_t i = 1; i < lower.size(); i++)
            if (std::isdigit((unsigned char)lower[i]) == 0) return false;
        return true;
    }
    return false;
}

/// "星际穿越4k" / "沙丘2160p": the tag is glued to the title with no
/// separator, so split it by hand.
std::string stripGluedTag(const std::string& word) {
    static const char* kTags[] = {"2160p", "1080p", "720p", "480p", "576p",
                                  "4k",    "8k"};
    const std::string lower = lowerCopy(word);
    for (const char* tag : kTags) {
        const std::string suffix(tag);
        if (lower.size() <= suffix.size()) continue;
        if (lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) != 0)
            continue;
        const std::string prefix = word.substr(0, word.size() - suffix.size());
        if (hasCjk(prefix)) return prefix;
    }
    return word;
}

void replaceAll(std::string& text, const char* from, const char* to) {
    const std::string needle(from);
    const std::string replacement(to);
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
}

/// Cleans one name, stopping at the first episode / quality marker.
std::string cleanName(const std::string& raw) {
    std::string name = raw;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    // Full-width brackets and spaces appear in Chinese release names.
    replaceAll(name, "（", "(");
    replaceAll(name, "）", ")");
    replaceAll(name, "［", "[");
    replaceAll(name, "］", "]");
    replaceAll(name, "｛", "{");
    replaceAll(name, "｝", "}");
    replaceAll(name, "　", " ");
    // Drop a short extension; dots are also used as word separators below.
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0 && name.size() - dot <= 5)
        name = name.substr(0, dot);

    std::vector<std::string> words;
    std::vector<bool> bracketed;
    std::string current;
    bool inBracket = false;
    bool currentBracketed = false;
    auto flush = [&words, &bracketed, &current, &currentBracketed] {
        if (!current.empty()) {
            words.push_back(current);
            bracketed.push_back(currentBracketed);
            current.clear();
        }
    };
    for (char c : name) {
        const unsigned char byte = (unsigned char)c;
        if (c == '[' || c == '{' || c == '(') {
            flush();
            inBracket = true;
            continue;
        }
        if (c == ']' || c == '}' || c == ')') {
            flush();
            inBracket = false;
            continue;
        }
        if (c == '.' || c == '_' || c == '+' || std::isspace(byte) != 0) {
            flush();
            continue;
        }
        currentBracketed = inBracket;
        current.push_back(c);
    }
    flush();

    std::string cleaned;
    for (size_t index = 0; index < words.size(); index++) {
        const std::string word = stripGluedTag(words[index]);
        const std::string lower = lowerCopy(word);
        if (isChineseEpisodeTag(word)) break;
        if (isEpisodeTag(lower)) break;
        if (isSeasonTag(lower)) break;
        if (isReleaseTag(lower)) break;
        // Fansub groups sit in brackets before the actual title
        // ("[Nekomoe kissaten][升空的焰火...]"); the Chinese group is kept.
        if (bracketed[index] && !hasCjk(word)) continue;
        if (!cleaned.empty()) cleaned += ' ';
        cleaned += word;
    }
    return trimSpaces(cleaned);
}

/// "15", "第03集" or "S01E04" alone tell nothing about the title.
bool isGenericTitle(const std::string& cleaned) {
    if (cleaned.empty() || isAllDigits(cleaned)) return true;
    if (cleaned.compare(0, 3, "第") == 0) return true;
    return false;
}

/// Common container folders ("Movies", "视频"). Looking them up would attach
/// a random poster to every loose file inside.
bool isGenericFolderName(const std::string& cleaned) {
    if (cleaned.empty()) return true;
    const std::string lower = lowerCopy(cleaned);
    static const char* kNames[] = {
        "movie",   "movies",   "video",  "videos",  "tv",      "tvshow",
        "tvshows", "show",     "shows",  "download", "downloads",
        "media",   "film",     "films",  "anime",   "电影",    "影片",
        "视频",    "影视",     "动漫",   "下载",    "剧集",    "电视剧",
    };
    for (const char* name : kNames)
        if (lower == name) return true;
    return false;
}

std::string videoTitle(const std::string& name, const std::string& folder) {
    const std::string own = cleanName(name);
    if (!isGenericTitle(own)) return own;
    const std::string parent = cleanName(folder);
    if (!isGenericTitle(parent) && !isGenericFolderName(parent)) return parent;
    return std::string();
}

std::string largeArtwork(std::string url) {
    const std::string small = "100x100bb";
    const size_t at = url.find(small);
    if (at != std::string::npos) url.replace(at, small.size(), "600x600bb");
    return url;
}

void metaLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fclose(file);
}

/// A burst of lookups gets the home IP throttled by Douban (the suggest
/// endpoint then answers "[]"), so calls are spaced out process-wide.
void doubanThrottle() {
    static std::mutex mutex;
    static std::chrono::steady_clock::time_point last =
        std::chrono::steady_clock::now() - std::chrono::seconds(2);
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last);
    const auto gap = std::chrono::milliseconds(900);
    if (elapsed < gap)
        std::this_thread::sleep_for(gap - elapsed);
    last = std::chrono::steady_clock::now();
}

std::string doubanArtwork(const std::string& title, nxkit::HttpClient&,
                          bool& answered) {
    doubanThrottle();
    nxkit::HttpClient client;
    client.setHeader("User-Agent", kBrowserUserAgent);
    client.setHeader("Accept", "application/json, text/javascript, */*; q=0.01");
    client.setHeader("X-Requested-With", "XMLHttpRequest");
    client.setHeader("Referer", "https://movie.douban.com/");
    // Douban expects a "bid" cookie; without it the JSON comes back empty.
    client.setHeader("Cookie", "bid=Lq3x9ZkPq1A");
    const nxkit::HttpResult result =
        client.get(kDoubanSuggest, {{"q", title}}, 7000);
    if (!result.ok || result.body.empty()) return std::string();
    answered = true;
    try {
        const nlohmann::json doc = nlohmann::json::parse(result.body);
        if (!doc.is_array()) return std::string();
        for (const nlohmann::json& item : doc) {
            if (!item.is_object()) continue;
            const std::string type = item.value("type", std::string());
            // Music / book entries share the endpoint but are never a poster.
            if (type == "music" || type == "book") continue;
            std::string url = item.value("img", std::string());
            if (url.empty()) continue;
            if (url.rfind("//", 0) == 0) url = "https:" + url;
            return url;
        }
    } catch (...) {
    }
    return std::string();
}

std::string bangumiArtwork(const std::string& title, nxkit::HttpClient& client,
                           bool& answered) {
    // Bangumi is unreachable on some networks (the host resolves to a
    // blackhole); skip it for the rest of the session after a failure so
    // every poster does not wait for another timeout.
    static std::atomic<bool> unreachable(false);
    if (unreachable.load()) return std::string();
    nlohmann::json body;
    body["keyword"] = title;
    body["filter"]["type"] = nlohmann::json::array({2, 6});
    const nxkit::HttpResult result =
        client.postJson(kBangumiSearch, {{"limit", "1"}}, body, 4000);
    if (!result.ok) {
        unreachable.store(true);
        return std::string();
    }
    if (result.body.empty()) return std::string();
    answered = true;
    try {
        const nlohmann::json doc = nlohmann::json::parse(result.body);
        if (!doc.contains("data") || !doc["data"].is_array() ||
            doc["data"].empty())
            return std::string();
        const nlohmann::json& item = doc["data"][0];
        if (!item.contains("images") || !item["images"].is_object())
            return std::string();
        std::string url = item["images"].value("large", std::string());
        if (url.empty()) url = item["images"].value("common", std::string());
        // Some entries store a protocol-relative url.
        if (url.rfind("//", 0) == 0) url = "https:" + url;
        return url;
    } catch (...) {
        return std::string();
    }
}

/// Letters and digits only, lowercased; used for loose title comparison.
std::string asciiAlnum(const std::string& text) {
    std::string out;
    for (unsigned char c : text)
        if (std::isalnum(c) != 0) out.push_back((char)std::tolower(c));
    return out;
}

bool itunesMatches(const std::string& title, const nlohmann::json& item) {
    const std::string needle = asciiAlnum(title);
    if (needle.empty()) return false;
    static const char* kFields[] = {"trackName", "collectionName"};
    for (const char* field : kFields) {
        const std::string value = asciiAlnum(item.value(field, std::string()));
        if (value.empty()) continue;
        if (value.find(needle) != std::string::npos ||
            needle.find(value) != std::string::npos)
            return true;
    }
    return false;
}

std::string itunesArtwork(const std::string& title, nxkit::HttpClient& client,
                          bool& answered) {
    // The old "media=movie|tvShow" filter now returns an empty result set, so
    // search everything and pick a movie / tv episode that matches the title.
    const nxkit::Query query = {{"term", title}, {"limit", "10"}};
    const nxkit::HttpResult result = client.get(kItunesSearch, query, 7000);
    if (!result.ok || result.body.empty()) return std::string();
    answered = true;
    try {
        const nlohmann::json doc = nlohmann::json::parse(result.body);
        if (!doc.contains("results") || !doc["results"].is_array())
            return std::string();
        for (const nlohmann::json& item : doc["results"]) {
            if (!item.is_object()) continue;
            const std::string kind = item.value("kind", std::string());
            if (kind != "feature-movie" && kind != "tv-episode") continue;
            const std::string artwork =
                item.value("artworkUrl100", std::string());
            if (artwork.empty() || !itunesMatches(title, item)) continue;
            return largeArtwork(artwork);
        }
    } catch (...) {
    }
    return std::string();
}

}  // namespace

void fetchVideoCover(const std::string& name, const std::string& folder,
                     std::function<void(const std::string&)> onDone) {
    const std::string title = videoTitle(name, folder);
    if (title.empty()) {
        brls::sync([onDone] {
            if (onDone) onDone(std::string());
        });
        return;
    }

    const std::string key =
        cacheKey(std::string(kCacheVersion) + "|" + lowerCopy(title));
    const std::string directory = cacheDirectory();
    const std::string coverPath = directory + "video_" + key + ".jpg";
    const std::string missPath = directory + "video_" + key + ".miss";

    {
        auto& state = lookups();
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto cached = state.done.find(key);
        if (cached != state.done.end()) {
            std::string bytes;
            if (!cached->second.empty()) readFile(cached->second, bytes);
            brls::sync([onDone, bytes] {
                if (onDone) onDone(bytes);
            });
            return;
        }
        auto inFlight = state.pending.find(key);
        if (inFlight != state.pending.end()) {
            inFlight->second.push_back(std::move(onDone));
            return;
        }
        state.pending[key].push_back(std::move(onDone));
    }

    cpr::async([key, title, coverPath, missPath] {
        std::string path;
        std::string bytes;
        if (readFile(coverPath, bytes) && !bytes.empty()) {
            path = coverPath;
        } else if (fileExists(missPath)) {
            // The earlier lookup found nothing; do not hit the network again.
            bytes.clear();
        } else {
            nxkit::HttpClient client;
            client.setHeader("User-Agent", kUserAgent);
            client.setTimeout(7000);
            bool answered = false;
            // Douban matches Chinese release names best and is reachable from
            // mainland networks; Bangumi and iTunes cover the rest.
            auto trySource = [&](const char* source,
                                 std::string (*lookup)(
                                     const std::string&, nxkit::HttpClient&,
                                     bool&)) {
                if (!path.empty()) return;
                const std::string artwork = lookup(title, client, answered);
                metaLog(std::string("meta: ") + source + " q=" + title +
                        " -> " + (artwork.empty() ? "none" : artwork));
                if (artwork.empty()) return;
                // Douban's image CDN answers 418 without a referer.
                if (artwork.find("doubanio.com") != std::string::npos)
                    client.setHeader("Referer", "https://movie.douban.com/");
                const nxkit::HttpResult image = client.get(artwork, {}, 12000);
                if (image.ok && !image.body.empty() &&
                    writeFile(coverPath, image.body)) {
                    path = coverPath;
                    bytes = image.body;
                }
                metaLog("meta: image " + artwork + " status=" +
                        std::to_string(image.status) + " size=" +
                        std::to_string(image.body.size()));
            };
            trySource("douban", doubanArtwork);
            trySource("itunes", itunesArtwork);
            trySource("bangumi", bangumiArtwork);
            metaLog(std::string("meta: done q=") + title +
                    (path.empty() ? " miss" : " cover"));
            if (path.empty() && answered && !hasCjk(title)) {
                // A real "no match" answer; offline failures are retried later.
                // Chinese titles are not persisted as misses: Douban throttles
                // bursts with an empty list, which must not be cached forever.
                writeFile(missPath, std::string());
            }
        }

        std::vector<std::function<void(const std::string&)>> waiters;
        {
            auto& state = lookups();
            std::lock_guard<std::mutex> lock(state.mutex);
            state.done[key] = path;
            auto inFlight = state.pending.find(key);
            if (inFlight != state.pending.end()) {
                waiters = std::move(inFlight->second);
                state.pending.erase(inFlight);
            }
        }
        if (waiters.empty()) return;
        brls::sync([waiters, bytes] {
            for (const auto& callback : waiters)
                if (callback) callback(bytes);
        });
    });
}

}  // namespace cloud
