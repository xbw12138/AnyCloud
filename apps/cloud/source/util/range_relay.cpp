//
// cloud: local range relay for CDNs that refuse open-ended ranges.
//

#include "cloud/util/range_relay.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "cpr/async.h"
#include "cpr/cpr.h"
#include "nxkit/http_client.hpp"

namespace cloud {

namespace {

/// Baidu serves at most 4 MiB for a single bounded range request; a quarter of
/// that keeps the first byte (and every seek) responsive on the ~80 KiB/s
/// these direct links are throttled to.
constexpr uint64_t kChunk = 1ULL * 1024ULL * 1024ULL;

/// Same on-device log the player uses; a silent relay is impossible to debug.
void relayLog(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "relay[%lld]: %s\n", (long long)time(nullptr), line.c_str());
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
        // "bytes=-N": the last N bytes.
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

/// "Cookie: a=b\r\nReferer: ..." -> header map, the same shape the providers
/// already hand to the player and the relays.
cpr::Header parseHeaderBlock(const std::string& block) {
    cpr::Header header;
    size_t pos = 0;
    while (pos < block.size()) {
        size_t end = block.find('\n', pos);
        if (end == std::string::npos) end = block.size();
        std::string line = block.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) continue;
        size_t value = line.find_first_not_of(' ', colon + 1);
        if (value != std::string::npos)
            header[line.substr(0, colon)] = line.substr(value);
    }
    return header;
}

}  // namespace

RangeRelay& RangeRelay::instance() {
    static RangeRelay relay;
    return relay;
}

bool RangeRelay::start() {
    if (this->started) return true;
#ifdef __SWITCH__
    // libcurl already brought the socket service up on most builds; this is
    // reference counted, so calling it again here is harmless.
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
    // terminates the whole app. Create a plain thread that lives until exit.
    pthread_t thread;
    if (pthread_create(&thread, nullptr, &RangeRelay::acceptEntry, this) != 0) {
        this->listenFd = -1;
        this->listenPort = 0;
        ::close(fd);
        return false;
    }
    this->started = true;
    return true;
}

void* RangeRelay::acceptEntry(void* arg) {
    static_cast<RangeRelay*>(arg)->acceptLoop();
    return nullptr;
}

std::string RangeRelay::serve(const std::string& url,
                              const std::string& headers, uint64_t size) {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->started && !this->start()) return "";
    int id = ++this->counter;
    this->entries[id] = Entry{url, headers, size};
    // Old links are dead anyway once the player moved on.
    while (this->entries.size() > 8) this->entries.erase(this->entries.begin());
    return "http://127.0.0.1:" + std::to_string(this->listenPort) + "/s/" +
           std::to_string(id);
}

void RangeRelay::acceptLoop() {
    while (true) {
        int client = ::accept(this->listenFd, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            break;
        }
        // One connection per cpr pool task; a bare detached thread would
        // crash on the Switch before it ever runs.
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

uint64_t RangeRelay::probeSize(const Entry& entry) {
    nxkit::HttpClient client;
    client.setHeaderBlock(entry.headers);
    client.setHeader("Range", "bytes=0-0");
    nxkit::HttpResult result;
    try {
        result = client.get(entry.url, {}, 60000);
    } catch (...) {
        return 0;
    }
    auto it = result.headers.find("content-range");
    if (it == result.headers.end()) return 0;
    size_t slash = it->second.find('/');
    if (slash == std::string::npos) return 0;
    return (uint64_t)strtoull(it->second.c_str() + slash + 1, nullptr, 10);
}

void RangeRelay::handle(int client) {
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

    Entry entry;
    bool found = false;
    if (path.rfind("/s/", 0) == 0) {
        int id = atoi(path.c_str() + 3);
        std::lock_guard<std::mutex> lock(this->mutex);
        auto it = this->entries.find(id);
        if (it != this->entries.end()) {
            entry = it->second;
            found = true;
        }
    }
    if (!found) {
        const char* reply =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        sendAll(client, reply, strlen(reply));
        return;
    }

    uint64_t total = entry.size;
    if (total == 0) total = this->probeSize(entry);
    if (total == 0) {
        const char* reply =
            "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        sendAll(client, reply, strlen(reply));
        return;
    }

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
        "Content-Type: application/octet-stream\r\n"
        "Accept-Ranges: bytes\r\n"
        "Connection: close\r\n\r\n";
    if (!sendAll(client, reply.data(), reply.size())) {
        relayLog("client write failed");
        return;
    }
    if (method == "HEAD") return;
    relayLog("serve " + path + " range='" + range + "' " +
             std::to_string(start) + "-" + std::to_string(end));
    this->streamRange(client, entry, start, end, false);
}

void RangeRelay::streamRange(int client, const Entry& entry, uint64_t start,
                             uint64_t end, bool headerOnly) {
    (void)headerOnly;
    uint64_t cursor = start;
    int chunks = 0;
    while (cursor <= end) {
        const uint64_t chunkEnd = std::min(cursor + kChunk - 1, end);
        const bool trace = chunks < 4;
        cpr::Header header = parseHeaderBlock(entry.headers);
        header["Range"] = "bytes=" + std::to_string(cursor) + "-" +
                          std::to_string(chunkEnd);
        // Baidu's CDN is throttled to about 80 KiB/s for these links, so one
        // bounded 4 MiB range takes the better part of a minute. Buffering it
        // before replying made the player give up on the socket long before
        // the first byte arrived; forward the body as curl receives it.
        uint64_t sent = 0;
        bool clientGone = false;
        cpr::Session session;
        session.SetUrl(cpr::Url{entry.url});
        session.SetHeader(header);
        session.SetRedirect(cpr::Redirect{true});
        session.SetTimeout(cpr::Timeout{300000});
        session.SetWriteCallback(cpr::WriteCallback{
            [client, &sent, &clientGone](std::string data, intptr_t) {
                if (!sendAll(client, data.data(), data.size())) {
                    clientGone = true;
                    return false;
                }
                sent += data.size();
                return true;
            }});
        nxkit::HttpClient::applyCaBundle(session);
        if (trace)
            relayLog("stream " + std::to_string(cursor) + "-" +
                     std::to_string(chunkEnd));
        cpr::Response response = session.Get();
        if (clientGone) {
            relayLog("client closed at " + std::to_string(cursor + sent));
            return;
        }
        if (response.status_code < 200 || response.status_code >= 300) {
            relayLog("upstream " + std::to_string(cursor) + "-" +
                     std::to_string(chunkEnd) + " status=" +
                     std::to_string(response.status_code) + " error=" +
                     response.error.message);
            return;
        }
        if (sent < chunkEnd - cursor + 1) {
            relayLog("short chunk at " + std::to_string(cursor) + " sent=" +
                     std::to_string(sent));
            return;
        }
        cursor = chunkEnd + 1;
        chunks++;
    }
    relayLog("done " + std::to_string(start) + "-" + std::to_string(end));
}

}  // namespace cloud
