//
// cloud: media queue ordering (natural sort, episode numbers).
//

#include "cloud/util/media_order.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <utility>

namespace cloud {

namespace {

const std::string::size_type kNpos = std::string::npos;

bool isDigit(char c) { return c >= '0' && c <= '9'; }

/// ASCII-only lower casing: the file names are UTF-8 and a locale-aware
/// tolower would rewrite bytes of multi-byte characters.
char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

std::string lowerAscii(const std::string& value) {
    std::string out = value;
    for (char& c : out) c = lowerAscii(c);
    return out;
}

bool isWordByte(char c) {
    return isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/// True when `pos` starts a new token, so "s01" inside "shows01" is not read
/// as a season marker.
bool boundaryBefore(const std::string& text, size_t pos) {
    return pos == 0 || !isWordByte(text[pos - 1]);
}

/// Drops a trailing extension; "Show.S01E02.mkv" parses like "Show.S01E02".
/// Only short, letter-bearing suffixes count, so "Show.S01E02" and
/// "Episode.02" keep their dots.
std::string stemOf(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == kNpos || dot == 0) return name;
    const std::string suffix = name.substr(dot + 1);
    if (suffix.size() < 1 || suffix.size() > 5) return name;
    bool letter = false;
    for (char c : suffix) {
        if (isDigit(c)) continue;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            letter = true;
            continue;
        }
        return name;
    }
    if (!letter) return name;
    return name.substr(0, dot);
}

/// Reads one run of digits at `pos`. Returns -1 (leaving `pos` untouched) when
/// the run is shorter than `minDigits` or longer than `maxDigits`, which keeps
/// "2160p", "1080p60" and "H264" out of the number rules.
int readDigitRun(const std::string& text, size_t& pos, size_t minDigits,
                 size_t maxDigits) {
    size_t end = pos;
    while (end < text.size() && isDigit(text[end])) end++;
    const size_t count = end - pos;
    if (count < minDigits || count > maxDigits) return -1;
    int value = 0;
    for (size_t i = pos; i < end; i++) value = value * 10 + (text[i] - '0');
    pos = end;
    return value;
}

/// Skip the separators that may sit between a keyword and its number.
void skipSeparators(const std::string& text, size_t& pos) {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '.' ||
                                 text[pos] == '_' || text[pos] == '-'))
        pos++;
}

/// Compares two digit runs by value: "02" < "10", "0013" < "14".
int compareDigitRuns(const std::string& a, size_t aBegin, size_t aEnd,
                     const std::string& b, size_t bBegin, size_t bEnd) {
    size_t ai = aBegin, bi = bBegin;
    while (ai < aEnd && a[ai] == '0') ai++;
    while (bi < bEnd && b[bi] == '0') bi++;
    const size_t aLength = aEnd - ai, bLength = bEnd - bi;
    if (aLength != bLength) return aLength < bLength ? -1 : 1;
    for (size_t i = 0; i < aLength; i++) {
        if (a[ai + i] != b[bi + i]) return a[ai + i] < b[bi + i] ? -1 : 1;
    }
    // Same value: the shorter spelling ("2" before "02") reads first.
    const size_t aTotal = aEnd - aBegin, bTotal = bEnd - bBegin;
    if (aTotal != bTotal) return aTotal < bTotal ? -1 : 1;
    return 0;
}

int naturalCompare(const std::string& a, const std::string& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (isDigit(a[i]) && isDigit(b[j])) {
            size_t aEnd = i, bEnd = j;
            while (aEnd < a.size() && isDigit(a[aEnd])) aEnd++;
            while (bEnd < b.size() && isDigit(b[bEnd])) bEnd++;
            const int cmp = compareDigitRuns(a, i, aEnd, b, j, bEnd);
            if (cmp != 0) return cmp;
            i = aEnd;
            j = bEnd;
            continue;
        }
        const char ca = lowerAscii(a[i]);
        const char cb = lowerAscii(b[j]);
        if (ca != cb) return (unsigned char)ca < (unsigned char)cb ? -1 : 1;
        i++;
        j++;
    }
    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return 0;
}

/// "s01e02" / "s01.e02" / "s01 e02".
bool matchSeasonEpisode(const std::string& text, EpisodeKey& key) {
    for (size_t i = 0; i + 2 < text.size(); i++) {
        if (text[i] != 's') continue;
        size_t p = i + 1;
        const int season = readDigitRun(text, p, 1, 2);
        if (season < 0) continue;
        skipSeparators(text, p);
        if (p >= text.size() || text[p] != 'e') continue;
        size_t q = p + 1;
        const int episode = readDigitRun(text, q, 1, 3);
        if (episode < 0) continue;
        key.season = season;
        key.episode = episode;
        key.rule = "sxxexx";
        return true;
    }
    return false;
}

/// "1x02" (and not "1920x1080", whose leading run is too long).
bool matchSeasonByX(const std::string& text, EpisodeKey& key) {
    size_t i = 0;
    while (i < text.size()) {
        if (!isDigit(text[i])) {
            i++;
            continue;
        }
        const size_t begin = i;
        while (i < text.size() && isDigit(text[i])) i++;
        // The whole run is consumed before the check, so a four digit width
        // is rejected instead of being re-read from its last two digits.
        if (i - begin > 2) continue;
        if (i >= text.size() || text[i] != 'x') continue;
        size_t p = i + 1;
        const int episode = readDigitRun(text, p, 1, 3);
        if (episode < 0) continue;
        int season = 0;
        for (size_t k = begin; k < i; k++) season = season * 10 + (text[k] - '0');
        key.season = season;
        key.episode = episode;
        key.rule = "nxnn";
        return true;
    }
    return false;
}

/// "s01" standing on its own; the episode number comes from another pattern.
int findSeasonOnly(const std::string& text) {
    for (size_t i = 0; i + 1 < text.size(); i++) {
        if (text[i] != 's' || !boundaryBefore(text, i)) continue;
        size_t p = i + 1;
        const int season = readDigitRun(text, p, 1, 2);
        if (season < 0) continue;
        // "s01e02" is the SxxExx rule; a direct "e" + digits is not a
        // season-only match.
        if (p < text.size() && text[p] == 'e') {
            size_t q = p + 1;
            if (readDigitRun(text, q, 1, 3) >= 0) continue;
        }
        return season;
    }
    return -1;
}

/// "episode 03", "session 01", "ep.02", "e03".
int findMarkedEpisode(const std::string& text) {
    static const char* const kKeywords[] = {"episode", "session", "ep", "e"};
    for (size_t i = 0; i < text.size(); i++) {
        if (!boundaryBefore(text, i)) continue;
        for (const char* keyword : kKeywords) {
            const size_t length = strlen(keyword);
            if (text.compare(i, length, keyword) != 0) continue;
            size_t p = i + length;
            skipSeparators(text, p);
            const int value = readDigitRun(text, p, 1, 3);
            if (value > 0) return value;
            // The longest keyword matched but carried no number: keep scanning.
            break;
        }
    }
    return -1;
}

/// "第 3 集" / "第3话" / "03集".
int findChineseEpisode(const std::string& text) {
    // 集 话 話 期
    static const char* const kUnits[] = {"\xE9\x9B\x86", "\xE8\xAF\x9D",
                                         "\xE8\xA9\xB1", "\xE6\x9C\x9F"};
    static const char* const kDi = "\xE7\xAC\xAC";  // 第

    auto unitAt = [&text](size_t pos) {
        for (const char* unit : kUnits)
            if (text.compare(pos, 3, unit) == 0) return true;
        return false;
    };

    size_t pos = 0;
    while ((pos = text.find(kDi, pos)) != kNpos) {
        size_t p = pos + 3;
        skipSeparators(text, p);
        const int value = readDigitRun(text, p, 1, 4);
        if (value > 0) {
            skipSeparators(text, p);
            if (unitAt(p)) return value;
        }
        pos += 3;
    }

    for (size_t i = 0; i < text.size(); i++) {
        if (!isDigit(text[i]) || (i > 0 && isDigit(text[i - 1]))) continue;
        size_t p = i;
        const int value = readDigitRun(text, p, 1, 4);
        if (value <= 0) continue;
        skipSeparators(text, p);
        if (unitAt(p)) return value;
    }
    return -1;
}

/// The stem is only a number: "03", "07".
int pureNumber(const std::string& stem) {
    if (stem.empty()) return -1;
    size_t p = 0;
    const int value = readDigitRun(stem, p, 1, 4);
    if (value < 0 || p != stem.size()) return -1;
    return value;
}

/// The stem starts with a number followed by a separator: "03 - Show".
int prefixNumber(const std::string& stem) {
    size_t p = 0;
    const int value = readDigitRun(stem, p, 1, 4);
    if (value < 0 || p >= stem.size()) return -1;
    const char next = stem[p];
    if (next != ' ' && next != '.' && next != '_' && next != '-') return -1;
    return value;
}

/// True when no two entries share a (season, episode) pair.
bool keysAreDistinct(const std::vector<EpisodeKey>& keys) {
    std::vector<std::pair<int, int>> seen;
    seen.reserve(keys.size());
    for (const auto& key : keys) {
        if (!key.valid()) return false;
        const std::pair<int, int> value{key.season, key.episode};
        if (std::find(seen.begin(), seen.end(), value) != seen.end())
            return false;
        seen.push_back(value);
    }
    return !keys.empty();
}

std::vector<EpisodeKey> parseEpisodeKeys(const std::vector<DriveFile>& playlist) {
    std::vector<EpisodeKey> keys;
    keys.reserve(playlist.size());
    for (const auto& entry : playlist)
        keys.push_back(parseEpisodeKey(entry.name));
    return keys;
}

}  // namespace

EpisodeKey parseEpisodeKey(const std::string& name) {
    EpisodeKey key;
    const std::string stem = stemOf(name);
    const std::string lower = lowerAscii(stem);

    if (matchSeasonEpisode(lower, key)) return key;
    if (matchSeasonByX(lower, key)) return key;

    // The remaining patterns can each supply only one half, so season and
    // episode are looked up separately ("Show S01 第3集").
    const int season = findSeasonOnly(lower);
    std::string rule;
    int episode = findMarkedEpisode(lower);
    if (episode > 0) {
        rule = "marker";
    } else {
        episode = findChineseEpisode(lower);
        if (episode > 0) {
            rule = "chinese";
        } else {
            episode = pureNumber(stem);
            if (episode > 0) {
                rule = "number";
            } else {
                episode = prefixNumber(stem);
                if (episode > 0) rule = "prefix";
            }
        }
    }
    if (episode <= 0) return key;

    key.season = season > 0 ? season : 0;
    key.episode = episode;
    key.rule = key.season > 0 ? "season+" + rule : rule;
    return key;
}

bool naturalLess(const std::string& a, const std::string& b) {
    return naturalCompare(a, b) < 0;
}

bool playlistHasEpisodes(const std::vector<DriveFile>& playlist) {
    if (playlist.size() < 2) return false;
    return keysAreDistinct(parseEpisodeKeys(playlist));
}

PlaylistOrder orderPlaylist(std::vector<DriveFile>& playlist,
                            const std::string& currentId) {
    PlaylistOrder result;
    if (playlist.empty()) return result;

    // The entry being opened has to be found again after the order changed.
    const std::string id = currentId.empty() ? playlist.front().id : currentId;
    const std::vector<EpisodeKey> keys = parseEpisodeKeys(playlist);
    const bool episodes = keysAreDistinct(keys);

    if (episodes) {
        std::vector<size_t> order(playlist.size());
        std::iota(order.begin(), order.end(), (size_t)0);
        std::stable_sort(order.begin(), order.end(),
                         [&keys, &playlist](size_t a, size_t b) {
                             const EpisodeKey& ka = keys[a];
                             const EpisodeKey& kb = keys[b];
                             if (ka.season != kb.season)
                                 return ka.season < kb.season;
                             if (ka.episode != kb.episode)
                                 return ka.episode < kb.episode;
                             return naturalCompare(playlist[a].name,
                                                   playlist[b].name) < 0;
                         });
        std::vector<DriveFile> sorted;
        sorted.reserve(playlist.size());
        for (size_t index : order) sorted.push_back(playlist[index]);
        playlist = std::move(sorted);
    } else {
        std::stable_sort(playlist.begin(), playlist.end(),
                         [](const DriveFile& a, const DriveFile& b) {
                             return naturalCompare(a.name, b.name) < 0;
                         });
    }

    if (!id.empty()) {
        for (size_t i = 0; i < playlist.size(); i++) {
            if (playlist[i].id == id) {
                result.index = i;
                break;
            }
        }
    }
    result.episodes = episodes;
    return result;
}

void logPlaylistOrder(const std::string& context,
                      const std::vector<DriveFile>& playlist, bool episodes) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/player_order.log", "a");
#else
    FILE* file = fopen("/tmp/player_order.log", "a");
#endif
    if (!file) return;
    fprintf(file, "--- %s n=%zu order=%s\n", context.c_str(), playlist.size(),
            episodes ? "episode" : "natural");
    for (const auto& entry : playlist) {
        const EpisodeKey key = parseEpisodeKey(entry.name);
        if (key.valid())
            fprintf(file, "%s -> S%d E%d (%s)\n", entry.name.c_str(),
                    key.season, key.episode, key.rule.c_str());
        else
            fprintf(file, "%s -> none\n", entry.name.c_str());
    }
    fclose(file);
}

}  // namespace cloud
