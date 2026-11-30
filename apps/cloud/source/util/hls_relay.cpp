//
// cloud: local HLS relay for Baidu's transcoded video.
//

#include "cloud/util/hls_relay.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "cpr/async.h"
#include "nxkit/http_client.hpp"

namespace cloud {

namespace {

/// How many fetched segments stay cached; at roughly 700 KiB each this is a
/// few megabytes, enough for a seek back and forth without refetching.
constexpr size_t kCacheSegments = 16;

void relayLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "hls[%lld]: %s\n", (long long)time(nullptr), line.c_str());
    fclose(file);
}

bool sendAll(int fd, const void* data, size_t length) {
    const char* bytes = (const char*)data;
    while (length > 0) {
        ssize_t sent = ::send(fd, bytes, length, 0);
        if (sent <= 0) return false;
        bytes += sent;
        length -= (size_t)sent;
    }
    return true;
}

std::string toLower(std::string value) {
    for (char& c : value)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return value;
}

/// Case-insensitive lookup of one header line in the raw request text.
std::string requestHeader(const std::string& request, const std::string& name) {
    std::string wanted = toLower(name) + ":";
    size_t start = 0;
    while (start < request.size()) {
        size_t end = request.find('\n', start);
        std::string line = request.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string lower = toLower(line);
        if (lower.compare(0, wanted.size(), wanted) == 0) {
            size_t value = lower.find_first_not_of(' ', wanted.size());
            return value == std::string::npos ? "" : line.substr(value);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}

bool parseRange(const std::string& value, uint64_t total, uint64_t* start,
                uint64_t* end) {
    if (total == 0) return false;
    std::string spec = toLower(value);
    size_t eq = spec.find('=');
    if (eq == std::string::npos) return false;
    spec = spec.substr(eq + 1);
    size_t dash = spec.find('-');
    if (dash == std::string::npos) return false;
    std::string first = spec.substr(0, dash);
    std::string second = spec.substr(dash + 1);
    if (first.empty()) {
        uint64_t count = (uint64_t)strtoull(second.c_str(), nullptr, 10);
        if (count == 0) return false;
        if (count > total) count = total;
        *start = total - count;
        *end = total - 1;
    } else {
        *start = (uint64_t)strtoull(first.c_str(), nullptr, 10);
        *end = second.empty() ? total - 1
                              : (uint64_t)strtoull(second.c_str(), nullptr, 10);
        if (*end >= total) *end = total - 1;
    }
    if (*start > *end) return false;
    return true;
}

}  // namespace

HlsRelay& HlsRelay::instance() {
    static HlsRelay relay;
    return relay;
}

bool HlsRelay::start() {
    if (this->started) return true;
#ifdef __SWITCH__
    // Reference counted; libcurl already brought the socket service up.
    socketInitializeDefault();
#endif
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, (sockaddr*)&address, sizeof(address)) < 0 ||
        ::listen(fd, 8) < 0) {
        ::close(fd);
        return false;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd, (sockaddr*)&address, &length) < 0) {
        ::close(fd);
        return false;
    }
    this->listenFd = fd;
    this->listenPort = ntohs(address.sin_port);
    // libnx's pthread_detach is a stub, so std::thread::detach() throws and
    // terminates the app. Keep a plain thread that lives until exit.
    pthread_t thread;
    if (pthread_create(&thread, nullptr, &HlsRelay::acceptEntry, this) != 0) {
        this->listenFd = -1;
        this->listenPort = 0;
        ::close(fd);
        return false;
    }
    this->started = true;
    return true;
}

void* HlsRelay::acceptEntry(void* arg) {
    static_cast<HlsRelay*>(arg)->acceptLoop();
    return nullptr;
}

std::string HlsRelay::serve(const std::vector<HlsPart>& parts,
                            const std::string& headers) {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->started && !this->start()) return "";

    auto entry = std::make_shared<Entry>();
    entry->headers = headers;
    // Allocated before the parts so every part can carry a unique id into the
    // segment cache.
    const int id = ++this->counter;
    for (const HlsPart& source : parts) {
        auto part = std::make_shared<Part>();
        part->id = ++this->partCounter;
        uint64_t offset = 0;
        for (const HlsSegment& segment : source.segments) {
            // A segment without a usable length would break every byte offset
            // after it, so the playlist is rejected rather than served wrong.
            if (segment.url.empty() || segment.length == 0) return "";
            part->offsets.push_back(offset);
            offset += segment.length;
            part->segments.push_back(segment);
        }
        if (part->segments.empty()) return "";
        part->size = offset;
        part->duration = source.duration;
        entry->parts.push_back(part);
    }
    if (entry->parts.empty()) return "";

    this->entries[id] = entry;
    // Old playlists are dead once the player moved on.
    while (this->entries.size() > 8) this->entries.erase(this->entries.begin());
    return "http://127.0.0.1:" + std::to_string(this->listenPort) + "/h/" +
           std::to_string(id) + "/list";
}

/// ffmpeg's concat demuxer opens each entry only when playback reaches it and
/// shifts the timestamps, which is the closest thing to an HLS client this
/// ffmpeg build has. The entries are the complete 10 second MP4s Baidu serves.
std::string HlsRelay::buildList(const Entry& entry, int id) const {
    const std::string base = "http://127.0.0.1:" +
                             std::to_string(this->listenPort) + "/h/" +
                             std::to_string(id) + "/";
    std::string list = "ffconcat version 1.0\n";
    char line[96];
    for (size_t i = 0; i < entry.parts.size(); i++) {
        list += "file " + base + std::to_string(i) + "\n";
        snprintf(line, sizeof(line), "duration %.3f\n",
                 entry.parts[i]->duration > 0 ? entry.parts[i]->duration : 10.0);
        list += line;
    }
    return list;
}

void HlsRelay::acceptLoop() {
    while (true) {
        int client = ::accept(this->listenFd, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }
        // One connection per pool task; a bare detached thread would crash on
        // the Switch before it ever runs.
        try {
            cpr::async([this, client] {
                try {
                    this->handle(client);
                } catch (...) {
                }
                ::close(client);
            });
        } catch (...) {
            ::close(client);
        }
    }
}

void HlsRelay::handle(int client) {
    std::string request;
    char buffer[2048];
    while (request.find("\r\n\r\n") == std::string::npos &&
           request.size() < 16384) {
        ssize_t got = ::recv(client, buffer, sizeof(buffer), 0);
        if (got <= 0) break;
        request.append(buffer, (size_t)got);
    }
    if (request.empty()) return;

    std::string method = request.substr(0, request.find(' '));
    size_t pathStart = request.find(' ');
    size_t pathEnd =
        pathStart == std::string::npos ? std::string::npos
                                       : request.find(' ', pathStart + 1);
    std::string path =
        (pathStart == std::string::npos || pathEnd == std::string::npos)
            ? std::string()
            : request.substr(pathStart + 1, pathEnd - pathStart - 1);

    std::shared_ptr<Entry> entry;
    std::string tail;
    int id = 0;
    if (path.rfind("/h/", 0) == 0) {
        id = atoi(path.c_str() + 3);
        size_t slash = path.find('/', 3);
        if (slash != std::string::npos) tail = path.substr(slash + 1);
        std::lock_guard<std::mutex> lock(this->mutex);
        auto it = this->entries.find(id);
        if (it != this->entries.end()) entry = it->second;
    }
    if (entry && tail == "list") {
        const std::string list = this->buildList(*entry, id);
        // ffmpeg probes seekability with a Range request on the stream it was
        // handed; answering 200 for it made mpv mark the whole timeline as
        // unseekable ("Cannot seek in this stream"), which broke both resume
        // and the progress bar.
        const std::string listRange = requestHeader(request, "Range");
        uint64_t start = 0;
        uint64_t end = list.size() - 1;
        bool ranged = false;
        if (!listRange.empty() && parseRange(listRange, list.size(), &start, &end))
            ranged = true;
        char head[320];
        if (ranged)
            snprintf(head, sizeof(head),
                     "HTTP/1.1 206 Partial Content\r\n"
                     "Content-Type: text/plain\r\n"
                     "Content-Range: bytes %llu-%llu/%llu\r\n"
                     "Content-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                     "Connection: close\r\n\r\n",
                     (unsigned long long)start, (unsigned long long)end,
                     (unsigned long long)list.size(),
                     (unsigned long long)(end - start + 1));
        else
            snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                     "Content-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                     "Connection: close\r\n\r\n",
                     (unsigned long long)list.size());
        std::string reply = head;
        if (method != "HEAD") reply += list.substr(start, end - start + 1);
        sendAll(client, reply.data(), reply.size());
        return;
    }
    size_t partIndex = tail.empty() ? 0 : (size_t)atoi(tail.c_str());
    if (!entry || partIndex >= entry->parts.size()) {
        const char* reply =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        sendAll(client, reply, strlen(reply));
        return;
    }

    const uint64_t total = entry->parts[partIndex]->size;
    const std::string range = requestHeader(request, "Range");
    uint64_t start = 0;
    uint64_t end = total - 1;
    bool ranged = false;
    if (!range.empty() && parseRange(range, total, &start, &end)) ranged = true;

    char head[512];
    if (ranged)
        snprintf(head, sizeof(head),
                 "HTTP/1.1 206 Partial Content\r\n"
                 "Content-Range: bytes %llu-%llu/%llu\r\n"
                 "Content-Length: %llu\r\n",
                 (unsigned long long)start, (unsigned long long)end,
                 (unsigned long long)total,
                 (unsigned long long)(end - start + 1));
    else
        snprintf(head, sizeof(head),
                 "HTTP/1.1 200 OK\r\nContent-Length: %llu\r\n",
                 (unsigned long long)(end - start + 1));
    std::string reply = head;
    reply +=
        "Content-Type: video/mp4\r\n"
        "Accept-Ranges: bytes\r\n"
        "Connection: close\r\n\r\n";
    if (!sendAll(client, reply.data(), reply.size())) return;
    if (method == "HEAD") return;
    relayLog("serve " + path + " range='" + range + "' " +
             std::to_string(start) + "-" + std::to_string(end) + " of " +
             std::to_string(total));
    this->streamRange(client, *entry, partIndex, start, end);
}

bool HlsRelay::segmentBytes(const Entry& entry, size_t partIndex,
                            size_t index, std::shared_ptr<std::string>* out) {
    const std::pair<int, size_t> key{entry.parts[partIndex]->id, index};
    {
        std::lock_guard<std::mutex> lock(this->cacheMutex);
        auto hit = this->cache.find(key);
        if (hit != this->cache.end()) {
            *out = hit->second;
            return true;
        }
    }
    const HlsSegment& segment = entry.parts[partIndex]->segments[index];
    nxkit::HttpClient client;
    client.setTimeout(30000);
    client.setHeaderBlock(entry.headers);
    nxkit::HttpResult result;
    try {
        result = client.get(segment.url, {}, 30000);
    } catch (...) {
        relayLog("segment " + std::to_string(index) + " threw");
        return false;
    }
    if (!result.ok || result.status < 200 || result.status >= 300 ||
        result.body.empty()) {
        relayLog("segment " + std::to_string(index) + " status=" +
                 std::to_string(result.status) + " error=" + result.error +
                 " body=" + result.body.substr(0, 120));
        return false;
    }
    auto bytes = std::make_shared<std::string>(std::move(result.body));
    {
        std::lock_guard<std::mutex> lock(this->cacheMutex);
        this->cache[key] = bytes;
        this->cacheOrder.push_back(key);
        while (this->cacheOrder.size() > kCacheSegments) {
            this->cache.erase(this->cacheOrder.front());
            this->cacheOrder.pop_front();
        }
    }
    *out = bytes;
    return true;
}

void HlsRelay::streamRange(int client, Entry& entry, size_t partIndex,
                           uint64_t start, uint64_t end) {
    const Part& part = *entry.parts[partIndex];
    // offsets is sorted, so the segment holding `start` is the one before the
    // first offset greater than it.
    auto found = std::upper_bound(part.offsets.begin(), part.offsets.end(), start);
    size_t index = found == part.offsets.begin()
                       ? 0
                       : (size_t)(found - part.offsets.begin()) - 1;
    uint64_t cursor = start;
    while (cursor <= end && index < part.segments.size()) {
        std::shared_ptr<std::string> data;
        if (!this->segmentBytes(entry, partIndex, index, &data) || !data) {
            relayLog("abort at " + std::to_string(cursor));
            return;
        }
        const uint64_t base = part.offsets[index];
        const uint64_t declared = part.segments[index].length;
        if (data->size() != declared) {
            relayLog("segment " + std::to_string(index) + " size " +
                     std::to_string(data->size()) + " != " +
                     std::to_string(declared));
            return;
        }
        const uint64_t localStart = cursor - base;
        const uint64_t want =
            std::min<uint64_t>(end - cursor + 1, declared - localStart);
        if (!sendAll(client, data->data() + localStart, (size_t)want)) {
            relayLog("client closed at " + std::to_string(cursor));
            return;
        }
        cursor += want;
        if (cursor >= base + declared) index++;
    }
    relayLog("done " + std::to_string(start) + "-" + std::to_string(end));
}

}  // namespace cloud
