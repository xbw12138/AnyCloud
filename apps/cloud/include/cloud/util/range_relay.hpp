//
// cloud: local range relay for CDNs that refuse open-ended ranges.
//

#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace cloud {

/// Baidu's download CDN answers 403 (31326, hitcode 104) when ffmpeg asks for
/// `Range: bytes=0-`, and also when no range is sent; only bounded ranges of
/// at most 4 MiB are served. This relay listens on 127.0.0.1 and rewrites every
/// incoming request into such bounded upstream ranges, so mpv can stream a
/// Baidu link unchanged from the player's point of view.
class RangeRelay {
public:
    static RangeRelay& instance();

    /// Registers `url` (+ provider header block) and returns the local URL to
    /// hand to mpv. Returns an empty string when the relay cannot start.
    std::string serve(const std::string& url, const std::string& headers,
                      uint64_t size);

    uint16_t port() const { return this->listenPort; }

private:
    RangeRelay() = default;
    ~RangeRelay() = default;

    struct Entry {
        std::string url;
        std::string headers;
        uint64_t size = 0;
    };

    bool start();
    void acceptLoop();
    static void* acceptEntry(void* arg);
    void handle(int client);
    /// Streams [start, end] to `client`, fetching at most 4 MiB at a time.
    void streamRange(int client, const Entry& entry, uint64_t start,
                     uint64_t end, bool headerOnly);
    /// Asks for the first byte to learn the total when the caller had no size.
    uint64_t probeSize(const Entry& entry);

    std::mutex mutex;
    std::map<int, Entry> entries;
    int counter = 0;
    int listenFd = -1;
    uint16_t listenPort = 0;
    bool started = false;
};

}  // namespace cloud
