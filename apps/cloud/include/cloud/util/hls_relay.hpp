//
// cloud: local HLS relay for Baidu's transcoded video.
//

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cloud {

/// One playlist entry. Baidu signs every segment URL, so the URL is used as it
/// came from the playlist and `length` is repeated from its `len` parameter.
struct HlsSegment {
    std::string url;
    uint64_t length = 0;
};

/// A run of segments between two #EXT-X-DISCONTINUITY markers. Baidu splits the
/// transcoded video into one such run per source file, and each run starts with
/// its own ftyp/moov, so a run is a complete standalone MP4.
struct HlsPart {
    std::vector<HlsSegment> segments;
    double duration = 0;
};

/// The Switch build of ffmpeg has no HLS demuxer and cannot continue from one
/// MP4 into the next. Each part is served over localhost as a normal seekable
/// MP4, and mpv's EDL demuxer chains them into one timeline.
class HlsRelay {
public:
    static HlsRelay& instance();

    /// Registers a playlist and returns the URL to hand to mpv: an `edl://`
    /// timeline when the video is split, the part URL when it is not. Empty
    /// when the playlist is unusable or the listener cannot start.
    std::string serve(const std::vector<HlsPart>& parts,
                      const std::string& headers);

    uint16_t port() const { return this->listenPort; }

private:
    struct Part {
        std::vector<HlsSegment> segments;
        std::vector<uint64_t> offsets;  // offsets[i]: first byte of segment i
        uint64_t size = 0;
        double duration = 0;
        /// Unique per part: every part of every playlist has its own part 0,
        /// so the segment cache must key on this and not on the part index.
        int id = 0;
    };

    struct Entry {
        std::vector<std::shared_ptr<Part>> parts;
        std::string headers;
    };

    bool start();
    void acceptLoop();
    static void* acceptEntry(void* arg);
    void handle(int client);
    std::string buildList(const Entry& entry, int id) const;
    void streamRange(int client, Entry& entry, size_t partIndex, uint64_t start,
                     uint64_t end);
    bool segmentBytes(const Entry& entry, size_t partIndex, size_t index,
                      std::shared_ptr<std::string>* out);

    std::mutex mutex;
    std::map<int, std::shared_ptr<Entry>> entries;
    int counter = 0;
    int partCounter = 0;
    int listenFd = -1;
    uint16_t listenPort = 0;
    bool started = false;

    /// A seek or a reconnect re-reads segments that were just fetched. The
    /// whole playlist shares one small cache so a 23 part video cannot grow it
    /// without bound. Keys are (part id, segment index).
    std::mutex cacheMutex;
    std::map<std::pair<int, size_t>, std::shared_ptr<std::string>> cache;
    std::deque<std::pair<int, size_t>> cacheOrder;
};

}  // namespace cloud
