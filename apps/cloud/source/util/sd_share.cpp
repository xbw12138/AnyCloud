//
// cloud: LAN http share of the SD card + "push to Switch" playback endpoint.
//

#include "cloud/util/sd_share.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>
#include <borealis/core/virtual_pad.hpp>
#include <cpr/async.h>

#include "cloud/drive/music_session.hpp"
#include "cloud/pages/player_page.hpp"
#include "cloud/pages/profile_page.hpp"
#include "cloud/util/iptv_source.hpp"
#include "cloud/util/live_lines.hpp"
#include "cloud/util/trace_log.hpp"
#include "nxkit/config.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace cloud {

namespace {

constexpr int kFirstPort = 18080;
constexpr int kPortTries = 10;
constexpr size_t kChunkSize = 256 * 1024;
constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxBodyBytes = 16 * 1024;
constexpr size_t kWorkerCount = 4;
constexpr size_t kMaxQueued = 8;
constexpr size_t kThreadStackBytes = 512 * 1024;
constexpr int kClientTimeoutSeconds = 20;

bool spawnThread(void* (*entry)(void*), void* arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    pthread_attr_setstacksize(&attr, kThreadStackBytes);
    pthread_t thread;
    const int rc = pthread_create(&thread, &attr, entry, arg);
    pthread_attr_destroy(&attr);
    return rc == 0;
}

std::string toLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return value;
}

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

std::string urlDecode(const std::string& text, bool plusAsSpace) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '%' && i + 2 < text.size() &&
            std::isxdigit((unsigned char)text[i + 1]) != 0 &&
            std::isxdigit((unsigned char)text[i + 2]) != 0) {
            const char hex[3] = {text[i + 1], text[i + 2], 0};
            out += (char)strtol(hex, nullptr, 16);
            i += 2;
        } else if (c == '+' && plusAsSpace) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out;
}

std::string urlEncode(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0x0F];
        }
    }
    return out;
}

std::string htmlEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out += c; break;
        }
    }
    return out;
}

std::string queryParam(const std::string& query, const char* name) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t end = query.find('&', pos);
        std::string pair = query.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        size_t equal = pair.find('=');
        if (equal != std::string::npos && pair.substr(0, equal) == name)
            return urlDecode(pair.substr(equal + 1), false);
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return std::string();
}

std::string formValue(const std::string& body, const char* name) {
    size_t pos = 0;
    while (pos < body.size()) {
        size_t end = body.find('&', pos);
        std::string pair = body.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        size_t equal = pair.find('=');
        if (equal != std::string::npos && pair.substr(0, equal) == name)
            return urlDecode(pair.substr(equal + 1), true);
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return std::string();
}

bool sendAll(int fd, const void* data, size_t length) {
    const char* cursor = static_cast<const char*>(data);
    while (length > 0) {
        const int sent = (int)::send(fd, cursor, length, 0);
        if (sent <= 0) return false;
        cursor += sent;
        length -= (size_t)sent;
    }
    return true;
}

bool sendText(int fd, const std::string& text) {
    return sendAll(fd, text.data(), text.size());
}

void replyError(int fd, int status, const std::string& message) {
    const char* reason = "Error";
    switch (status) {
        case 400: reason = "Bad Request"; break;
        case 401: reason = "Unauthorized"; break;
        case 403: reason = "Forbidden"; break;
        case 404: reason = "Not Found"; break;
        case 405: reason = "Method Not Allowed"; break;
        case 416: reason = "Range Not Satisfiable"; break;
        case 500: reason = "Internal Server Error"; break;
        case 501: reason = "Not Implemented"; break;
        case 503: reason = "Service Unavailable"; break;
        default: break;
    }
    const std::string body = message + "\n";
    sendText(fd, "HTTP/1.1 " + std::to_string(status) + " " + reason +
                     "\r\nContent-Type: text/plain; charset=utf-8\r\n"
                     "Content-Length: " +
                     std::to_string(body.size()) +
                     "\r\nConnection: close\r\n\r\n" + body);
}

void replyHtml(int fd, int status, const std::string& html) {
    sendText(fd, "HTTP/1.1 " + std::to_string(status) + " OK\r\n"
                 "Content-Type: text/html; charset=utf-8\r\n"
                 "Cache-Control: no-store\r\n"
                 "Content-Length: " +
                     std::to_string(html.size()) +
                     "\r\nConnection: close\r\n\r\n" + html);
}

struct Request {
    std::string method;
    std::string path;
    std::string query;
    std::string range;
    std::string pinHeader;
    std::string body;
    size_t contentLength = 0;
};

bool readRequest(int fd, Request& request) {
    std::string data;
    char chunk[2048];
    size_t headEnd = std::string::npos;
    while (headEnd == std::string::npos) {
        if (data.size() > kMaxHeaderBytes) return false;
        const int count = (int)::recv(fd, chunk, sizeof(chunk), 0);
        if (count <= 0) return false;
        data.append(chunk, (size_t)count);
        headEnd = data.find("\r\n\r\n");
    }

    const std::string head = data.substr(0, headEnd);
    const size_t lineEnd = head.find("\r\n");
    const std::string line = head.substr(0, lineEnd);
    const size_t first = line.find(' ');
    const size_t second =
        first == std::string::npos ? std::string::npos : line.find(' ', first + 1);
    if (first == std::string::npos || second == std::string::npos) return false;

    request.method = line.substr(0, first);
    const std::string target = line.substr(first + 1, second - first - 1);
    const size_t queryStart = target.find('?');
    request.path = queryStart == std::string::npos
                       ? target
                       : target.substr(0, queryStart);
    if (queryStart != std::string::npos)
        request.query = target.substr(queryStart + 1);

    size_t contentLength = 0;
    size_t cursor = lineEnd;
    while (cursor != std::string::npos) {
        const size_t start = cursor + 2;
        cursor = head.find("\r\n", start);
        const std::string header = head.substr(
            start, cursor == std::string::npos ? std::string::npos
                                               : cursor - start);
        const size_t colon = header.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = toLower(trim(header.substr(0, colon)));
        const std::string value = trim(header.substr(colon + 1));
        if (name == "range") request.range = value;
        else if (name == "x-pin") request.pinHeader = value;
        else if (name == "content-length")
            contentLength = (size_t)strtoul(value.c_str(), nullptr, 10);
    }

    request.contentLength = contentLength;
    if (contentLength > 0) {
        request.body = data.substr(headEnd + 4);
        if (request.body.size() > contentLength)
            request.body.resize(contentLength);
        // A push form is tiny; an upload is not, and its body is streamed
        // straight to the card by the handler, so keep whatever arrived with
        // the headers and leave the rest on the socket.
        if (contentLength <= kMaxBodyBytes) {
            while (request.body.size() < contentLength) {
                const int count = (int)::recv(fd, chunk, sizeof(chunk), 0);
                if (count <= 0) break;
                request.body.append(chunk, (size_t)count);
            }
            if (request.body.size() > contentLength)
                request.body.resize(contentLength);
        }
    }
    return true;
}

bool parseRange(const std::string& header, uint64_t size, uint64_t& start,
                uint64_t& end) {
    if (header.compare(0, 6, "bytes=") != 0) return false;
    std::string spec = header.substr(6);
    const size_t comma = spec.find(',');
    if (comma != std::string::npos) spec = spec.substr(0, comma);
    const size_t dash = spec.find('-');
    if (dash == std::string::npos) return false;
    std::string first = spec.substr(0, dash);
    std::string second = spec.substr(dash + 1);
    auto dropSpaces = [](std::string& text) {
        text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) {
                       return std::isspace(c) != 0;
                   }),
                   text.end());
    };
    dropSpaces(first);
    dropSpaces(second);

    if (first.empty()) {
        uint64_t count = strtoull(second.c_str(), nullptr, 10);
        if (count == 0 || size == 0) return false;
        if (count > size) count = size;
        start = size - count;
        end = size - 1;
        return true;
    }
    start = strtoull(first.c_str(), nullptr, 10);
    end = second.empty() ? size - 1 : strtoull(second.c_str(), nullptr, 10);
    if (size == 0 || start >= size) return false;
    if (end >= size) end = size - 1;
    return start <= end;
}

std::string mimeType(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "application/octet-stream";
    const std::string ext = toLower(name.substr(dot + 1));
    if (ext == "mp4" || ext == "m4v") return "video/mp4";
    if (ext == "mkv") return "video/x-matroska";
    if (ext == "webm") return "video/webm";
    if (ext == "avi") return "video/x-msvideo";
    if (ext == "mov") return "video/quicktime";
    if (ext == "ts") return "video/mp2t";
    if (ext == "mp3") return "audio/mpeg";
    if (ext == "flac") return "audio/flac";
    if (ext == "m4a" || ext == "aac") return "audio/mp4";
    if (ext == "ogg" || ext == "opus") return "audio/ogg";
    if (ext == "wav") return "audio/wav";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "png") return "image/png";
    if (ext == "gif") return "image/gif";
    if (ext == "webp") return "image/webp";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "pdf") return "application/pdf";
    if (ext == "txt" || ext == "log") return "text/plain; charset=utf-8";
    if (ext == "json") return "application/json";
    if (ext == "zip") return "application/zip";
    return "application/octet-stream";
}

std::string formatSize(uint64_t bytes) {
    char buf[48];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.1f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.1f MB",
                 (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(buf, sizeof(buf), "%.0f KB", (double)bytes / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    return buf;
}

std::string shareRoot() {
#ifdef __SWITCH__
    return "sdmc:/";
#else
    return "/";
#endif
}

/// Turns "/switch/foo" into the relative "switch/foo". ".." is rejected so a
/// crafted link cannot climb out of the card root.
bool sanitizeRelative(const std::string& raw, std::string& relative) {
    std::string path = raw;
    if (path.rfind("sdmc:/", 0) == 0) path = path.substr(5);
    else if (path.rfind("sdmc:", 0) == 0) path = path.substr(5);

    relative.clear();
    size_t start = 0;
    while (start <= path.size()) {
        const size_t end = path.find('/', start);
        std::string part = path.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (part == "..") return false;
        if (!part.empty() && part != ".") {
            if (!relative.empty()) relative += '/';
            relative += part;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

bool isDirectory(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool isRegularFile(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

uint64_t fileSize(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return 0;
    return (uint64_t)st.st_size;
}

/// Uploaded name: basename only, no control characters, bounded length.
bool sanitizeFileName(const std::string& raw, std::string& name) {
    std::string text = raw;
    const size_t slash = text.find_last_of("/\\");
    if (slash != std::string::npos) text = text.substr(slash + 1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '.'))
        text.pop_back();
    if (text.empty() || text == "." || text == "..") return false;
    for (char c : text)
        if ((unsigned char)c < 0x20 || c == 0x7F) return false;
    if (text.size() > 180) text.resize(180);
    name = text;
    return true;
}

/// "movie.mp4" -> "movie-1.mp4" until the path is free, so an upload never
/// silently replaces a file that is already on the card.
std::string uniquePath(const std::string& path) {
    if (access(path.c_str(), F_OK) != 0) return path;
    const size_t slash = path.find_last_of('/');
    const std::string directory =
        slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
    const std::string base =
        slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    const std::string stem = dot == std::string::npos ? base : base.substr(0, dot);
    const std::string extension =
        dot == std::string::npos ? std::string() : base.substr(dot);
    for (int i = 1; i < 10000; i++) {
        const std::string candidate =
            directory + stem + "-" + std::to_string(i) + extension;
        if (access(candidate.c_str(), F_OK) != 0) return candidate;
    }
    return path;
}

std::string pinSuffix() {
    const std::string pin = SdShare::pin();
    return pin.empty() ? std::string() : "&pin=" + urlEncode(pin);
}

/// "/remote" -> "/remote?pin=1234", "/browse?p=/" -> "/browse?p=/&pin=1234".
std::string withPin(const std::string& url) {
    const std::string pin = SdShare::pin();
    if (pin.empty()) return url;
    return url + (url.find('?') == std::string::npos ? "?pin=" : "&pin=") +
           urlEncode(pin);
}

bool isImageName(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = toLower(name.substr(dot + 1));
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "webp" ||
           ext == "gif" || ext == "bmp";
}

bool isAudioName(const std::string& name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = toLower(name.substr(dot + 1));
    return ext == "mp3" || ext == "flac" || ext == "m4a" || ext == "aac" ||
           ext == "ogg" || ext == "opus" || ext == "wav" || ext == "ape";
}

/// What a browse row shows in its leading badge.
enum class EntryKind { Folder, Video, Audio, Image, Other };

EntryKind entryKind(const std::string& name, bool dir) {
    if (dir) return EntryKind::Folder;
    if (isImageName(name)) return EntryKind::Image;
    if (isAudioName(name)) return EntryKind::Audio;
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return EntryKind::Other;
    const std::string ext = toLower(name.substr(dot + 1));
    if (ext == "mp4" || ext == "m4v" || ext == "mkv" || ext == "webm" ||
        ext == "avi" || ext == "mov" || ext == "ts" || ext == "flv")
        return EntryKind::Video;
    return EntryKind::Other;
}

const char* kIconFolder =
    R"(<svg viewBox='0 0 24 24'><path d='M3 7a2 2 0 0 1 2-2h3.6l2 2H19a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z'/></svg>)";
const char* kIconVideo =
    R"(<svg viewBox='0 0 24 24'><rect x='3' y='5' width='18' height='14' rx='2.5'/><path d='M10 9.2l4.8 2.8L10 14.8z'/></svg>)";
const char* kIconAudio =
    R"(<svg viewBox='0 0 24 24'><circle cx='7.5' cy='17' r='2.5'/><circle cx='18' cy='15' r='2.5'/><path d='M10 17V6.5l10.5-2V15'/></svg>)";
const char* kIconImage =
    R"(<svg viewBox='0 0 24 24'><rect x='3' y='4.5' width='18' height='15' rx='2.5'/><circle cx='8.5' cy='9.5' r='1.6'/><path d='M20.5 16l-4.6-4.6L10 17.2l-2.8-2.8L4 18'/></svg>)";
const char* kIconFile =
    R"(<svg viewBox='0 0 24 24'><path d='M6.5 3.5h7l5 5v12h-12z'/><path d='M13.5 3.5v5h5'/></svg>)";
const char* kIconDownload =
    R"(<svg viewBox='0 0 24 24'><path d='M12 4v10.5'/><path d='M7.5 11l4.5 4.5 4.5-4.5'/><path d='M5 19.5h14'/></svg>)";
const char* kIconPlus =
    R"(<svg viewBox='0 0 24 24'><path d='M12 5.5v13'/><path d='M5.5 12h13'/></svg>)";
const char* kIconBack =
    R"(<svg viewBox='0 0 24 24'><path d='M14.5 6l-6 6 6 6'/></svg>)";

const char* entryBadgeClass(EntryKind kind) {
    switch (kind) {
        case EntryKind::Folder: return "dir";
        case EntryKind::Video: return "video";
        case EntryKind::Audio: return "audio";
        case EntryKind::Image: return "image";
        default: return "";
    }
}

const char* entryIcon(EntryKind kind) {
    switch (kind) {
        case EntryKind::Folder: return kIconFolder;
        case EntryKind::Video: return kIconVideo;
        case EntryKind::Audio: return kIconAudio;
        case EntryKind::Image: return kIconImage;
        default: return kIconFile;
    }
}

/// Design system shared by every page of the share: dark app shell, 8px
/// spacing, 16px cards, 44px touch targets. Everything is inline, the share
/// does not serve any static asset.
const char* kPageCss = R"CSS(
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;padding:0;background:#0b0d11}
body{color:#eef1f6;font:16px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,"Helvetica Neue",Arial,sans-serif;min-height:100vh;padding-bottom:calc(72px + env(safe-area-inset-bottom));-webkit-font-smoothing:antialiased}
a{color:#8f83ff;text-decoration:none}
h1,h2,h3,p{margin:0}
svg{display:block}
.top{position:sticky;top:0;z-index:30;display:flex;align-items:center;gap:8px;padding:calc(10px + env(safe-area-inset-top)) 16px 10px;background:rgba(11,13,17,.92);backdrop-filter:blur(14px);-webkit-backdrop-filter:blur(14px);border-bottom:1px solid #262d3a}
.top h1{flex:1;min-width:0;font-size:17px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.chip{flex:none;font-size:11px;line-height:1;color:#98a2b3;background:#1c212c;border:1px solid #262d3a;border-radius:999px;padding:6px 10px;white-space:nowrap}
main{padding:16px;max-width:920px;margin:0 auto}
.card{background:#151922;border:1px solid #262d3a;border-radius:16px}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;min-height:44px;padding:0 18px;border:1px solid #262d3a;background:#1c212c;color:#eef1f6;border-radius:14px;font:600 15px/1 inherit;cursor:pointer}
.btn:active{background:#232a38}
.btn.primary{background:#8f83ff;border-color:#8f83ff;color:#141033}
.tabs{position:fixed;left:0;right:0;bottom:0;z-index:40;display:flex;background:rgba(11,13,17,.94);backdrop-filter:blur(14px);-webkit-backdrop-filter:blur(14px);border-top:1px solid #262d3a;padding-bottom:env(safe-area-inset-bottom)}
.tab{flex:1;min-width:0;min-height:56px;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:4px;padding:0 2px;font-size:11px;line-height:1;color:#98a2b3;white-space:nowrap}
.tab svg{flex:none;width:22px;height:22px;stroke:currentColor;fill:none;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round}
.tab.on{color:#8f83ff}
.toast{position:fixed;left:50%;bottom:calc(88px + env(safe-area-inset-bottom));z-index:60;transform:translate(-50%,12px);max-width:86vw;padding:11px 18px;border-radius:14px;background:#1c212c;border:1px solid #262d3a;color:#eef1f6;font-size:14px;opacity:0;pointer-events:none;transition:opacity .18s ease,transform .18s ease}
.toast.show{opacity:1;transform:translate(-50%,0)}
.toast.bad{background:#2a1618;border-color:#7f1d1d}
.crumbs{display:flex;align-items:center;gap:4px;overflow-x:auto;white-space:nowrap;padding:0 2px 12px;font-size:13px;color:#98a2b3;scrollbar-width:none}
.crumbs::-webkit-scrollbar{display:none}
.crumbs a{color:#98a2b3;padding:6px 4px}
.crumbs a.cur{color:#eef1f6;font-weight:600}
.crumbs i{font-style:normal;color:#3b4557}
.list{overflow:hidden}
.row{display:flex;align-items:center;gap:12px;min-height:52px;padding:8px 12px;border-bottom:1px solid #1f2530;color:#eef1f6;background:#151922}
.row:last-child{border-bottom:0}
.row:active{background:#1c212c}
.row .main{display:flex;align-items:center;gap:12px;flex:1;min-width:0;color:inherit}
.badge{flex:none;width:40px;height:40px;border-radius:12px;display:flex;align-items:center;justify-content:center;background:#1c212c;color:#98a2b3}
.badge svg{width:22px;height:22px;stroke:currentColor;fill:none;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round}
.badge.dir{background:rgba(143,131,255,.16);color:#8f83ff}
.badge.video{background:rgba(96,165,250,.14);color:#60a5fa}
.badge.audio{background:rgba(192,132,252,.14);color:#c084fc}
.badge.image{background:rgba(251,191,36,.14);color:#fbbf24}
.nm{display:block;font-size:15px;font-weight:500;line-height:1.35;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.sub{display:block;font-size:12px;color:#98a2b3;margin-top:2px}
.dl{flex:none;width:44px;height:44px;display:flex;align-items:center;justify-content:center;border-radius:12px;color:#98a2b3}
.dl:active{background:#232a38;color:#8f83ff}
.dl svg{width:20px;height:20px;stroke:currentColor;fill:none;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round}
.chev{color:#3b4557;font-size:20px;padding-right:6px}
.empty{padding:32px 16px;text-align:center;color:#98a2b3;font-size:14px;grid-column:1/-1}
.fab{position:fixed;right:18px;bottom:calc(86px + env(safe-area-inset-bottom));z-index:35;width:56px;height:56px;border:0;border-radius:18px;background:#8f83ff;color:#141033;display:flex;align-items:center;justify-content:center;box-shadow:0 12px 26px rgba(0,0,0,.5)}
.fab svg{width:26px;height:26px;stroke:currentColor;fill:none;stroke-width:2;stroke-linecap:round}
.fab:active{transform:scale(.95)}
.upl{display:none;margin-top:12px;padding:12px 14px}
.upl.show{display:block}
.upl .bar{height:6px;border-radius:999px;background:#1c212c;overflow:hidden;margin:8px 0 6px}
.upl .bar i{display:block;height:100%;width:0;background:#8f83ff;transition:width .15s linear}
.upl .txt{font-size:12px;color:#98a2b3;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.prog{height:5px;border-radius:999px;background:#1c212c;overflow:hidden}
.prog i{display:block;height:100%;width:0;background:#8f83ff;transition:width .3s ease}
.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(130px,1fr));gap:12px}
.tile{display:block;width:100%;padding:0;border:1px solid #262d3a;border-radius:16px;background:#151922;color:inherit;overflow:hidden;text-align:left;font:inherit;cursor:pointer}
.tile img{display:block;width:100%;aspect-ratio:1/1;object-fit:cover;background:#0b0d11}
.tile span{display:block;padding:8px 10px;font-size:12px;color:#c7cdd8;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tile.dir{display:flex;align-items:center;gap:10px;padding:14px 12px;min-height:68px}
.tbadge{flex:none;width:36px;height:36px;border-radius:11px;display:flex;align-items:center;justify-content:center;background:rgba(143,131,255,.16);color:#8f83ff}
.tbadge svg{width:20px;height:20px;stroke:currentColor;fill:none;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round}
.tname{font-size:14px;font-weight:500;color:#eef1f6;word-break:break-all}
.viewer{position:fixed;inset:0;z-index:70;display:none;flex-direction:column;background:rgba(6,8,11,.97);padding:calc(10px + env(safe-area-inset-top)) 12px calc(12px + env(safe-area-inset-bottom))}
.viewer.show{display:flex}
.vbar{display:flex;align-items:center;gap:8px;padding:0 2px 10px}
.vname{flex:1;min-width:0;font-size:13px;color:#c7cdd8;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.vstage{flex:1;min-height:0;position:relative;display:flex;align-items:center;justify-content:center}
.vstage img{max-width:100%;max-height:100%;object-fit:contain;border-radius:14px}
.vnav{position:absolute;top:50%;transform:translateY(-50%);width:44px;height:68px;padding:0;border:0;border-radius:14px;background:rgba(28,33,44,.85);color:#eef1f6;font-size:22px;line-height:1}
#vprev{left:0}#vnext{right:0}
.vcount{text-align:center;font-size:12px;color:#98a2b3;padding-top:10px}
body.locked{display:flex;flex-direction:column;height:100vh;height:100dvh;overflow:hidden;padding-bottom:0}
body.locked main{flex:1;min-height:0;width:100%;padding:10px 12px calc(66px + env(safe-area-inset-bottom));max-width:560px;display:flex;flex-direction:column;gap:8px;overflow-y:auto;-webkit-overflow-scrolling:touch}
.status{flex:none;padding:12px 14px;display:flex;flex-direction:column;gap:7px}
.status .ttl{font-size:14px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.line{display:flex;align-items:center;justify-content:space-between;gap:8px;font-size:11px;color:#98a2b3;font-variant-numeric:tabular-nums}
.line b{color:#eef1f6;font-weight:600}
.padwrap{flex:none;display:flex;flex-direction:column;gap:10px}
.shoulders{display:flex;gap:8px}
.key{flex:1;min-height:44px;display:flex;align-items:center;justify-content:center;border:1px solid #262d3a;border-radius:14px;background:#1c212c;color:#eef1f6;font-size:15px;font-weight:600;line-height:1;user-select:none;-webkit-user-select:none;touch-action:none;cursor:pointer}
.key:active,.key.hit{background:#2b3342;border-color:#3b4557}
.key.a{background:#8f83ff;border-color:#8f83ff;color:#141033}
.key.a:active,.key.a.hit{background:#1eae54;border-color:#1eae54}
.keys{display:flex;justify-content:center;align-items:center;gap:14px;padding:2px 0}
.dpad,.face{position:relative;width:156px;height:156px;flex:none}
.dpad .key,.face .key{position:absolute;width:48px;height:48px;min-height:0;padding:0;font-size:17px;border-radius:14px}
.dpad .up{left:54px;top:0}
.dpad .left{left:0;top:54px}
.dpad .right{left:108px;top:54px}
.dpad .down{left:54px;top:108px}
.hub{position:absolute;left:54px;top:54px;width:48px;height:48px;display:flex;align-items:center;justify-content:center;color:#3b4557;font-size:10px}
.face .key{border-radius:50%;font-size:18px}
.face .x{left:54px;top:0}
.face .y{left:0;top:54px}
.face .a{left:108px;top:54px}
.face .b{left:54px;top:108px}
.quick{display:grid;grid-template-columns:repeat(5,1fr);gap:8px;flex:none}
.quick .key{font-size:12px;padding:0 2px}
.help{position:relative;flex:none}
.help summary{list-style:none;min-height:44px;display:flex;align-items:center;justify-content:space-between;padding:0 14px;border:1px solid #262d3a;border-radius:14px;background:#151922;color:#98a2b3;font-size:13px;cursor:pointer}
.help summary::-webkit-details-marker{display:none}
.help[open] summary{border-color:#8f83ff;color:#eef1f6}
.help .hbody{position:absolute;left:0;right:0;bottom:calc(100% + 8px);z-index:50;max-height:46vh;overflow:auto;padding:12px 14px;border:1px solid #262d3a;border-radius:14px;background:#151922;font-size:13px;color:#c7cdd8;box-shadow:0 12px 30px rgba(0,0,0,.55)}
.help dl{display:grid;grid-template-columns:auto 1fr;gap:7px 14px;margin:0}
.help dt{color:#eef1f6;font-weight:600;white-space:nowrap}
.help dd{margin:0;color:#98a2b3}
.field{display:flex;flex-direction:column;gap:6px;margin-bottom:16px}
.field label{font-size:13px;color:#98a2b3}
.field input,.field textarea{width:100%;padding:12px 14px;border:1px solid #262d3a;border-radius:14px;background:#151922;color:#eef1f6;font:15px/1.4 inherit;min-height:48px;outline:none}
.field textarea{min-height:96px;resize:vertical}
.field input:focus,.field textarea:focus{border-color:#8f83ff}
.field .hint{font-size:12px;color:#6b7484}
.tvhead{padding:14px;display:flex;flex-direction:column;gap:10px;margin-bottom:12px}
.tvhost{font-size:13px;color:#98a2b3;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tvnow{display:flex;align-items:baseline;gap:8px;min-width:0}
.tvnow .k{flex:none;font-size:11px;font-weight:600;letter-spacing:.06em;color:#98a2b3}
.tvnow b{min-width:0;font-size:16px;font-weight:700;color:#8f83ff;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.tvacts{display:flex;gap:8px}
.tvacts form{margin:0}
.tvcost{display:inline-flex;align-items:center;justify-content:center;min-height:34px;padding:0 14px;border:1px solid #262d3a;border-radius:10px;background:#1c212c;color:#c7cdd8;font:500 13px/1 inherit;cursor:pointer}
.tvcost:active{background:#232a38}
.tvstep{display:flex;gap:8px}
.tvstep .btn{flex:1;min-width:0;height:44px;padding:0 10px;font-size:15px}
.badbar{padding:12px 14px;border-color:#7f1d1d;background:#2a1618;color:#fecaca;font-size:13px;margin-bottom:12px}
.tvgroup{margin:16px 2px 8px;font-size:13px;font-weight:600;color:#98a2b3}
.tvrow{display:flex;flex-direction:column;align-items:stretch;gap:8px;padding:10px 12px;border-bottom:1px solid #1f2530;background:#151922}
.tvrow:last-child{border-bottom:0}
.tvrow.on{box-shadow:inset 0 0 0 1px #8f83ff;background:rgba(34,197,94,.08)}
.tvname{display:block;width:100%;min-width:0;padding:0;border:0;background:transparent;color:#eef1f6;font:600 16px/1.35 inherit;text-align:left;cursor:pointer;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.tvrow.on .tvname{color:#8f83ff}
.lines{display:flex;flex-wrap:wrap;gap:6px}
.lines .btn{min-height:38px;padding:0 14px;border-radius:10px;font-size:13px}
.chrow{display:grid;grid-template-columns:1fr 1fr;gap:8px;flex:none}
.chrow .key{min-height:38px;font-size:13px}
.pushcard{padding:16px}
.pushcard .btn{width:100%}
body.pin{display:flex;align-items:center;justify-content:center;min-height:100vh;min-height:100dvh;padding:24px}
.pinbox{width:100%;max-width:340px;padding:26px 22px;text-align:center}
.pinbox h1{font-size:19px;margin-bottom:6px}
.pinbox p{font-size:13px;color:#98a2b3;margin-bottom:20px}
.pinbox input{width:100%;padding:14px;border:1px solid #262d3a;border-radius:14px;background:#0b0d11;color:#eef1f6;font:600 24px/1 inherit;letter-spacing:12px;text-align:center;min-height:58px;outline:none}
.pinbox input:focus{border-color:#8f83ff}
.pinbox .btn{width:100%;margin-top:14px;min-height:48px}
@media (max-width:360px){.keys{gap:8px}.quick .key{font-size:11px}}
)CSS";

const char* kIconTabFiles = kIconFolder;
const char* kIconTabPhotos = kIconImage;
const char* kIconTabTv =
    R"(<svg viewBox='0 0 24 24'><rect x='3' y='6' width='18' height='12.5' rx='2.5'/><path d='M8.5 3.5L12 6l3.5-2.5'/><path d='M9.8 10.2l4.4 2-4.4 2z'/></svg>)";
const char* kIconTabRemote =
    R"(<svg viewBox='0 0 24 24'><path d='M7.5 7h9A4.5 4.5 0 0 1 21 11.5c0 3.6-1.9 6-4.2 6-1.3 0-2-.7-2.8-1.5h-4c-.8.8-1.5 1.5-2.8 1.5C4.9 17.5 3 15.1 3 11.5A4.5 4.5 0 0 1 7.5 7z'/><path d='M8 10.5v3'/><path d='M6.5 12h3'/><path d='M16.5 10.2v1.6'/></svg>)";
const char* kIconTabPush =
    R"(<svg viewBox='0 0 24 24'><path d='M12 16V4'/><path d='M7.5 8.5L12 4l4.5 4.5'/><path d='M5 15v3.5A1.5 1.5 0 0 0 6.5 20h11a1.5 1.5 0 0 0 1.5-1.5V15'/></svg>)";

std::string pinChip() {
    const std::string pin = SdShare::pin();
    return pin.empty() ? std::string("<span class=\"chip\">无 PIN</span>")
                       : std::string("<span class=\"chip\">PIN 已开启</span>");
}

std::string tabBar(const std::string& active) {
    struct Tab {
        const char* id;
        const char* label;
        const char* icon;
        std::string href;
    };
    const Tab tabs[] = {
        {"files", "文件", kIconTabFiles,
         "/browse?p=" + urlEncode("/") + pinSuffix()},
        {"photos", "相册", kIconTabPhotos,
         "/photos?p=" + urlEncode("/") + pinSuffix()},
        {"tv", "电视", kIconTabTv, withPin("/tv")},
        {"remote", "遥控", kIconTabRemote, withPin("/remote")},
        {"push", "推送", kIconTabPush, withPin("/push")},
    };

    std::string html = "<nav class=\"tabs\">";
    for (const Tab& tab : tabs) {
        const bool on = active == tab.id;
        html += "<a class=\"tab";
        if (on) html += " on";
        html += "\" href=\"" + tab.href + "\"";
        if (on) html += " aria-current=\"page\"";
        html += ">" + std::string(tab.icon) + "<span>" + tab.label + "</span></a>";
    }
    html += "</nav>";
    return html;
}

/// Wraps a page body into the shared app shell: sticky title bar with the PIN
/// state, the page itself and the fixed bottom tab bar.
std::string shellHtml(const std::string& title, const std::string& active,
                      const std::string& body, const std::string& bodyClass = std::string()) {
    std::string html;
    html.reserve(body.size() + 8192);
    html += "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">";
    html += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,"
            "viewport-fit=cover\">";
    html += "<meta name=\"theme-color\" content=\"#0b0d11\">";
    html += "<meta name=\"apple-mobile-web-app-capable\" content=\"yes\">";
    html += "<meta name=\"apple-mobile-web-app-status-bar-style\" "
            "content=\"black-translucent\">";
    html += "<title>" + htmlEscape(title) + " · AnyCloud</title><style>";
    html += kPageCss;
    html += "</style></head><body";
    if (!bodyClass.empty()) html += " class=\"" + bodyClass + "\"";
    html += "><header class=\"top\"><h1>" + htmlEscape(title) + "</h1>";
    html += pinChip();
    html += "</header>";
    // The PIN globals are declared before the page markup so the inline page
    // scripts (which run while parsing) can already use them.
    html += "<input type=\"hidden\" id=\"jspin\" value=\"" +
            htmlEscape(SdShare::pin()) + "\"><div class=\"toast\" id=\"toast\"></div>";
    html += "<script>var PIN=document.getElementById('jspin').value;";
    html += "var Q=PIN?('?pin='+encodeURIComponent(PIN)):'';";
    html += "function toast(m,bad){var t=document.getElementById('toast');";
    html += "t.textContent=m;t.className='toast show'+(bad?' bad':'');";
    html += "clearTimeout(t.h);t.h=setTimeout(function(){t.className='toast';},2200);}";
    html += "</script>";
    html += "<main>" + body + "</main>";
    html += tabBar(active);
    html += "</body></html>";
    return html;
}

/// Path segments as clickable crumbs, the last one highlighted.
std::string breadcrumbHtml(const std::string& relative, const char* page) {
    std::string html = "<nav class=\"crumbs\">";
    html += "<a";
    if (relative.empty()) html += " class=\"cur\"";
    html += " href=\"/" + std::string(page) + "?p=" + urlEncode("/") +
            pinSuffix() + "\">SD 卡</a>";

    std::string prefix;
    size_t start = 0;
    while (start < relative.size()) {
        const size_t end = relative.find('/', start);
        const std::string part = relative.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!part.empty()) {
            if (!prefix.empty()) prefix += '/';
            prefix += part;
            html += "<i>/</i><a";
            if (end == std::string::npos) html += " class=\"cur\"";
            html += " href=\"/" + std::string(page) + "?p=/" +
                    urlEncode(prefix) + pinSuffix() + "\">" +
                    htmlEscape(part) + "</a>";
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    html += "</nav>";
    return html;
}

struct BrowseEntry {
    std::string name;
    bool dir = false;
    uint64_t size = 0;
};

void listDirectory(const std::string& path, std::vector<BrowseEntry>& entries) {
    DIR* dir = opendir(path.c_str());
    if (!dir) return;
    while (dirent* item = readdir(dir)) {
        const std::string name = item->d_name;
        if (name.empty() || name[0] == '.') continue;
        BrowseEntry entry;
        entry.name = name;
        const std::string full = path + name;
        struct stat st {};
        if (stat(full.c_str(), &st) == 0) {
            entry.dir = S_ISDIR(st.st_mode);
            entry.size = entry.dir ? 0 : (uint64_t)st.st_size;
        }
        entries.push_back(std::move(entry));
    }
    closedir(dir);
    std::sort(entries.begin(), entries.end(),
              [](const BrowseEntry& a, const BrowseEntry& b) {
                  if (a.dir != b.dir) return a.dir;
                  return toLower(a.name) < toLower(b.name);
              });
}

std::string sharePage(const std::string& relative,
                      const std::vector<BrowseEntry>& entries) {
    std::string body;
    body.reserve(8192);
    body += breadcrumbHtml(relative, "browse");
    body += "<section class=\"card list\" id=\"list\">";

    if (!relative.empty()) {
        std::string parent = relative;
        const size_t slash = parent.find_last_of('/');
        parent = slash == std::string::npos ? std::string() : parent.substr(0, slash);
        body += "<a class=\"row\" href=\"/browse?p=/" + urlEncode(parent) +
                pinSuffix() + "\">";
        body += "<span class=\"badge\">";
        body += kIconBack;
        body += "</span><span class=\"main\"><span><b class=\"nm\">返回上级</b>";
        body += "<small class=\"sub\">";
        body += parent.empty() ? std::string("SD 卡") : "/" + htmlEscape(parent);
        body += "</small></span></span><span class=\"chev\">›</span></a>";
    }

    for (const auto& entry : entries) {
        const std::string child =
            relative.empty() ? entry.name : relative + "/" + entry.name;
        const EntryKind kind = entryKind(entry.name, entry.dir);
        const std::string badge = "<span class=\"badge " +
                                  std::string(entryBadgeClass(kind)) + "\">" +
                                  entryIcon(kind) + "</span>";
        const std::string label =
            "<span class=\"main\"><span><b class=\"nm\">" +
            htmlEscape(entry.name) + "</b><small class=\"sub\">" +
            (entry.dir ? std::string("文件夹") : formatSize(entry.size)) +
            "</small></span></span>";

        if (entry.dir) {
            body += "<a class=\"row\" href=\"/browse?p=/" + urlEncode(child) +
                    pinSuffix() + "\">" + badge + label +
                    "<span class=\"chev\">›</span></a>";
        } else {
            const std::string link = "/f?p=/" + urlEncode(child) + pinSuffix();
            body += "<div class=\"row\"><a class=\"main\" href=\"" + link + "\">" +
                    badge + label + "</a>";
            body += "<a class=\"dl\" href=\"" + link +
                    "&dl=1\" aria-label=\"下载\">" + kIconDownload + "</a></div>";
        }
    }
    if (entries.empty()) body += "<div class=\"empty\">这个目录还没有文件</div>";
    body += "</section>";

    body += "<div class=\"card upl\" id=\"upl\"><div class=\"txt\" id=\"uplname\">"
            "准备上传…</div><div class=\"bar\"><i id=\"uplfill\"></i></div>";
    body += "<div class=\"txt\" id=\"upltext\">0%</div></div>";
    body += "<button class=\"fab\" id=\"fab\" type=\"button\" aria-label=\"上传文件\">";
    body += kIconPlus;
    body += "</button><input type=\"file\" id=\"upfile\" multiple hidden>";
    body += "<input type=\"hidden\" id=\"jspath\" value=\"" + htmlEscape(relative) +
            "\">";

    body += R"(<script>
(function(){
    var path=document.getElementById('jspath').value;
    var file=document.getElementById('upfile');
    var panel=document.getElementById('upl');
    var fill=document.getElementById('uplfill');
    var pct=document.getElementById('upltext');
    var nameEl=document.getElementById('uplname');
    function pinQuery(){return PIN?('&pin='+encodeURIComponent(PIN)):''}
    function refreshList(){
        fetch(location.href,{cache:'no-store'}).then(function(r){return r.text()}).then(function(text){
            var doc=new DOMParser().parseFromString(text,'text/html');
            var list=doc.getElementById('list');
            if(list) document.getElementById('list').innerHTML=list.innerHTML;
        }).catch(function(){});
    }
    function upload(f){
        return new Promise(function(resolve){
            var xhr=new XMLHttpRequest();
            xhr.open('POST','/upload?p='+encodeURIComponent(path)+'&name='+encodeURIComponent(f.name)+pinQuery());
            xhr.upload.onprogress=function(e){
                if(!e.lengthComputable) return;
                var p=Math.round(e.loaded/e.total*100);
                fill.style.width=p+'%';
                pct.textContent=p+'%';
            };
            xhr.onload=function(){resolve(xhr.status>=200&&xhr.status<300)};
            xhr.onerror=function(){resolve(false)};
            xhr.send(f);
        });
    }
    document.getElementById('fab').addEventListener('click',function(){file.click()});
    file.addEventListener('change',async function(){
        var files=Array.prototype.slice.call(file.files);
        if(!files.length) return;
        panel.classList.add('show');
        for(var i=0;i<files.length;i++){
            nameEl.textContent='上传中 '+(i+1)+'/'+files.length+'：'+files[i].name;
            fill.style.width='0%';
            pct.textContent='0%';
            var ok=await upload(files[i]);
            if(!ok){
                toast('上传失败：'+files[i].name,true);
                panel.classList.remove('show');
                file.value='';
                return;
            }
        }
        panel.classList.remove('show');
        toast('上传完成，共 '+files.length+' 个文件');
        file.value='';
        refreshList();
    });
})();
</script>)";
    return shellHtml("文件", "files", body);
}

std::string pinPage() {
    std::string html;
    html.reserve(1024);
    html += "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">";
    html += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,"
            "viewport-fit=cover\">";
    html += "<meta name=\"theme-color\" content=\"#0b0d11\">";
    html += "<title>访问 PIN · AnyCloud</title><style>";
    html += kPageCss;
    html += "</style></head><body class=\"pin\">";
    html += "<form class=\"card pinbox\" method=\"get\" action=\"/\">";
    html += "<h1>AnyCloud 共享</h1><p>输入 4 位访问 PIN</p>";
    html += "<input name=\"pin\" inputmode=\"numeric\" pattern=\"[0-9]*\" "
            "maxlength=\"4\" autocomplete=\"one-time-code\" autofocus>";
    html += "<button class=\"btn primary\" type=\"submit\">进入</button>";
    html += "</form></body></html>";
    return html;
}

/// The handlers below run on the share's worker threads, but borealis and mpv
/// may only be touched on the main thread: hand the work over and wait a short
/// while for it. Returns false when the main loop did not answer in time.
bool runOnMainThread(const std::function<void()>& task) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    brls::sync([task, done] {
        task();
        done->store(true);
    });
    for (int i = 0; i < 200 && !done->load(); i++) ::usleep(5 * 1000);
    return done->load();
}

/// Fields the remote page needs, filled on the main thread.
struct PlaybackState {
    bool playing = false;
    bool paused = false;
    bool stopped = true;
    double time = 0;
    double duration = 0;
    int volume = 0;
    double speed = 1.0;
    std::string title;
};

bool readPlaybackState(PlaybackState& state) {
#ifdef NXKIT_WITH_MPV
    auto result = std::make_shared<PlaybackState>();
    const bool ran = runOnMainThread([result] {
        // Touching MPVCore::instance() creates the player, so only ask for the
        // state while the player page (or its background music) is alive.
        bool alive = MusicSession::instance().active();
        if (!alive) {
            // The player lives inside a plain Activity, so the page has to be
            // looked up through its content view.
            for (brls::Activity* activity :
                 brls::Application::getActivitiesStack()) {
                if (dynamic_cast<PlayerPage*>(activity->getContentView())) {
                    alive = true;
                    break;
                }
            }
        }
        if (!alive) return;

        auto& core = nxkit::MPVCore::instance();
        result->stopped = core.isStopped();
        result->paused = core.isPaused();
        result->playing = core.isPlaying();
        result->time = core.getPlaybackTime();
        result->duration = (double)core.duration;
        result->volume = (int)core.getVolume();
        const double speed = core.getSpeed();
        result->speed = speed > 0 ? speed : 1.0;
        result->title = core.getString("media-title");
    });
    if (!ran) return false;
    state = *result;
    return true;
#else
    (void)state;
    return false;
#endif
}

std::string jsonEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buffer[8];
                    snprintf(buffer, sizeof(buffer), "\\u%04x",
                             (unsigned)(unsigned char)c);
                    out += buffer;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

std::string formatNumber(double value, int digits) {
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%.*f", digits, value);
    return buffer;
}

/// Strict integer parse: the whole (trimmed) text has to be a number.
bool parseIntValue(const std::string& raw, long& value) {
    const std::string text = trim(raw);
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const long parsed = strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || errno == ERANGE) return false;
    value = parsed;
    return true;
}

std::string remotePage() {
    std::string body;
    body.reserve(8192);

    // Status card, refreshed from /api/state.
    body += "<section class=\"card status\">";
    body += "<div class=\"ttl\" id=\"ttl\">未在播放</div>";
    body += "<div class=\"line\"><span id=\"pstate\">连接中…</span>";
    body += "<span><b id=\"time\">00:00</b> / <span id=\"dur\">00:00</span></span></div>";
    body += "<div class=\"prog\"><i id=\"prog\"></i></div>";
    body += "<div class=\"line\"><span>音量 <b id=\"vol\">--</b></span>";
    body += "<span>倍速 <b id=\"spd\">1.0×</b></span></div>";
    body += "</section>";

    // The pad never scrolls: shoulders, dpad + face buttons, plus / minus.
    body += "<div class=\"padwrap\">";
    body += "<div class=\"shoulders\">";
    body += "<button class=\"key\" type=\"button\" data-key=\"l\">L</button>";
    body += "<button class=\"key\" type=\"button\" data-key=\"r\">R</button>";
    body += "</div>";
    body += "<div class=\"keys\">";
    body += "<div class=\"dpad\">";
    body += "<button class=\"key up\" type=\"button\" data-key=\"up\" data-repeat=\"1\">▲</button>";
    body += "<button class=\"key left\" type=\"button\" data-key=\"left\" data-repeat=\"1\">◀</button>";
    body += "<span class=\"hub\">KEY</span>";
    body += "<button class=\"key right\" type=\"button\" data-key=\"right\" data-repeat=\"1\">▶</button>";
    body += "<button class=\"key down\" type=\"button\" data-key=\"down\" data-repeat=\"1\">▼</button>";
    body += "</div>";
    body += "<div class=\"face\">";
    body += "<button class=\"key x\" type=\"button\" data-key=\"x\">X</button>";
    body += "<button class=\"key y\" type=\"button\" data-key=\"y\">Y</button>";
    body += "<button class=\"key a\" type=\"button\" data-key=\"a\">A</button>";
    body += "<button class=\"key b\" type=\"button\" data-key=\"b\">B</button>";
    body += "</div></div>";
    body += "<div class=\"shoulders\">";
    body += "<button class=\"key\" type=\"button\" data-key=\"minus\">−</button>";
    body += "<button class=\"key\" type=\"button\" data-key=\"plus\">+</button>";
    body += "</div>";

    // Playback shortcuts, still on /api/cmd.
    body += "<div class=\"quick\">";
    body += "<button class=\"key\" type=\"button\" data-cmd=\"seek\" data-v=\"-10\">-10s</button>";
    body += "<button class=\"key\" type=\"button\" id=\"toggle\">播放</button>";
    body += "<button class=\"key\" type=\"button\" data-cmd=\"seek\" data-v=\"10\">+10s</button>";
    body += "<button class=\"key\" type=\"button\" id=\"voldown\">音量-</button>";
    body += "<button class=\"key\" type=\"button\" id=\"volup\">音量+</button>";
    body += "</div>";

    // Channel hopping for the TV tab, same handler as the TV page buttons.
    body += "<div class=\"chrow\">";
    body += "<button class=\"key\" type=\"button\" data-tv=\"-1\">上一台</button>";
    body += "<button class=\"key\" type=\"button\" data-tv=\"1\">下一台</button>";
    body += "</div>";

    body += "<details class=\"help\"><summary>按键说明<span>›</span></summary>";
    body += "<div class=\"hbody\"><dl>";
    body += "<dt>A</dt><dd>确定 / 打开播放</dd>";
    body += "<dt>B</dt><dd>返回上一级</dd>";
    body += "<dt>X</dt><dd>上下文菜单（播放页是设置菜单）</dd>";
    body += "<dt>Y</dt><dd>次要操作（收藏、排序等）</dd>";
    body += "<dt>L / R</dt><dd>上一集 / 下一集</dd>";
    body += "<dt>+</dt><dd>播放列表或菜单</dd>";
    body += "<dt>−</dt><dd>字幕或菜单</dd>";
    body += "<dt>方向键</dt><dd>移动焦点，长按连续移动</dd>";
    body += "<dt>说明</dt><dd>具体作用随当前页面略有不同</dd>";
    body += "</dl></div></details>";
    body += "</div>";

    body += R"(<script>
(function(){
    var volume=0;
    function el(id){return document.getElementById(id)}
    function fmt(t){t=Math.max(0,Math.floor(t||0));
        var m=Math.floor(t/60),s=t%60;return m+':'+(s<10?'0':'')+s;}

    function sendKey(key,repeat){
        var body='key='+encodeURIComponent(key)+(repeat>1?('&repeat='+repeat):'');
        return fetch('/api/key'+Q,{method:'POST',
            headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
            .catch(function(){});
    }
    function buzz(){if(navigator.vibrate) navigator.vibrate(10)}

    var hold=null,count=0;
    function stopHold(){if(hold){clearInterval(hold);hold=null;}}
    function startHold(key){
        stopHold();
        count=1;
        buzz();
        sendKey(key,1);
        hold=setInterval(function(){
            if(count>=30){stopHold();return;}
            count++;
            sendKey(key,1);
        },130);
    }
    document.querySelectorAll('[data-key]').forEach(function(btn){
        var key=btn.getAttribute('data-key');
        var repeat=btn.getAttribute('data-repeat')==='1';
        btn.addEventListener('pointerdown',function(e){
            e.preventDefault();
            if(repeat) startHold(key);
            else {
                buzz();
                sendKey(key,1);
                btn.classList.add('hit');
                setTimeout(function(){btn.classList.remove('hit')},120);
            }
        });
        ['pointerup','pointercancel','pointerleave'].forEach(function(name){
            btn.addEventListener(name,stopHold);
        });
    });
    document.addEventListener('contextmenu',function(e){
        if(e.target && e.target.closest && e.target.closest('[data-key]')) e.preventDefault();
    });

    async function refreshState(){
        try{
            var r=await fetch('/api/state'+Q,{cache:'no-store'});
            if(r.status===503){el('pstate').textContent='播放器未就绪';return;}
            if(!r.ok) throw new Error(r.status);
            var s=await r.json();
            el('ttl').textContent=s.title||'未在播放';
            el('pstate').textContent=s.stopped?'已停止':(s.paused?'已暂停':'播放中');
            el('toggle').textContent=(s.paused||s.stopped)?'播放':'暂停';
            el('time').textContent=fmt(s.time);
            el('dur').textContent=fmt(s.duration);
            el('prog').style.width=(s.duration>0?Math.min(100,Math.max(0,s.time/s.duration*100)):0)+'%';
            volume=s.volume|0;
            el('vol').textContent=volume;
            el('spd').textContent=(Number(s.speed)||1).toFixed(1)+'×';
        }catch(e){
            el('pstate').textContent='连接失败，请确认共享已开启';
        }
    }
    async function cmd(body){
        try{await fetch('/api/cmd'+Q,{method:'POST',body:body})}catch(e){}
        refreshState();
    }
    el('toggle').addEventListener('click',function(){buzz();cmd('cmd=toggle')});
    document.querySelectorAll('[data-cmd]').forEach(function(btn){
        btn.addEventListener('click',function(){
            buzz();
            var body='cmd='+btn.getAttribute('data-cmd');
            var v=btn.getAttribute('data-v');
            if(v) body+='&v='+v;
            cmd(body);
        });
    });
    el('voldown').addEventListener('click',function(){buzz();cmd('cmd=vol&v='+Math.max(0,volume-5))});
    el('volup').addEventListener('click',function(){buzz();cmd('cmd=vol&v='+Math.min(100,volume+5))});
    document.querySelectorAll('[data-tv]').forEach(function(btn){
        btn.addEventListener('click',function(){
            buzz();
            btn.classList.add('hit');
            setTimeout(function(){btn.classList.remove('hit')},120);
            fetch('/tv/step'+Q,{method:'POST',
                headers:{'Content-Type':'application/x-www-form-urlencoded'},
                body:'d='+btn.getAttribute('data-tv')}).catch(function(){});
        });
    });

    refreshState();
    setInterval(refreshState,1000);
})();
</script>)";
    return shellHtml("遥控器", "remote", body, "locked");
}

std::string pushPage() {
    std::string body;
    body.reserve(4096);
    body += "<section class=\"card pushcard\">";
    body += "<div class=\"field\"><label for=\"pushurl\">视频 / 音频直链</label>";
    body += "<textarea id=\"pushurl\" inputmode=\"url\" placeholder=\"https://…\"></textarea>";
    body += "</div>";
    body += "<div class=\"field\"><label for=\"pushtitle\">标题（可选）</label>";
    body += "<input id=\"pushtitle\" placeholder=\"留空则使用文件名\"></div>";
    body += "<div class=\"field\"><label for=\"pushheaders\">请求头（可选）</label>";
    body += "<textarea id=\"pushheaders\" placeholder=\"Referer: https://www.bilibili.com\">"
            "</textarea>";
    body += "<span class=\"hint\">B 站 / 抖音直链通常需要 Referer，每行一条 Name: value</span>";
    body += "</div>";
    body += "<button class=\"btn primary\" id=\"pushsend\" type=\"button\">推送播放</button>";
    body += "</section>";

    body += R"(<script>
(function(){
    var send=document.getElementById('pushsend');
    send.addEventListener('click',async function(){
        var url=document.getElementById('pushurl').value.trim();
        if(!url){toast('请先填写直链',true);return;}
        var title=document.getElementById('pushtitle').value.trim();
        var headers=document.getElementById('pushheaders').value;
        var body='url='+encodeURIComponent(url)+'&title='+encodeURIComponent(title)+
                 '&headers='+encodeURIComponent(headers);
        send.disabled=true;
        try{
            var r=await fetch('/push'+Q,{method:'POST',
                headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body});
            if(r.ok){
                toast('已推送到 Switch');
                document.getElementById('pushurl').value='';
                document.getElementById('pushtitle').value='';
                document.getElementById('pushheaders').value='';
            }else{
                toast('推送失败（'+r.status+'）',true);
            }
        }catch(e){
            toast('推送失败，请确认共享已开启',true);
        }
        send.disabled=false;
    });
})();
</script>)";
    return shellHtml("推送", "push", body);
}


/// Host of an http(s) source; a local m3u is shown by its path.
std::string sourceLabel(const std::string& source) {
    if (!startsWith(source, "http://") && !startsWith(source, "https://"))
        return source;
    const size_t begin = source.find("://") + 3;
    const size_t end = source.find_first_of("/?#", begin);
    const std::string host = source.substr(
        begin, end == std::string::npos ? std::string::npos : end - begin);
    return host.empty() ? source : host;
}

/// The iptv module reports "cloud/..." keys; the page shows user text.
std::string tvErrorText(const std::string& error) {
    if (error == "cloud/tv/err_nosource") return "还没有设置 IPTV 源";
    return error;
}

/// Channel currently playing, process wide (the player is a singleton too).
std::atomic<int> gTvChannel{-1};

std::string tvPage(const std::string& query) {
    const IptvSnapshot snapshot = iptvSnapshot(false);
    const std::string source = iptvSource();
    const bool setup =
        source.empty() || !queryParam(query, "edit").empty();

    std::string body;
    body.reserve(16384);

    // A missing source is already explained by the setup card.
    if (!snapshot.error.empty() && snapshot.error != "cloud/tv/err_nosource")
        body += "<div class=\"card badbar\">" +
                htmlEscape(tvErrorText(snapshot.error)) + "</div>";

    if (setup) {
        body += "<section class=\"card pushcard\">";
        body += "<form method=\"post\" action=\"" + withPin("/tv/source") +
                "\">";
        body += "<div class=\"field\"><label for=\"tvsrc\">M3U 地址</label>";
        body += "<input id=\"tvsrc\" name=\"source\" inputmode=\"url\" "
                "autocomplete=\"off\" placeholder=\"https://example.com/"
                "list.m3u\" value=\"" +
                htmlEscape(source) + "\">";
        body += "<span class=\"hint\">支持 http(s) 地址，也可填 SD 卡上的本地 "
                "m3u 路径（如 sdcard:/switch/iptv.m3u）</span></div>";
        body += "<button class=\"btn primary\" type=\"submit\">保存并拉取"
                "</button>";
        body += "</form></section>";
        return shellHtml("电视", "tv", body);
    }

    const int current = gTvChannel.load();
    const IptvGrouping grouping = groupChannels(snapshot.channels);
    size_t channelCount = 0;
    for (const std::vector<size_t>& member : grouping.members)
        channelCount += member.size();
    const std::string updated = snapshot.updatedAt.empty()
                                    ? std::string("尚未更新")
                                    : "更新于 " + snapshot.updatedAt;
    body += "<section class=\"card tvhead\">";
    body += "<div class=\"tvhost\">" +
            htmlEscape(sourceLabel(snapshot.source.empty() ? source
                                                           : snapshot.source)) +
            " · " + htmlEscape(updated) + " · " +
            std::to_string(channelCount) + " 个频道</div>";
    body += "<div class=\"tvnow\"><span class=\"k\">正在播放</span><b>";
    if (current >= 0 && (size_t)current < snapshot.channels.size())
        body += htmlEscape(snapshot.channels[(size_t)current].name);
    else
        body += "未选择频道";
    body += "</b></div>";
    body += "<div class=\"tvacts\">";
    body += "<form method=\"post\" action=\"" + withPin("/tv/refresh") +
            "\"><button class=\"tvcost\" type=\"submit\">刷新</button></form>";
    body += "<a class=\"tvcost\" href=\"" + withPin("/tv?edit=1") + "\">修改源</a>";
    body += "</div>";
    body += "<div class=\"tvstep\">";
    body += "<button class=\"btn\" type=\"button\" data-step=\"-1\">上一台"
            "</button>";
    body += "<button class=\"btn\" type=\"button\" data-step=\"1\">下一台"
            "</button>";
    body += "</div></section>";

    // Channels keep the order of the playlist, groups keep the order in which
    // they first appear — same helper the TV page uses.
    if (channelCount == 0)
        body += "<div class=\"card empty\">还没有频道，点「刷新」重新拉取试试"
                "</div>";

    for (size_t g = 0; g < grouping.groups.size(); g++) {
        std::string rows;
        for (size_t index : grouping.members[g]) {
            const IptvChannel& channel = snapshot.channels[index];
            const std::string number = std::to_string(index);
            const bool on = current == (int)index;
            rows += "<div class=\"tvrow";
            if (on) rows += " on";
            rows += "\">";
            rows += "<button class=\"tvname\" type=\"button\" data-n=\"" +
                    number + "\" data-l=\"0\">" + htmlEscape(channel.name) +
                    "</button>";
            rows += "<div class=\"lines\">";
            for (size_t line = 0; line < channel.urls.size(); line++) {
                rows += "<button class=\"btn\" type=\"button\" data-n=\"" +
                        number + "\" data-l=\"" + std::to_string(line) +
                        "\">线" + std::to_string(line + 1) + "</button>";
            }
            rows += "</div></div>";
        }
        if (rows.empty()) continue;
        // 浏览器有 emoji 字体，画出来不会坏；但分组名会被写进 tv_recent，那
        // 一份是 NanoVG 画的，得是剥过的。两边都用同一个剥法。
        const std::string title = stripEmoji(grouping.groups[g]);
        body += "<div class=\"tvgroup\">" +
                htmlEscape(title.empty() ? std::string("未分组") : title) +
                "</div>";
        body += "<section class=\"card list\">" + rows + "</section>";
    }

    body += R"(<script>
(function(){
    function post(url,body){
        return fetch(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body})
            .catch(function(){return null});
    }
    function done(r,btn){
        if(r&&!r.ok){toast('操作失败（'+r.status+'）',true);btn.disabled=false;return}
        location.reload();
    }
    document.querySelectorAll('[data-step]').forEach(function(btn){
        btn.addEventListener('click',function(){
            btn.disabled=true;
            post('/tv/step'+Q,'d='+btn.getAttribute('data-step')).then(function(r){done(r,btn)});
        });
    });
    document.querySelectorAll('[data-n]').forEach(function(btn){
        btn.addEventListener('click',function(){
            btn.disabled=true;
            post('/tv/play'+Q,'n='+btn.getAttribute('data-n')+'&l='+btn.getAttribute('data-l'))
                .then(function(r){done(r,btn)});
        });
    });
})();
</script>)";
    return shellHtml("电视", "tv", body);
}

std::string photoPage(const std::string& relative,
                      const std::vector<BrowseEntry>& entries) {
    std::string body;
    body.reserve(8192);
    body += breadcrumbHtml(relative, "photos");

    std::string grid;
    size_t shown = 0;
    for (const auto& entry : entries) {
        const std::string child =
            relative.empty() ? entry.name : relative + "/" + entry.name;
        if (entry.dir) {
            grid += "<a class=\"tile dir\" href=\"/photos?p=/" + urlEncode(child) +
                    pinSuffix() + "\"><span class=\"tbadge\">";
            grid += kIconFolder;
            grid += "</span><b class=\"tname\">" + htmlEscape(entry.name) +
                    "</b></a>";
            shown++;
        } else if (isImageName(entry.name)) {
            const std::string link = "/f?p=/" + urlEncode(child) + pinSuffix();
            grid += "<button class=\"tile\" type=\"button\" data-src=\"" + link +
                    "\" data-name=\"" + htmlEscape(entry.name) + "\">";
            grid += "<img loading=\"lazy\" src=\"" + link + "\" alt=\"" +
                    htmlEscape(entry.name) + "\">";
            grid += "<span>" + htmlEscape(entry.name) + "</span></button>";
            shown++;
        }
    }
    if (shown == 0) grid += "<div class=\"empty\">这个目录还没有图片</div>";
    body += "<div class=\"grid\">" + grid + "</div>";

    body += R"(<div class="viewer" id="viewer">
<div class="vbar"><span class="vname" id="vname"></span>
<a class="btn" id="vdl" href="#" download>下载</a>
<button class="btn" type="button" id="vclose">关闭</button></div>
<div class="vstage">
<button class="vnav" type="button" id="vprev" aria-label="上一张">‹</button>
<img id="vimg" alt="">
<button class="vnav" type="button" id="vnext" aria-label="下一张">›</button>
</div><div class="vcount" id="vcount"></div></div>)";

    body += R"(<script>
(function(){
    var tiles=Array.prototype.slice.call(document.querySelectorAll('.tile[data-src]'));
    if(!tiles.length) return;
    var viewer=document.getElementById('viewer');
    var img=document.getElementById('vimg');
    var name=document.getElementById('vname');
    var dl=document.getElementById('vdl');
    var count=document.getElementById('vcount');
    var index=0;
    function close(){viewer.classList.remove('show');img.removeAttribute('src')}
    function show(i){
        index=(i+tiles.length)%tiles.length;
        var src=tiles[index].getAttribute('data-src');
        var text=tiles[index].getAttribute('data-name')||'';
        img.src=src;
        img.alt=text;
        name.textContent=text;
        dl.href=src+'&dl=1';
        count.textContent=(index+1)+' / '+tiles.length;
        viewer.classList.add('show');
    }
    tiles.forEach(function(tile,i){
        tile.addEventListener('click',function(){show(i)});
    });
    document.getElementById('vclose').addEventListener('click',close);
    document.getElementById('vprev').addEventListener('click',function(){show(index-1)});
    document.getElementById('vnext').addEventListener('click',function(){show(index+1)});
    viewer.addEventListener('click',function(e){
        if(e.target===viewer||e.target.classList.contains('vstage')) close();
    });
    document.addEventListener('keydown',function(e){
        if(!viewer.classList.contains('show')) return;
        if(e.key==='ArrowLeft') show(index-1);
        else if(e.key==='ArrowRight') show(index+1);
        else if(e.key==='Escape') close();
    });
})();
</script>)";
    return shellHtml("相册", "photos", body);
}

bool isPrivatePeer(int fd) {
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    if (getpeername(fd, (struct sockaddr*)&peer, &length) != 0) return false;
    const uint32_t ip = ntohl(peer.sin_addr.s_addr);
    if ((ip & 0xFF000000) == 0x0A000000) return true;          // 10/8
    if ((ip & 0xFFF00000) == 0xAC100000) return true;          // 172.16/12
    if ((ip & 0xFFFF0000) == 0xC0A80000) return true;          // 192.168/16
    if ((ip & 0xFF000000) == 0x7F000000) return true;          // loopback
    if ((ip & 0xFFFF0000) == 0xA9FE0000) return true;          // link local
    return false;
}

bool requestAuthorized(const Request& request) {
    const std::string expected = SdShare::pin();
    if (expected.empty()) return true;
    if (request.pinHeader == expected) return true;
    return queryParam(request.query, "pin") == expected;
}

void serveBrowse(int fd, const Request& request) {
    std::string relative;
    if (!sanitizeRelative(queryParam(request.query, "p"), relative)) {
        replyError(fd, 403, "invalid path");
        return;
    }
    const std::string path = shareRoot() + relative +
                             (relative.empty() ? "" : "/");
    if (!isDirectory(path)) {
        replyError(fd, 404, "directory not found");
        return;
    }
    std::vector<BrowseEntry> entries;
    listDirectory(path, entries);
    replyHtml(fd, 200, sharePage(relative, entries));
}

void servePhotos(int fd, const Request& request) {
    std::string relative;
    if (!sanitizeRelative(queryParam(request.query, "p"), relative)) {
        replyError(fd, 403, "invalid path");
        return;
    }
    const std::string path = shareRoot() + relative +
                             (relative.empty() ? "" : "/");
    if (!isDirectory(path)) {
        replyError(fd, 404, "directory not found");
        return;
    }
    std::vector<BrowseEntry> entries;
    listDirectory(path, entries);
    replyHtml(fd, 200, photoPage(relative, entries));
}

void serveFile(int fd, const Request& request) {
    std::string relative;
    if (!sanitizeRelative(queryParam(request.query, "p"), relative) ||
        relative.empty()) {
        replyError(fd, 403, "invalid path");
        return;
    }
    const std::string path = shareRoot() + relative;
    if (!isRegularFile(path)) {
        replyError(fd, 404, "file not found");
        return;
    }

    const uint64_t size = fileSize(path);
    const std::string name = relative.substr(relative.find_last_of('/') + 1);
    uint64_t start = 0;
    uint64_t end = size > 0 ? size - 1 : 0;
    bool partial = false;
    if (!request.range.empty()) {
        if (!parseRange(request.range, size, start, end)) {
            sendText(fd, "HTTP/1.1 416 Range Not Satisfiable\r\n"
                         "Content-Range: bytes */" +
                             std::to_string(size) +
                             "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return;
        }
        partial = true;
    }

    const bool download = !queryParam(request.query, "dl").empty();
    const uint64_t length = size == 0 ? 0 : end - start + 1;
    std::string headers =
        partial ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n";
    headers += "Content-Type: " + mimeType(name) + "\r\n";
    headers += "Accept-Ranges: bytes\r\n";
    headers += "Content-Length: " + std::to_string(length) + "\r\n";
    if (partial)
        headers += "Content-Range: bytes " + std::to_string(start) + "-" +
                   std::to_string(end) + "/" + std::to_string(size) + "\r\n";
    if (download)
        headers += "Content-Disposition: attachment; filename*=UTF-8''" +
                   urlEncode(name) + "\r\n";
    headers += "Connection: close\r\n\r\n";
    if (!sendText(fd, headers)) return;
    if (request.method == "HEAD" || length == 0) return;

    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return;
    fseeko(file, (off_t)start, SEEK_SET);

    std::vector<char> buffer(kChunkSize);
    uint64_t remaining = length;
    while (remaining > 0) {
        const size_t want =
            (size_t)std::min<uint64_t>(kChunkSize, remaining);
        const size_t got = fread(buffer.data(), 1, want, file);
        if (got == 0) break;
        if (!sendAll(fd, buffer.data(), got)) break;
        remaining -= got;
    }
    fclose(file);
}

std::string nameFromUrl(const std::string& url) {
    std::string path = url;
    const size_t query = path.find_first_of("?#");
    if (query != std::string::npos) path.resize(query);
    const size_t slash = path.find_last_of('/');
    std::string name =
        slash == std::string::npos ? path : path.substr(slash + 1);
    name = urlDecode(name, false);
    return name.empty() ? std::string("LAN 推送") : name;
}

/// Client supplied header block: one "Name: value" line per entry. Lines are
/// trimmed and joined with CRLF, which is what providers and cpr expect.
std::string normalizeHeaders(const std::string& raw) {
    std::string out;
    size_t start = 0;
    while (start <= raw.size()) {
        size_t end = raw.find('\n', start);
        std::string line = raw.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        line.erase(std::remove(line.begin(), line.end(), '\r'), line.end());
        line = trim(line);
        if (line.find(':') != std::string::npos) {
            if (!out.empty()) out += "\r\n";
            out += line;
            if (out.size() > kMaxBodyBytes) break;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

/// Minimal provider for a pushed direct url: the player only uses
/// downloadInfo(), everything else answers empty.
class PushProvider : public DriveProvider {
public:
    explicit PushProvider(std::string url, std::string headers = std::string())
        : url(std::move(url)), headers(std::move(headers)) {}

    std::string id() const override { return "push"; }
    std::string name() const override { return "LAN"; }
    std::string rootId() const override { return "0"; }

    void loadCredentials() override {}
    bool isLoggedIn() const override { return true; }
    void logout() override {}

    void qrToken(std::function<void(const std::string&, const std::string&,
                                    const std::string&)> callback) override {
        callback("", "", "unsupported");
    }
    void qrPoll(const std::string&,
                std::function<void(QrStatus, const std::string&)>
                    callback) override {
        callback(QrStatus::Expired, "unsupported");
    }

    void accountInfo(
        std::function<void(const AccountInfo&, const std::string&)>
            callback) override {
        callback(AccountInfo{}, "");
    }

    void listFiles(const std::string&, int, int,
                   std::function<void(const std::vector<DriveFile>&, int,
                                      const std::string&)> callback) override {
        callback({}, 0, "");
    }

    void downloadInfo(
        const std::string&,
        std::function<void(const std::string&, const std::string&,
                           const std::string&)> callback) override {
        callback(this->url, this->headers, "");
    }

    void videoStreams(
        const std::string&,
        std::function<void(const std::vector<VideoStream>&, const std::string&,
                           const std::string&)> callback) override {
        callback({}, "", "");
    }

    void makeDir(const std::string&, const std::string&,
                 SimpleCallback callback) override {
        callback("unsupported");
    }
    void rename(const std::string&, const std::string&,
                SimpleCallback callback) override {
        callback("unsupported");
    }
    void remove(const std::vector<std::string>&,
                SimpleCallback callback) override {
        callback("unsupported");
    }
    void move(const std::vector<std::string>&, const std::string&,
              SimpleCallback callback) override {
        callback("unsupported");
    }

private:
    std::string url;
    std::string headers;
};

void playPushedUrl(const std::string& url, const std::string& title,
                   const std::string& headers,
                   const std::vector<std::string>& lines = {},
                   size_t lineIndex = 0);

void playTvChannel(const IptvChannel& channel, int channelIndex,
                   size_t lineIndex);

void playPushedUrl(const std::string& url, const std::string& title,
                   const std::string& headers,
                   const std::vector<std::string>& lines,
                   size_t lineIndex) {
    auto provider = std::make_shared<PushProvider>(url, headers);

    DriveFile file;
    file.id = url;
    file.name = title.empty() ? nameFromUrl(url) : title;
    file.providerId = "push";
    file.provider = "LAN";

    TraceLog::instance().add("share: push audio=" +
                             std::to_string(isAudioName(file.name) ? 1 : 0));
    std::vector<DriveFile> playlist;
    playlist.push_back(file);
    auto* page = new PlayerPage(provider, std::move(playlist), 0,
                                isAudioName(file.name));
    page->setLiveLines(lines, lineIndex);
    // 直播台把换台接上，播放器的设置菜单才不会把它当成点播 —— 少了这一笔就
    // 会多出一排直播用不上的倍速 / 清晰度 / 字幕 / 循环，而且 L / R 按了没
    // 反应。换台走的是 /tv/step 同一套 neighbourChannel。
    if (!lines.empty())
        page->setLiveChannels([](int step) {
            const std::vector<IptvChannel> channels =
                iptvSnapshot(false).channels;
            const int next = neighbourChannel(channels, gTvChannel.load(), step);
            if (next < 0) return;
            playTvChannel(channels[(size_t)next], next, 0);
        });
    brls::Application::pushActivity(new brls::Activity(page));

    // 测速挪到后台：手机点完台就该立刻看到画面。原来在这儿探测完所有镜像才
    // 起播，主线程跟着卡一下。测出更快的线再换过去（跟看电视页一个做法）。
    if (lines.size() < 2) return;
    const std::string name = file.name;
    cpr::async([page, lines, lineIndex, name] {
        std::vector<double> speeds;
        try {
            speeds = probeLiveLines(lines);
        } catch (...) {
            return;
        }
        size_t best = 0;
        for (size_t i = 0; i < speeds.size(); i++)
            if (speeds[i] > speeds[best]) best = i;
        if (best == lineIndex) return;
        brls::sync([page, lines, best, name] {
            // 测速期间用户可能已经换台了。
            if (page->fileName() != name) return;
            page->setLiveLines(lines, best);
            page->playChannelUrl(name, lines[best]);
            TraceLog::instance().add("share: 换到更快的线路 " +
                                     std::to_string(best + 1));
        });
    });
}

void serveUpload(int fd, const Request& request) {
    std::string relative;
    if (!sanitizeRelative(queryParam(request.query, "p"), relative)) {
        replyError(fd, 403, "invalid path");
        return;
    }
    const std::string directory =
        shareRoot() + relative + (relative.empty() ? "" : "/");
    if (!isDirectory(directory)) {
        replyError(fd, 404, "directory not found");
        return;
    }

    std::string name;
    if (!sanitizeFileName(queryParam(request.query, "name"), name)) {
        replyError(fd, 400, "invalid file name");
        return;
    }
    if (request.contentLength == 0) {
        replyError(fd, 400, "empty upload");
        return;
    }

    const std::string path = uniquePath(directory + name);
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) {
        replyError(fd, 500, "cannot create file");
        return;
    }

    bool ok = true;
    uint64_t written = 0;
    if (!request.body.empty()) {
        const size_t count =
            fwrite(request.body.data(), 1, request.body.size(), file);
        written += count;
        if (count != request.body.size()) ok = false;
    }
    std::vector<char> buffer(kChunkSize);
    while (ok && written < request.contentLength) {
        const size_t want = (size_t)std::min<uint64_t>(
            kChunkSize, request.contentLength - written);
        const int got = (int)::recv(fd, buffer.data(), want, 0);
        if (got <= 0) {
            ok = false;
            break;
        }
        const size_t count = fwrite(buffer.data(), 1, (size_t)got, file);
        written += count;
        if (count != (size_t)got) ok = false;
    }
    fclose(file);

    if (!ok) {
        unlink(path.c_str());
        replyError(fd, 400, "upload interrupted");
        return;
    }

    const std::string stored = path.substr(path.find_last_of('/') + 1);
    TraceLog::instance().add("share: upload " + std::to_string(written) +
                             " bytes");
    const std::string body = stored + "\n";
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: " +
                     std::to_string(body.size()) +
                     "\r\nConnection: close\r\n\r\n" + body);
}

void servePush(int fd, const Request& request) {
    std::string url = formValue(request.body, "url");
    if (url.empty()) url = trim(request.body);
    std::string title = formValue(request.body, "title");
    const std::string headers =
        normalizeHeaders(formValue(request.body, "headers"));

    if (url.empty() || (!startsWith(url, "http://") &&
                        !startsWith(url, "https://"))) {
        replyError(fd, 400, "missing http(s) url");
        return;
    }

    TraceLog::instance().add("share: /push");
    brls::sync([url, title, headers] { playPushedUrl(url, title, headers); });
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\nok");
}

void serveTvSource(int fd, const Request& request) {
    const std::string source = trim(formValue(request.body, "source"));
    iptvSetSource(source);
    TraceLog::instance().add(source.empty() ? "share: tv source cleared"
                                            : "share: tv source saved");
    // 源是从手机发过来的，「我的」页那张卡的按钮文案写着它 —— 界面这边没人
    // 通知，卡片就会一直停在旧文案上。回主线程叫它重建一次。
    brls::sync([] { refreshLiveTvCard(); });
    sendText(fd, "HTTP/1.1 302 Found\r\nLocation: " + withPin("/tv") +
                     "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
}

void serveTvRefresh(int fd) {
    iptvSnapshot(true);
    TraceLog::instance().add("share: tv refresh");
    sendText(fd, "HTTP/1.1 302 Found\r\nLocation: " + withPin("/tv") +
                     "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
}

/// Hands one channel to the player; the player itself may only be touched on
/// the main thread. Also remembers the pick — the Switch side reads it back
/// (the profile page card draws the recently watched channels), so a channel
/// chosen from a phone shows up there too.
void playTvChannel(const IptvChannel& channel, int channelIndex,
                   size_t lineIndex) {
    if (channel.urls.empty()) return;
    if (lineIndex >= channel.urls.size()) lineIndex = 0;
    gTvChannel.store(channelIndex);

    // The group index goes into the config so the TV page lands back on the
    // group the channel lives in.
    int groupIndex = -1;
    const IptvGrouping grouping = groupChannels(iptvSnapshot(false).channels);
    for (size_t g = 0; g < grouping.groups.size() && groupIndex < 0; g++) {
        for (size_t index : grouping.members[g]) {
            if ((int)index == channelIndex) {
                groupIndex = (int)g;
                break;
            }
        }
    }
    tvRecordWatched(channel, groupIndex);
    // 手机上挑的这条线路也记下来：回 Switch 直接用它，不用再从第 1 条重测。
    tvRecordLine(channel.name, lineIndex);

    brls::sync([channel, lineIndex] {
        playPushedUrl(channel.urls[lineIndex], channel.name, "", channel.urls,
                      lineIndex);
        // 手机点完台，Switch 上「我的」页那张卡要跟着换文案 —— 回主线程叫它
        // 重建一次，跟 serveTvSource 一样的道理。
        refreshLiveTvCard();
    });
}

void serveTvPlay(int fd, const Request& request) {
    long index = 0;
    long line = 0;
    if (!parseIntValue(formValue(request.body, "n"), index) ||
        !parseIntValue(formValue(request.body, "l"), line)) {
        replyError(fd, 400, "invalid channel");
        return;
    }
    const std::vector<IptvChannel> channels = iptvSnapshot(false).channels;
    if (index < 0 || (size_t)index >= channels.size()) {
        replyError(fd, 400, "invalid channel");
        return;
    }
    if (line < 0 || (size_t)line >= channels[(size_t)index].urls.size()) {
        replyError(fd, 400, "invalid line");
        return;
    }

    TraceLog::instance().add("share: tv play " + std::to_string(index) + "/" +
                             std::to_string(line));
    playTvChannel(channels[(size_t)index], (int)index, (size_t)line);
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\nok");
}

void serveTvStep(int fd, const Request& request) {
    long direction = 0;
    if (!parseIntValue(formValue(request.body, "d"), direction) ||
        (direction != 1 && direction != -1)) {
        replyError(fd, 400, "invalid direction");
        return;
    }
    const std::vector<IptvChannel> channels = iptvSnapshot(false).channels;
    const int next = neighbourChannel(channels, gTvChannel.load(),
                                      (int)direction);
    if (next < 0) {
        replyError(fd, 400, "no channel");
        return;
    }

    TraceLog::instance().add("share: tv step " + std::to_string(direction));
    playTvChannel(channels[(size_t)next], next, 0);
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\nok");
}

void serveApiState(int fd) {
#ifdef NXKIT_WITH_MPV
    PlaybackState state;
    if (!readPlaybackState(state)) {
        replyError(fd, 503, "player busy");
        return;
    }
    std::string json = "{\"playing\":";
    json += state.playing ? "true" : "false";
    json += ",\"paused\":";
    json += state.paused ? "true" : "false";
    json += ",\"stopped\":";
    json += state.stopped ? "true" : "false";
    json += ",\"time\":" + formatNumber(state.time, 2);
    json += ",\"duration\":" + formatNumber(state.duration, 2);
    json += ",\"volume\":" + std::to_string(state.volume);
    json += ",\"speed\":" + formatNumber(state.speed, 2);
    json += ",\"title\":\"" + jsonEscape(state.title) + "\"}";
    sendText(fd, "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/json; charset=utf-8\r\n"
                 "Cache-Control: no-store\r\nContent-Length: " +
                     std::to_string(json.size()) +
                     "\r\nConnection: close\r\n\r\n" + json);
#else
    replyError(fd, 501, "player unavailable");
#endif
}

void serveApiCmd(int fd, const Request& request) {
    const std::string cmd = formValue(request.body, "cmd");
    const std::string raw = formValue(request.body, "v");

    bool known = cmd == "toggle" || cmd == "pause" || cmd == "resume" ||
                 cmd == "stop" || cmd == "seek" || cmd == "vol";
    if (!known) {
        replyError(fd, 400, "unknown cmd");
        return;
    }

    long value = 0;
    if (cmd == "seek" || cmd == "vol") {
        if (!parseIntValue(raw, value)) {
            replyError(fd, 400, "invalid value");
            return;
        }
        if (cmd == "vol" && (value < 0 || value > 100)) {
            replyError(fd, 400, "invalid volume");
            return;
        }
    }

#ifdef NXKIT_WITH_MPV
    const bool ran = runOnMainThread([cmd, value] {
        auto& core = nxkit::MPVCore::instance();
        if (cmd == "toggle") {
            if (core.isPaused()) core.resume();
            else core.pause();
        } else if (cmd == "pause") {
            core.pause();
        } else if (cmd == "resume") {
            core.resume();
        } else if (cmd == "stop") {
            core.stop();
        } else if (cmd == "seek") {
            core.seekRelative((int64_t)value);
        } else if (cmd == "vol") {
            core.setVolume((int64_t)value);
        }
    });
    if (!ran) {
        replyError(fd, 503, "player busy");
        return;
    }
    TraceLog::instance().add("share: cmd " + cmd);
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\nok");
#else
    replyError(fd, 501, "player unavailable");
#endif
}

/// What the console currently shows, collected on the main thread for
/// GET /api/ui so the phone remote can echo the focused item back.
struct UiSnapshot {
    std::string page;
    std::string focus;
    std::vector<std::string> items;
};

std::string truncateBytes(const std::string& text, size_t maxBytes) {
    if (text.size() <= maxBytes) return text;
    size_t size = maxBytes;
    while (size > 0 && ((unsigned char)text[size] & 0xC0) == 0x80) size--;
    return text.substr(0, size);
}

/// Appends the text of visible labels that are direct children of `view`.
/// `deep` also looks one level down, which is where list cells keep their text.
void collectLabels(brls::View* view, size_t maxItems, bool deep,
                   std::vector<std::string>& out) {
    brls::Box* box = dynamic_cast<brls::Box*>(view);
    if (!box) return;
    for (brls::View* child : box->getChildren()) {
        if (out.size() >= maxItems) return;
        if (child->isHidden()) continue;
        if (brls::Label* label = dynamic_cast<brls::Label*>(child)) {
            const std::string text = trim(label->getFullText());
            if (!text.empty()) out.push_back(text);
        } else if (deep) {
            collectLabels(child, maxItems, false, out);
        }
    }
}

std::string joinTexts(const std::vector<std::string>& texts) {
    std::string out;
    for (const std::string& text : texts) {
        if (!out.empty()) out += " · ";
        out += text;
    }
    return out;
}

/// Must run on the main thread: it walks the live view tree.
void readUiState(UiSnapshot& snapshot) {
    const std::vector<brls::Activity*> activities =
        brls::Application::getActivitiesStack();
    if (activities.empty()) return;
    brls::View* content = activities.back()->getContentView();
    if (!content) return;

    std::vector<std::string> titles;
    collectLabels(content, 1, false, titles);
    if (!titles.empty()) snapshot.page = titles.front();

    brls::View* focus = brls::Application::getCurrentFocus();
    std::vector<std::string> parts;
    int depth = 0;
    for (brls::View* view = focus; view && depth < 4 && parts.size() < 6;
         view = view->getParent(), depth++) {
        std::vector<std::string> level;
        if (brls::Label* label = dynamic_cast<brls::Label*>(view)) {
            const std::string text = trim(label->getFullText());
            if (!text.empty()) level.push_back(text);
        }
        collectLabels(view, 3, false, level);
        for (const std::string& text : level) {
            if (parts.size() >= 6) break;
            if (std::find(parts.begin(), parts.end(), text) == parts.end())
                parts.push_back(text);
        }
    }
    snapshot.focus = joinTexts(parts);

    if (focus && focus->getParent())
        collectLabels(focus->getParent(), 12, true, snapshot.items);
}

void serveApiUi(int fd) {
    auto snapshot = std::make_shared<UiSnapshot>();
    runOnMainThread([snapshot] { readUiState(*snapshot); });

    std::string json = "{\"page\":\"" + jsonEscape(snapshot->page) +
                       "\",\"focus\":\"" + jsonEscape(snapshot->focus) +
                       "\",\"items\":[";
    for (size_t i = 0; i < snapshot->items.size(); i++) {
        if (i > 0) json += ',';
        json += "\"" + jsonEscape(truncateBytes(snapshot->items[i], 80)) + "\"";
    }
    json += "]}";

    sendText(fd, "HTTP/1.1 200 OK\r\n"
                 "Content-Type: application/json; charset=utf-8\r\n"
                 "Cache-Control: no-store\r\nContent-Length: " +
                     std::to_string(json.size()) +
                     "\r\nConnection: close\r\n\r\n" + json);
}

struct KeyBinding {
    const char* name;
    brls::ControllerButton button;
};

const KeyBinding kKeyBindings[] = {
    {"up", brls::BUTTON_UP},      {"down", brls::BUTTON_DOWN},
    {"left", brls::BUTTON_LEFT},  {"right", brls::BUTTON_RIGHT},
    {"a", brls::BUTTON_A},        {"b", brls::BUTTON_B},
    {"x", brls::BUTTON_X},        {"y", brls::BUTTON_Y},
    {"l", brls::BUTTON_LB},       {"r", brls::BUTTON_RB},
    {"zl", brls::BUTTON_LT},      {"zr", brls::BUTTON_RT},
    {"plus", brls::BUTTON_START}, {"minus", brls::BUTTON_BACK},
};

/// Turns a form "key=..." into a virtual controller press. VirtualPad is thread
/// safe, so no brls::sync hop is needed here.
void serveApiKey(int fd, const Request& request) {
    const std::string name = toLower(trim(formValue(request.body, "key")));

    brls::ControllerButton button = brls::_BUTTON_MAX;
    bool known = false;
    for (const KeyBinding& binding : kKeyBindings) {
        if (name == binding.name) {
            button = binding.button;
            known = true;
            break;
        }
    }
    if (!known) {
        replyError(fd, 400, "unknown key");
        return;
    }

    long repeat = 1;
    const std::string rawRepeat = trim(formValue(request.body, "repeat"));
    if (!rawRepeat.empty() &&
        (!parseIntValue(rawRepeat, repeat) || repeat < 1 || repeat > 10)) {
        replyError(fd, 400, "invalid repeat");
        return;
    }

    // One repeat step is one extra batch of frames, so a long press coming
    // from the web page survives a dropped frame.
    brls::VirtualPad::press(button, (int)repeat * 3);
    TraceLog::instance().add("share: key " + name);
    sendText(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                 "Content-Length: 2\r\nConnection: close\r\n\r\nok");
}

void serveClient(int fd) {
    const bool lanOnly =
        nxkit::Config::instance().getBool("share.lan_only", true);
    if (lanOnly && !isPrivatePeer(fd)) {
        replyError(fd, 403, "lan only");
        return;
    }

    Request request;
    if (!readRequest(fd, request)) return;

    if (!requestAuthorized(request)) {
        if ((request.method == "GET" || request.method == "HEAD") &&
            request.path == "/" && queryParam(request.query, "pin").empty()) {
            replyHtml(fd, 200, pinPage());
        } else {
            replyError(fd, 401, "pin required");
        }
        return;
    }

    const bool get = request.method == "GET" || request.method == "HEAD";
    if (get && (request.path == "/" || request.path == "/browse")) {
        serveBrowse(fd, request);
        return;
    }
    if (get && request.path == "/f") {
        serveFile(fd, request);
        return;
    }
    if (get && request.path == "/photos") {
        servePhotos(fd, request);
        return;
    }
    if (get && request.path == "/remote") {
        replyHtml(fd, 200, remotePage());
        return;
    }
    if (get && request.path == "/push") {
        replyHtml(fd, 200, pushPage());
        return;
    }
    if (get && request.path == "/tv") {
        replyHtml(fd, 200, tvPage(request.query));
        return;
    }
    if (request.method == "POST" && request.path == "/tv/source") {
        serveTvSource(fd, request);
        return;
    }
    if (request.method == "POST" && request.path == "/tv/refresh") {
        serveTvRefresh(fd);
        return;
    }
    if (request.method == "POST" && request.path == "/tv/play") {
        serveTvPlay(fd, request);
        return;
    }
    if (request.method == "POST" && request.path == "/tv/step") {
        serveTvStep(fd, request);
        return;
    }
    if (get && request.path == "/api/state") {
        serveApiState(fd);
        return;
    }
    if (get && request.path == "/api/ui") {
        serveApiUi(fd);
        return;
    }
    if (request.method == "POST" && request.path == "/api/cmd") {
        serveApiCmd(fd, request);
        return;
    }
    if (request.method == "POST" && request.path == "/api/key") {
        serveApiKey(fd, request);
        return;
    }
    if (request.method == "POST" && request.path == "/push") {
        servePush(fd, request);
        return;
    }
    if (request.method == "POST" && request.path == "/upload") {
        serveUpload(fd, request);
        return;
    }
    replyError(fd, 404, "not found");
}

}  // namespace

SdShare& SdShare::instance() {
    static SdShare share;
    return share;
}

std::string SdShare::pin() {
    static std::mutex pinMutex;
    std::lock_guard<std::mutex> lock(pinMutex);
    auto& config = nxkit::Config::instance();
    const std::string stored = config.getString("share.pin", "");
    bool valid = stored.size() == 4;
    for (char c : stored)
        if (c < '0' || c > '9') valid = false;
    if (valid) return stored;

    // A share is never open: anyone on the LAN who guesses the address should
    // still need the PIN, so generate one instead of allowing an empty value.
    srand((unsigned)time(nullptr) ^ (unsigned)clock() ^ (unsigned)getpid());
    char buffer[8];
    snprintf(buffer, sizeof(buffer), "%04d", (int)(rand() % 10000));
    config.setString("share.pin", buffer);
    config.save();
    return buffer;
}

void SdShare::setPin(const std::string& value) {
    std::string digits;
    for (char c : value)
        if (c >= '0' && c <= '9') digits += c;
    // Keep the previous (or the generated default) PIN when the input is not
    // exactly four digits.
    if (digits.size() != 4) return;
    auto& config = nxkit::Config::instance();
    config.setString("share.pin", digits);
    config.save();
}

std::string SdShare::localAddress() {
    int fd = (int)::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return std::string();
    struct sockaddr_in target;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &target.sin_addr);
    // No packet is sent: connect() only resolves the local interface.
    if (::connect(fd, (struct sockaddr*)&target, sizeof(target)) != 0) {
        ::close(fd);
        return std::string();
    }
    struct sockaddr_in local;
    socklen_t length = sizeof(local);
    const bool ok = getsockname(fd, (struct sockaddr*)&local, &length) == 0;
    ::close(fd);
    if (!ok) return std::string();
    char text[INET_ADDRSTRLEN] = "";
    if (!inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text))) return std::string();
    return text;
}

bool SdShare::start(std::string& error) {
    // Generate the default PIN before the listener can answer anything.
    SdShare::pin();
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->listenFd >= 0) return true;
    {
        std::lock_guard<std::mutex> queueLock(this->queueMutex);
        this->stopping = false;
    }

#ifdef __SWITCH__
    // Reference counted; curl usually brought the service up already.
    socketInitializeDefault();
#endif

    int listener = -1;
    int port = 0;
    for (int i = 0; i < kPortTries && listener < 0; i++) {
        const int candidate = (int)::socket(AF_INET, SOCK_STREAM, 0);
        if (candidate < 0) break;
        int reuse = 1;
        ::setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        struct sockaddr_in address;
        memset(&address, 0, sizeof(address));
        address.sin_family = AF_INET;
        address.sin_port = htons((uint16_t)(kFirstPort + i));
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (::bind(candidate, (struct sockaddr*)&address, sizeof(address)) != 0 ||
            ::listen(candidate, 8) != 0) {
            ::close(candidate);
            continue;
        }
        listener = candidate;
        port = kFirstPort + i;
    }
    if (listener < 0) {
        error = "cloud/share/err_port";
        return false;
    }

    if (!this->workersStarted) {
        for (size_t i = 0; i < kWorkerCount; i++) spawnThread(&SdShare::workEntry, this);
        this->workersStarted = true;
    }

    this->listenFd = listener;
    this->listenPort = port;
    if (!spawnThread(&SdShare::acceptEntry, this)) {
        ::close(listener);
        this->listenFd = -1;
        this->listenPort = 0;
        error = "cloud/share/err_thread";
        return false;
    }
    TraceLog::instance().add("share: listen on " + std::to_string(port));
    return true;
}

void SdShare::stop() {
    {
        // Wakes the workers out of their wait so none of them is parked when
        // the process starts tearing the socket service down.
        std::lock_guard<std::mutex> lock(this->queueMutex);
        this->stopping = true;
    }
    this->queueReady.notify_all();

    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->listenFd >= 0) {
        ::shutdown(this->listenFd, SHUT_RDWR);
        ::close(this->listenFd);
        this->listenFd = -1;
        this->listenPort = 0;
    }
    // Unblocks recv() in the workers; they close the descriptor themselves.
    for (int fd : this->clients) ::shutdown(fd, SHUT_RDWR);
    TraceLog::instance().add("share: stopped");
}

bool SdShare::running() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->listenFd >= 0;
}

std::string SdShare::url() const {
    int port = 0;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        port = this->listenPort;
    }
    if (port <= 0) return std::string();
    const std::string address = localAddress();
    if (address.empty()) return std::string();
    return "http://" + address + ":" + std::to_string(port);
}

void* SdShare::acceptEntry(void* arg) {
    SdShare* share = static_cast<SdShare*>(arg);
    try {
        while (true) {
            int listener = -1;
            {
                std::lock_guard<std::mutex> lock(share->mutex);
                listener = share->listenFd;
            }
            if (listener < 0) break;

            const int client = (int)::accept(listener, nullptr, nullptr);
            if (client < 0) {
                if (errno == EINTR) continue;
                // A closed listener (stop) or a transient error: check the
                // state and either retry or leave.
                std::lock_guard<std::mutex> lock(share->mutex);
                if (share->listenFd < 0) break;
                ::usleep(20 * 1000);
                continue;
            }
#ifdef SO_NOSIGPIPE
            int noSignal = 1;
            ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &noSignal,
                         sizeof(noSignal));
#endif
            struct timeval timeout;
            timeout.tv_sec = kClientTimeoutSeconds;
            timeout.tv_usec = 0;
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout));
            ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout,
                         sizeof(timeout));

            {
                std::lock_guard<std::mutex> guard(share->mutex);
                share->clients.push_back(client);
            }

            bool queued = false;
            bool shuttingDown = false;
            {
                std::lock_guard<std::mutex> guard(share->queueMutex);
                shuttingDown = share->stopping;
                if (!shuttingDown && share->pending.size() < kMaxQueued) {
                    share->pending.push_back(client);
                    queued = true;
                }
            }
            if (shuttingDown) {
                {
                    std::lock_guard<std::mutex> guard(share->mutex);
                    auto& list = share->clients;
                    list.erase(std::remove(list.begin(), list.end(), client),
                               list.end());
                }
                ::close(client);
                break;
            }
            if (!queued) {
                replyError(client, 503, "too many requests");
                {
                    std::lock_guard<std::mutex> guard(share->mutex);
                    auto& list = share->clients;
                    list.erase(std::remove(list.begin(), list.end(), client),
                               list.end());
                }
                ::close(client);
                continue;
            }
            share->queueReady.notify_one();
        }
    } catch (...) {
    }
    return nullptr;
}

void* SdShare::workEntry(void* arg) {
    SdShare* share = static_cast<SdShare*>(arg);
    try {
        while (true) {
            int client = -1;
            {
                std::unique_lock<std::mutex> lock(share->queueMutex);
                share->queueReady.wait(lock, [share] {
                    return !share->pending.empty() || share->stopping;
                });
                if (share->pending.empty()) break;  // stop() woke us up
                client = share->pending.front();
                share->pending.erase(share->pending.begin());
            }
            try {
                serveClient(client);
            } catch (...) {
            }
            ::close(client);
            {
                std::lock_guard<std::mutex> guard(share->mutex);
                auto& list = share->clients;
                list.erase(std::remove(list.begin(), list.end(), client),
                           list.end());
            }
        }
    } catch (...) {
    }
    return nullptr;
}

}  // namespace cloud
