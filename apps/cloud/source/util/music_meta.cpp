//
// cloud: album / cover lookup through the free iTunes Search API.
//
// The API needs no key. One request per artist + title is enough: it returns
// the collection name, the release date and a 100 px artwork link that can be
// swapped for 600 px. Both the answer and the cover are cached on the SD card,
// so replaying a track never touches the network again.
//

#include "cloud/util/music_meta.hpp"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <borealis.hpp>
#include <cpr/async.h>
#include <nlohmann/json.hpp>

#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr const char* kSearchUrl = "https://itunes.apple.com/search";
constexpr const char* kLyricsUrl = "https://lrclib.net/api/get";
constexpr const char* kLyricsSearchUrl = "https://lrclib.net/api/search";
/// Written when a lookup found nothing, so replays skip the request.
constexpr const char* kLyricsMiss = "MISS";

/// Process-wide caches, so switching tracks back and forth never re-reads the
/// SD card and never fires the same network request twice at once.
struct MetaLookupState {
    std::mutex mutex;
    std::unordered_map<std::string, MusicMeta> done;
    std::unordered_map<std::string,
                       std::vector<std::function<void(const MusicMeta&)>>>
        pending;
};

struct LyricsLookupState {
    std::mutex mutex;
    /// Empty value means "looked up, nothing found" (mirrors kLyricsMiss).
    std::unordered_map<std::string, std::string> done;
    std::unordered_map<std::string,
                       std::vector<std::function<void(const std::string&)>>>
        pending;
};

MetaLookupState& metaLookups() {
    static MetaLookupState state;
    return state;
}

LyricsLookupState& lyricsLookups() {
    static LyricsLookupState state;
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

bool writeFile(const std::string& path, const std::string& body) {
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;
    const bool ok = fwrite(body.data(), 1, body.size(), file) == body.size();
    fclose(file);
    return ok;
}

bool readCache(const std::string& jsonPath, MusicMeta& meta) {
    std::string body;
    if (!readFile(jsonPath, body)) return false;
    try {
        const nlohmann::json doc = nlohmann::json::parse(body);
        meta.album = doc.value("album", std::string());
        meta.year = doc.value("year", std::string());
        const std::string cover = doc.value("cover", std::string());
        if (!cover.empty()) {
            const std::string path = cacheDirectory() + cover;
            std::string ignored;
            if (readFile(path, ignored)) meta.coverPath = path;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void writeCache(const std::string& jsonPath, const std::string& key,
                const MusicMeta& meta, const std::string& coverName) {
    nlohmann::json doc;
    doc["album"] = meta.album;
    doc["year"] = meta.year;
    doc["cover"] = coverName;
    writeFile(jsonPath, doc.dump());
    (void)key;
}

std::string largeArtwork(std::string url) {
    const std::string small = "100x100bb";
    const size_t at = url.find(small);
    if (at != std::string::npos) url.replace(at, small.size(), "600x600bb");
    return url;
}

/// "2016-11-25T07:00:00Z" -> "2016".
std::string yearOf(const std::string& date) {
    if (date.size() < 4) return std::string();
    for (size_t i = 0; i < 4; i++)
        if (date[i] < '0' || date[i] > '9') return std::string();
    return date.substr(0, 4);
}

}  // namespace

void fetchMusicMeta(const std::string& title, const std::string& artist,
                    std::function<void(const MusicMeta&)> onDone) {
    if (title.empty() && artist.empty()) return;

    const std::string key = cacheKey(artist + "|" + title);
    const std::string directory = cacheDirectory();
    const std::string jsonPath = directory + key + ".json";

    // In-memory hit: a replayed track answers instantly, without touching the
    // SD card again.
    {
        auto& state = metaLookups();
        std::lock_guard<std::mutex> lock(state.mutex);
        auto cached = state.done.find(key);
        if (cached != state.done.end()) {
            const MusicMeta meta = cached->second;
            brls::sync([onDone, meta] {
                if (onDone) onDone(meta);
            });
            return;
        }
    }

    MusicMeta cached;
    if (readCache(jsonPath, cached)) {
        {
            auto& state = metaLookups();
            std::lock_guard<std::mutex> lock(state.mutex);
            state.done[key] = cached;
        }
        // Still on the UI thread here; keep the contract identical either way.
        brls::sync([onDone, cached] {
            if (onDone) onDone(cached);
        });
        return;
    }

    // One network lookup per track: later callers queue behind the first.
    {
        auto& state = metaLookups();
        std::lock_guard<std::mutex> lock(state.mutex);
        auto inFlight = state.pending.find(key);
        if (inFlight != state.pending.end()) {
            inFlight->second.push_back(std::move(onDone));
            return;
        }
        state.pending[key].push_back(std::move(onDone));
    }

    cpr::async([key, directory, jsonPath, title, artist] {
        MusicMeta meta;
        std::string coverName;

        nxkit::HttpClient client;
        client.setHeader("User-Agent", "AnyCloud/2.2 (Nintendo Switch)");
        client.setTimeout(7000);

        const std::string term = artist.empty() ? title : artist + " " + title;

        // The Chinese store lists more local titles, so it is asked first; the
        // default store is the fallback when nothing comes back.
        nlohmann::json item;
        bool found = false;
        for (int attempt = 0; attempt < 2 && !found; attempt++) {
            nxkit::Query query = {{"term", term}, {"entity", "song"},
                                  {"limit", "1"}};
            if (attempt == 0) query.push_back({"country", "cn"});
            const nxkit::HttpResult result = client.get(kSearchUrl, query);
            if (!result.ok || result.body.empty()) continue;
            try {
                const nlohmann::json doc =
                    nlohmann::json::parse(result.body);
                if (doc.contains("results") && !doc["results"].empty()) {
                    item = doc["results"][0];
                    found = true;
                }
            } catch (...) {
            }
        }

        std::string artwork;
        if (found) {
            meta.album = item.value("collectionName", std::string());
            meta.year = yearOf(item.value("releaseDate", std::string()));
            artwork = item.value("artworkUrl100", std::string());
        }

        if (!artwork.empty()) {
            coverName = key + ".jpg";
            const std::string coverPath = directory + coverName;
            // A previous build may have cached the cover without the JSON.
            std::string existing;
            if (readFile(coverPath, existing) && !existing.empty()) {
                meta.coverPath = coverPath;
            } else {
                nxkit::HttpClient downloader;
                downloader.setHeader("User-Agent",
                                     "AnyCloud/2.2 (Nintendo Switch)");
                nxkit::HttpResult image =
                    downloader.get(largeArtwork(artwork), {}, 12000);
                if (image.ok && !image.body.empty() &&
                    writeFile(coverPath, image.body))
                    meta.coverPath = coverPath;
                else
                    coverName.clear();
            }
        }

        // A miss is cached too, so a track without a match is not queried on
        // every replay.
        writeCache(jsonPath, key, meta, coverName);

        auto& state = metaLookups();
        std::vector<std::function<void(const MusicMeta&)>> waiters;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.done[key] = meta;
            auto inFlight = state.pending.find(key);
            if (inFlight != state.pending.end()) {
                waiters = std::move(inFlight->second);
                state.pending.erase(inFlight);
            }
        }
        if (waiters.empty()) return;
        brls::sync([waiters, meta] {
            for (const auto& callback : waiters)
                if (callback) callback(meta);
        });
    });
}

void fetchLyrics(const std::string& title, const std::string& artist,
                 const std::string& album, double duration,
                 std::function<void(const std::string&)> onDone) {
    if (title.empty()) return;

    const std::string key = cacheKey(artist + "|" + title);
    const std::string directory = cacheDirectory();
    const std::string path = directory + key + ".lrc";

    // In-memory hit first: replaying a track never re-reads the lyrics file.
    {
        auto& state = lyricsLookups();
        std::lock_guard<std::mutex> lock(state.mutex);
        auto cached = state.done.find(key);
        if (cached != state.done.end()) {
            const std::string lyrics = cached->second;
            brls::sync([onDone, lyrics] {
                if (onDone) onDone(lyrics);
            });
            return;
        }
    }

    std::string cached;
    if (readFile(path, cached)) {
        if (!cached.empty()) {
            // The empty string tells the caller there is nothing to show.
            const std::string lyrics =
                cached == kLyricsMiss ? std::string() : cached;
            {
                auto& state = lyricsLookups();
                std::lock_guard<std::mutex> lock(state.mutex);
                state.done[key] = lyrics;
            }
            brls::sync([onDone, lyrics] {
                if (onDone) onDone(lyrics);
            });
            return;
        }
        // Zero-byte file written by an older build: ask again.
        remove(path.c_str());
    }

    // One network lookup per track: later callers queue behind the first.
    {
        auto& state = lyricsLookups();
        std::lock_guard<std::mutex> lock(state.mutex);
        auto inFlight = state.pending.find(key);
        if (inFlight != state.pending.end()) {
            inFlight->second.push_back(std::move(onDone));
            return;
        }
        state.pending[key].push_back(std::move(onDone));
    }

    cpr::async([key, directory, path, title, artist, album, duration] {
        nxkit::HttpClient client;
        client.setHeader("User-Agent", "AnyCloud/2.2 (Nintendo Switch)");
        client.setTimeout(7000);

        nxkit::Query query = {{"track_name", title}};
        if (!artist.empty()) query.push_back({"artist_name", artist});
        if (!album.empty()) query.push_back({"album_name", album});
        if (duration > 0)
            query.push_back(
                {"duration", std::to_string((long long)(duration + 0.5))});

        std::string lyrics;
        const nxkit::HttpResult result = client.get(kLyricsUrl, query);
        if (result.ok && !result.body.empty()) {
            try {
                const nlohmann::json doc =
                    nlohmann::json::parse(result.body);
                lyrics = doc.value("syncedLyrics", std::string());
            } catch (...) {
            }
        }

        if (lyrics.empty()) {
            // The exact lookup is strict about the artist string ("薛之谦" does
            // not match "Joker Xue 薛之谦"); the search endpoint still finds it.
            const nxkit::Query searchQuery = {
                {"q", artist.empty() ? title : artist + " " + title}};
            const nxkit::HttpResult found =
                client.get(kLyricsSearchUrl, searchQuery);
            if (found.ok && !found.body.empty()) {
                try {
                    const nlohmann::json list =
                        nlohmann::json::parse(found.body);
                    if (list.is_array()) {
                        for (const auto& item : list) {
                            const std::string synced =
                                item.value("syncedLyrics", std::string());
                            if (!synced.empty()) {
                                lyrics = synced;
                                break;
                            }
                        }
                    }
                } catch (...) {
                }
            }
        }

        // A miss is stored as a marker so replays stay offline; an empty file
        // is reserved for "written by an older build, ask again".
        writeFile(path, lyrics.empty() ? kLyricsMiss : lyrics);
        (void)key;
        (void)directory;

        auto& state = lyricsLookups();
        std::vector<std::function<void(const std::string&)>> waiters;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.done[key] = lyrics;
            auto inFlight = state.pending.find(key);
            if (inFlight != state.pending.end()) {
                waiters = std::move(inFlight->second);
                state.pending.erase(inFlight);
            }
        }
        if (waiters.empty()) return;
        brls::sync([waiters, lyrics] {
            for (const auto& callback : waiters)
                if (callback) callback(lyrics);
        });
    });
}

}  // namespace cloud
