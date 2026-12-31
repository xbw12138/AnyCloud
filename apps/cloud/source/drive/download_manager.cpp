//
// cloud: background file downloads to the local filesystem.
//

#include "cloud/drive/download_manager.hpp"

#include <cpr/async.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include <curl/curl.h>

#include <borealis.hpp>
#include <borealis/core/application.hpp>
#include <borealis/core/thread.hpp>
#include <nlohmann/json.hpp>

#include "cloud/drive/drive_manager.hpp"
#include "cloud/util/error_log.hpp"
#include "cloud/util/keep_awake.hpp"
#include "cloud/util/pro_util.hpp"
#include "cloud/util/trace_log.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

const char* kHistoryFileName = "downloads.json";

/// Finds the drive a stored task belongs to: by id first, then by the display
/// name recorded by older versions.
std::shared_ptr<DriveProvider> resolveProvider(const std::string& id,
                                               const std::string& name) {
    auto provider = DriveManager::instance().find(id);
    if (!provider) provider = DriveManager::instance().findByNameOrId(name);
    return provider;
}

}  // namespace

namespace {

std::string sanitizeName(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20) {
            out.push_back('_');
        } else if (c == '?' || c == '*' || c == '"' || c == '<' ||
                   c == '>' || c == '|') {
            // Characters FAT/exFAT reject; the SD card would fail to open.
            out.push_back('_');
        } else {
            out.push_back((char)c);
        }
    }
    // FAT also dislikes trailing dots and spaces.
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();
    // Keep well under the 255-byte filesystem component limit.
    if (out.size() > 180) {
        out.resize(180);
        while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80)
            out.pop_back();
        if (!out.empty() && (unsigned char)out.back() >= 0xC0) out.pop_back();
    }
    if (out.empty() || out == "." || out == "..") out = "download";
    return out;
}

/// ASCII-only fallback used when FatFs refuses the original name. Non-ASCII
/// bytes collapse into a single underscore so the extension stays readable.
std::string asciiName(const std::string& name) {
    std::string out;
    bool lastUnderscore = false;
    for (unsigned char c : name) {
        bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                       c == '-';
        if (allowed) {
            out.push_back((char)c);
            lastUnderscore = false;
        } else if (!lastUnderscore) {
            out.push_back('_');
            lastUnderscore = true;
        }
    }
    if (out.empty() || out == "." || out == "..") out = "download";
    // A fully non-ASCII title collapses into "_.mp4"; give it a real stem.
    size_t dot = out.find_last_of('.');
    std::string stem = dot == std::string::npos ? out : out.substr(0, dot);
    if (stem.find_first_not_of("_-") == std::string::npos)
        out = "download" + (dot == std::string::npos ? "" : out.substr(dot));
    if (out.size() > 80) {
        size_t mark = out.find_last_of('.');
        std::string ext =
            (mark != std::string::npos && out.size() - mark <= 10)
                ? out.substr(mark)
                : std::string();
        out = out.substr(0, 80 - ext.size()) + ext;
    }
    return out;
}

/// True when the name has any byte outside 7-bit ASCII.
bool hasNonAscii(const std::string& name) {
    for (unsigned char c : name)
        if (c >= 0x80) return true;
    return false;
}

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

bool pathExists(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0;
}

/// Size of a regular file, 0 when missing.
uint64_t fileSize(const std::string& path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return 0;
    return (uint64_t)info.st_size;
}

bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

std::string normalizeDirectory(const std::string& dir) {
    std::string out = dir;
    size_t first = out.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    out.erase(0, first);
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t' ||
                            out.back() == '\r' || out.back() == '\n'))
        out.pop_back();
#ifdef __SWITCH__
    if (out == "sdmc:") out = "sdmc:/";
#endif
    return out;
}

std::string uniquePath(const std::string& path) {
    if (!pathExists(path)) return path;
    size_t slash = path.find_last_of('/');
    std::string dir = slash == std::string::npos ? "" : path.substr(0, slash + 1);
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    std::string stem = dot == std::string::npos ? name : name.substr(0, dot);
    std::string ext = dot == std::string::npos ? "" : name.substr(dot);
    for (int i = 1; i < 10000; i++) {
        std::string candidate =
            dir + stem + " (" + std::to_string(i) + ")" + ext;
        if (!pathExists(candidate)) return candidate;
    }
    return path;
}

void makeDirs(const std::string& path) {
    if (path.empty()) return;
    std::string current;
    size_t start = 0;
    if (path[0] == '/') {
        current = "/";
        start = 1;
    }
    while (start < path.size()) {
        size_t slash = path.find('/', start);
        std::string part = path.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (!part.empty()) {
            current = current.empty() ? part : joinPath(current, part);
            mkdir(current.c_str(), 0777);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
}

/// Read/write pipeline used by every download, modelled after libhaze's
/// threaded_file_transfer: the network thread fills a ring of 1 MiB buffers
/// while a writer thread drains them to the SD card. A slow fwrite therefore
/// never stalls the socket, and the card keeps being fed while the next chunk
/// is still in flight.
class TransferPipeline {
public:
    explicit TransferPipeline(FILE* file) : file(file) {
        this->writer = std::thread([this] { this->writerLoop(); });
    }

    /// Never leaves a joinable thread behind, even when the transfer is
    /// abandoned before finish() (cpr throws, early return, ...).
    ~TransferPipeline() {
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            this->stopping = true;
        }
        this->filled.notify_all();
        if (this->writer.joinable()) this->writer.join();
    }

    /// Producer side. Returns false once a write failed, which aborts the
    /// transfer through the curl write callback.
    bool write(const std::string& data) {
        this->pending.append(data);
        if (this->pending.size() < kChunkSize) return true;
        return this->flush();
    }

    /// Producer side, after the last byte: flushes the tail and joins.
    bool finish() {
        bool ok = this->flush();
        {
            std::lock_guard<std::mutex> lock(this->mutex);
            this->stopping = true;
        }
        this->filled.notify_all();
        if (this->writer.joinable()) this->writer.join();
        return ok && !this->failed();
    }

    std::string errorText() {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->errorMessage;
    }

private:
    static constexpr size_t kChunkSize = 1024 * 1024;
    static constexpr size_t kBuffers = 4;

    bool failed() {
        std::lock_guard<std::mutex> lock(this->mutex);
        return this->error;
    }

    bool flush() {
        if (this->pending.empty()) return !this->failed();
        std::unique_lock<std::mutex> lock(this->mutex);
        this->space.wait(lock, [this] {
            return this->queue.size() < kBuffers || this->stopping || this->error;
        });
        if (this->error) return false;
        std::string chunk;
        chunk.swap(this->pending);
        this->queue.push_back(std::move(chunk));
        lock.unlock();
        this->filled.notify_one();
        return true;
    }

    void writerLoop() {
        std::string chunk;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(this->mutex);
                this->filled.wait(lock, [this] {
                    return !this->queue.empty() || this->stopping || this->error;
                });
                if (this->queue.empty()) {
                    if (this->stopping || this->error) break;
                    continue;
                }
                chunk = std::move(this->queue.front());
                this->queue.pop_front();
            }
            this->space.notify_one();

            if (chunk.empty()) continue;
            if (fwrite(chunk.data(), 1, chunk.size(), this->file) != chunk.size()) {
                std::string reason = strerror(errno);
                {
                    std::lock_guard<std::mutex> lock(this->mutex);
                    this->error = true;
                    this->errorMessage = "write failed: " + reason;
                }
                this->space.notify_all();
                this->filled.notify_all();
                break;
            }
        }
    }

    FILE* file = nullptr;
    std::thread writer;
    std::mutex mutex;
    /// Producer waits here while both buffers are full.
    std::condition_variable space;
    /// Writer waits here while no buffered data is available.
    std::condition_variable filled;
    std::deque<std::string> queue;
    std::string pending;
    bool stopping = false;
    bool error = false;
    std::string errorMessage;
};

// -----------------------------------------------------------------------------
// Resume state
// -----------------------------------------------------------------------------

// A download writes into "<name>.part" and is renamed only when every byte of
// it has arrived, so a half finished file never looks complete in the browser.
// The part file is preallocated to the full size, which means its size says
// nothing about what is really on the card: a small json next to it records how
// many bytes each ranged connection has stored, so an interrupted transfer
// continues from there instead of starting over.

std::string partPathFor(const std::string& dest) { return dest + ".part"; }
std::string resumePathFor(const std::string& dest) { return dest + ".part.json"; }

bool hasResumePart(const std::string& dest) {
    return !dest.empty() && pathExists(partPathFor(dest));
}

struct ResumeInfo {
    uint64_t total = 0;
    std::vector<uint64_t> segments;
};

ResumeInfo loadResumeInfo(const std::string& dest) {
    ResumeInfo info;
    std::ifstream in(resumePathFor(dest));
    if (!in) return info;
    nlohmann::json root = nlohmann::json::parse(in, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return info;
    info.total = root.value("total", (uint64_t)0);
    if (root.contains("segments") && root["segments"].is_array())
        for (const auto& item : root["segments"])
            info.segments.push_back(item.is_number() ? item.get<uint64_t>() : 0);
    return info;
}

void saveResumeInfo(const std::string& dest, uint64_t total,
                    const std::vector<uint64_t>& segments) {
    const std::string path = resumePathFor(dest);
    const std::string temp = path + ".tmp";
    nlohmann::json root;
    root["total"] = total;
    root["segments"] = segments;
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out) return;
        out << root.dump();
        out.flush();
        if (!out) return;
    }
    // FatFs refuses rename onto an existing name.
    unlink(path.c_str());
    rename(temp.c_str(), path.c_str());
}

/// Removes the state only: used once the part file has been renamed.
void dropResumeInfo(const std::string& dest) {
    unlink(resumePathFor(dest).c_str());
}

/// Discards both the state and the partial data.
void dropPartialDownload(const std::string& dest) {
    if (dest.empty()) return;
    unlink(partPathFor(dest).c_str());
    unlink(resumePathFor(dest).c_str());
}

/// 删掉一条记录在卡上的全部痕迹：.state（overlay 读的就是它）、.cancel、
/// .ranges、.part 与 .part.N。应用内清掉记录而卡上留着 .state 的话，overlay 会
/// 一直把那条已中断展示在那儿 —— 用户正是在面板里问「怎么删除」。
void dropRecordFiles(uint64_t id) {
    const std::string base = "sdmc:/anycloud/downloads/" + std::to_string(id);
    for (const char* ext : {".state", ".cancel", ".ranges", ".part"})
        unlink((base + ext).c_str());
    for (int i = 0; i < 4; i++)
        unlink((base + ".part." + std::to_string(i)).c_str());
}

/// 成品落地之后，把那份 .part 连同它的续传记录一起删掉。
///
/// 「取消」是故意保留 .part 的 —— 重试要靠它接着下。可一旦同名成品就躺在旁边，
/// 这条规则已经不成立了：没有人会再来读那份 part。真机上留过一个 238 MB 的
/// (5).mov.part，和已经下好的 (5).mov 一模一样大，白占着卡。
///
/// 只在成品确实存在时才删 —— 半成品状态下它还是续传点。
void dropStalePart(const std::string& dest) {
    if (dest.empty() || fileSize(dest) == 0) return;
    dropPartialDownload(dest);
}

bool commitPart(const std::string& dest) {
    const std::string part = partPathFor(dest);
    if (fileSize(part) == 0) return false;
    unlink(dest.c_str());
    if (rename(part.c_str(), dest.c_str()) != 0) return false;
    dropResumeInfo(dest);
    return true;
}

// -----------------------------------------------------------------------------
// Parallel range download
// -----------------------------------------------------------------------------

// A single TLS stream from the console tops out around 2 MB/s (TCP window /
// per-flow limit) while the link itself and the SD card are several times
// faster. Files are therefore fetched through a few ranged connections that
// write disjoint regions of one preallocated file; the card still sees large
// sequential 1 MiB writes per connection.
constexpr int kRangeConnections = 4;
constexpr uint64_t kRangeMinTotal = 32ull * 1024 * 1024;
/// Baidu's PCS CDN only answers bounded ranges of up to 4 MiB per request;
/// larger ranges are not served. Other drives take whole segments at once.
constexpr uint64_t kBaiduRangeMax = 4ull * 1024 * 1024;
constexpr size_t kRangeChunkSize = 1024 * 1024;
/// Retries per connection, each one asking only for the bytes still missing.
constexpr int kSegmentAttempts = 4;
/// Whole passes over the file; a later pass resumes what the first one stored.
constexpr int kRangePasses = 2;

struct RangeResult {
    /// False when the server does not support ranges or the file is small:
    /// the caller then falls back to the plain single-stream download.
    bool attempted = false;
    bool ok = false;
    uint64_t total = 0;
    /// Bytes actually on the card after the attempt.
    uint64_t stored = 0;
    std::string error;
};

void applyCurlTls(CURL* curl) {
#ifdef __SWITCH__
    // Same as the cpr path below: the console has no usable trust store.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
#else
    // libcurl falls back to the system trust store on desktop.
    (void)curl;
#endif
}

curl_slist* buildCurlHeaders(const std::string& block) {
    curl_slist* list = nullptr;
    size_t start = 0;
    while (start < block.size()) {
        size_t end = block.find('\n', start);
        std::string line = block.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) list = curl_slist_append(list, line.c_str());
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return list;
}

struct RangeContext {
    /// Shared by every connection. The FS service takes the write offset from
    /// the newlib FILE position, so one handle is kept and seek+write pairs are
    /// serialised (the seek itself is only a local offset update).
    FILE* file = nullptr;
    std::mutex* fileMutex = nullptr;
    /// Offset of this range in the file.
    uint64_t start = 0;
    /// Bytes this range is expected to deliver.
    uint64_t expected = 0;
    /// Bytes already written to the file.
    uint64_t flushed = 0;
    /// Bytes accepted from the network (written + buffered tail).
    uint64_t accepted = 0;
    std::string pending;
    std::string error;
    /// Last HTTP status seen for this request (redirects overwrite it).
    long status = 0;
    /// First bytes of a non-2xx body, kept for the log instead of the card.
    std::string errorBody;
    uint64_t total = 0;
    std::atomic<uint64_t>* received = nullptr;
    std::atomic<bool>* abort = nullptr;
    /// Absolute offset of this connection's first byte inside its own segment,
    /// so the resume file always sees "segment start + flushed".
    uint64_t segmentBase = 0;
    /// Bytes of this segment stored so far; shared with the resume writer.
    std::atomic<uint64_t>* segmentStored = nullptr;
    const std::function<bool()>* cancelled = nullptr;
    const std::function<void(uint64_t, uint64_t)>* report = nullptr;
    /// Throttled resume-state writer, called from the progress callback.
    const std::function<void()>* persist = nullptr;
    std::chrono::steady_clock::time_point lastReport;
};

/// Writes the buffered tail at this connection's current offset.
bool flushRange(RangeContext* ctx) {
    if (ctx->pending.empty()) return true;
    size_t size = ctx->pending.size();
    std::lock_guard<std::mutex> lock(*ctx->fileMutex);
    if (fseeko(ctx->file, (off_t)(ctx->start + ctx->flushed), SEEK_SET) != 0) {
        ctx->error = "cannot seek destination file";
        return false;
    }
    if (fwrite(ctx->pending.data(), 1, size, ctx->file) != size) {
        ctx->error = "write failed";
        return false;
    }
    ctx->flushed += size;
    if (ctx->segmentStored)
        ctx->segmentStored->store(ctx->segmentBase + ctx->flushed,
                                  std::memory_order_relaxed);
    ctx->pending.clear();
    return true;
}

size_t rangeHeader(char* buffer, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<RangeContext*>(userdata);
    size_t bytes = size * nmemb;
    std::string line(buffer, bytes);
    if (line.rfind("HTTP/", 0) == 0) {
        size_t space = line.find(' ');
        if (space != std::string::npos)
            ctx->status = strtol(line.c_str() + space + 1, nullptr, 10);
    }
    return bytes;
}

size_t rangeWrite(char* data, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<RangeContext*>(userdata);
    size_t bytes = size * nmemb;
    if (ctx->abort->load() || (*ctx->cancelled)()) {
        ctx->abort->store(true);
        return 0;
    }
    // A 4xx/5xx body is a short error document, not file data. Keep a prefix
    // for the log and never write it at the requested file offset: doing so
    // made a refused request look like slow progress and corrupted the part.
    if (ctx->status != 0 && ctx->status != 200 && ctx->status != 206) {
        if (ctx->errorBody.size() < 200) {
            size_t take = std::min(bytes, (size_t)200 - ctx->errorBody.size());
            ctx->errorBody.append(data, take);
        }
        return bytes;
    }
    // A body larger than the requested range means the server ignored Range
    // and is sending the whole file; stop before writing it at a wrong offset.
    if (bytes > ctx->expected - ctx->accepted) {
        ctx->abort->store(true);
        return 0;
    }
    ctx->pending.append(data, bytes);
    ctx->accepted += bytes;
    ctx->received->fetch_add(bytes, std::memory_order_relaxed);
    // Batch to 1 MiB so the card sees large sequential writes despite the
    // 16 KiB curl records.
    if (ctx->pending.size() >= kRangeChunkSize && !flushRange(ctx)) {
        ctx->abort->store(true);
        return 0;
    }
    return bytes;
}

int rangeProgress(void* userdata, curl_off_t, curl_off_t, curl_off_t,
                  curl_off_t) {
    auto* ctx = static_cast<RangeContext*>(userdata);
    for (;;) {
        if ((*ctx->cancelled)() || ctx->abort->load()) return 1;
        if (brls::Application::isWindowFocused()) break;
        // System menu in front: stop reading, like the single-stream path.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    auto now = std::chrono::steady_clock::now();
    if (now - ctx->lastReport >= std::chrono::milliseconds(200)) {
        ctx->lastReport = now;
        // A retried connection may have counted bytes it then failed to store,
        // so never report more than the file holds.
        (*ctx->report)(
            std::min(ctx->received->load(std::memory_order_relaxed), ctx->total),
            ctx->total);
        if (ctx->persist) (*ctx->persist)();
    }
    return 0;
}

struct RangeProbe {
    uint64_t total = 0;
    bool ranged = false;
};

size_t rangeProbeHeader(char* buffer, size_t size, size_t nmemb,
                        void* userdata) {
    auto* probe = static_cast<RangeProbe*>(userdata);
    size_t bytes = size * nmemb;
    std::string line(buffer, bytes);
    if (line.size() > 14) {
        bool match = true;
        const char* key = "content-range:";
        for (size_t i = 0; i < 14 && match; i++)
            match = ::tolower((unsigned char)line[i]) == key[i];
        if (match) {
            size_t slash = line.find('/');
            if (slash != std::string::npos) {
                long long total = atoll(line.c_str() + slash + 1);
                if (total > 0) {
                    probe->total = (uint64_t)total;
                    probe->ranged = true;
                }
            }
        }
    }
    return bytes;
}

size_t rangeDiscard(char*, size_t size, size_t nmemb, void*) {
    return size * nmemb;
}

/// Host part of a url, safe to write to a log: the signed query is dropped.
std::string urlHost(const std::string& url) {
    const size_t scheme = url.find("://");
    const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
    size_t end = url.find_first_of("/?#", start);
    if (end == std::string::npos) end = url.size();
    return url.substr(start, end - start);
}

/// One byte range request: returns empty on success, else a short reason.
/// `stored` receives the bytes this call managed to put on the card, also when
/// it fails part way, so the caller can retry only the remainder.
std::string runRange(const std::string& url, const std::string& headerBlock,
                     FILE* file, std::mutex* fileMutex, uint64_t start,
                     uint64_t length, uint64_t total,
                     std::atomic<uint64_t>* received,
                     std::atomic<bool>* abort,
                     const std::function<bool()>& cancelled,
                     const std::function<void(uint64_t, uint64_t)>& report,
                     uint64_t* stored,
                     std::atomic<uint64_t>* segmentStored, uint64_t segmentBase,
                     const std::function<void()>* persist) {
    RangeContext ctx;
    ctx.file = file;
    ctx.fileMutex = fileMutex;
    ctx.start = start;
    ctx.expected = length;
    ctx.total = total;
    ctx.received = received;
    ctx.abort = abort;
    ctx.segmentBase = segmentBase;
    ctx.segmentStored = segmentStored;
    ctx.persist = persist;
    ctx.cancelled = &cancelled;
    ctx.report = &report;
    ctx.lastReport = std::chrono::steady_clock::now();

    CURL* curl = curl_easy_init();
    if (!curl) return "cannot init http";
    curl_slist* list = buildCurlHeaders(headerBlock);
    std::string range =
        std::to_string(start) + "-" + std::to_string(start + length - 1);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_RANGE, range.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    // 卡住的连接要有尽头。LOW_SPEED 是「连续 30 秒一个字节都没进来就认输」，不
    // 是总时长上限 —— 大文件该下多久就下多久。没有它的话，一条停住的连接把线程
    // 池里的线程占死，退出时 join 它就一直转圈（真机上「按 X 关应用转很久的
    // 圈」）。
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, rangeHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, rangeWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, rangeProgress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    applyCurlTls(curl);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    char* effective = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    const std::string effectiveUrl = effective ? std::string(effective) : url;
    curl_slist_free_all(list);
    curl_easy_cleanup(curl);

    // Report a refused request as such before looking at the stored byte
    // count: the 4xx body was deliberately not written to the card.
    const long http = status ? status : ctx.status;
    if (http != 0 && http != 200 && http != 206) {
        std::string body = ctx.errorBody;
        for (char& c : body)
            if (c == '\n' || c == '\r') c = ' ';
        return "range http " + std::to_string(http) +
               " host=" + urlHost(effectiveUrl) +
               " body=" + body.substr(0, 160);
    }
    bool complete = flushRange(&ctx) && ctx.flushed == length;
    if (stored) *stored = ctx.flushed;
    if (!complete)
        return ctx.error.empty() ? "incomplete range download" : ctx.error;
    if (rc != CURLE_OK)
        return std::string("range failed: ") + curl_easy_strerror(rc);
    if (status != 206 && status != 200)
        return "range http " + std::to_string(status);
    return "";
}

/// Asks for `bytes=0-0` first. Returns the total size only when the CDN
/// answers 206 with a Content-Range, i.e. when ranges are really honoured.
bool probeRanges(const std::string& url, const std::string& headerBlock,
                 uint64_t* total) {
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    curl_slist* list = buildCurlHeaders(headerBlock);
    RangeProbe probe;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, rangeProbeHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &probe);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, rangeDiscard);
    applyCurlTls(curl);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(list);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK || status != 206 || !probe.ranged) return false;
    *total = probe.total;
    return true;
}

namespace {

/// Transfers pick their path silently; the decisions are mirrored into a small
/// log so a report about speed or restarts can be traced to one of them.
void downloadLog(const std::string& line) {
    const std::string path = nxkit::dataPath("download.log");
    FILE* file = fopen(path.c_str(), "a");
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fclose(file);
}

/// Baidu's direct links are served by its PCS CDN. Keep this check in one
/// place: the download path treats these hosts differently from every other
/// drive.
bool isBaiduHost(const std::string& url) {
    return url.find("baidupcs.com") != std::string::npos ||
           url.find("pcs.baidu.com") != std::string::npos;
}

/// Drives whose CDN links reliably answer byte ranges with several parallel
/// connections. Every other host is still probed at run time and served by a
/// single ranged connection, which keeps resume working there too.
int preferredConnections(const std::string& url) {
    // The SMB bridge does answer byte ranges, but every extra connection means
    // another concurrent smb2_init_context(): libsmb2's allocator is global and
    // not thread safe, and four parallel streams corrupted the heap within ten
    // seconds of playback. SMB therefore stays on one connection.
    if (url.find("quark.cn") != std::string::npos || isBaiduHost(url)) return 4;
    return 1;
}

}  // namespace

RangeResult downloadRanges(
    const std::string& url, const std::string& headerBlock,
    const std::string& path,
    const std::function<void(uint64_t, uint64_t)>& report,
    const std::function<bool()>& cancelled, int connections,
    uint64_t knownTotal = 0) {
    RangeResult result;
    if (connections < 1) connections = 1;
    uint64_t total = 0;
    const bool baidu = isBaiduHost(url);
    bool ranged;
    if (baidu && knownTotal > 0) {
        // The player's one-byte probe can be refused by a CDN node while the
        // bounded range requests themselves still work. When the size is
        // already known from the directory listing, trust it and skip the
        // probe for Baidu links.
        total = knownTotal;
        ranged = true;
        downloadLog("range-trust host=" + urlHost(url) + " total=" +
                    std::to_string(total) + " (probe skipped)");
        downloadLog("range-headers host=" + urlHost(url) + " hdrLen=" +
                    std::to_string(headerBlock.size()) + " cookie=" +
                    (headerBlock.find("Cookie:") != std::string::npos ? "1"
                                                                     : "0"));
    } else {
        ranged = probeRanges(url, headerBlock, &total);
        if (!ranged) {
            downloadLog("probe-detail host=" + urlHost(url) + " total=" +
                        std::to_string(total) + " cookie=" +
                        (headerBlock.find("Cookie:") != std::string::npos ? "1"
                                                                         : "0") +
                        " hdrLen=" + std::to_string(headerBlock.size()));
        }
    }
    // Baidu's PCS CDN rejects the open-ended GET used by the single-stream
    // fallback with 403, but answers bounded Range requests. Keep those links
    // on the range engine even below the size that justifies four connections;
    // every other drive keeps the old threshold and the plain fallback.
    if (!ranged || total == 0 || (total < kRangeMinTotal && !baidu)) {
        downloadLog("probe-failed host=" + urlHost(url) +
                    " total=" + std::to_string(total));
        return result;  // caller falls back to one stream
    }
    if (total < kRangeMinTotal)
        downloadLog("range-small host=" + urlHost(url) + " total=" +
                    std::to_string(total) + " using bounded ranges");
    // A small Baidu file used to be one sequential request. Keep it on a single
    // connection so the CDN does not see four parallel range requests for a
    // 10 MB file; the 4 MiB cap is applied per request below.
    if (baidu && total < kRangeMinTotal && connections > 1) connections = 1;

    const std::string part = partPathFor(path);
    // Resume only when the state and the part file belong together: same
    // total size, same connection count, and the preallocated part still there.
    std::vector<uint64_t> segments((size_t)connections, 0);
    bool resuming = false;
    {
        const ResumeInfo info = loadResumeInfo(path);
        if (info.total == total &&
            info.segments.size() == (size_t)connections &&
            fileSize(part) == total) {
            segments = info.segments;
            resuming = true;
        }
    }
    if (resuming) {
        FILE* head = fopen(part.c_str(), "rb");
        if (head) {
            char text[160] = {};
            size_t n = fread(text, 1, sizeof(text) - 1, head);
            fclose(head);
            const std::string prefix(text, n);
            if (prefix.find("error_code") != std::string::npos ||
                prefix.find("user is not authorized") != std::string::npos) {
                // An older build wrote a CDN error page at offset 0 and
                // recorded it as progress; those bytes are not file data.
                resuming = false;
                segments.assign((size_t)connections, 0);
            }
        }
    }
    downloadLog("range host=" + urlHost(url) + " total=" +
                std::to_string(total) +
                " conn=" + std::to_string(connections) +
                " part=" + std::to_string(fileSize(part)) +
                " state=" + std::to_string(fileSize(resumePathFor(path))) +
                " resume=" + std::to_string(resuming));

    // One handle, preallocated to the full size; the connections then only
    // overwrite their own byte ranges. Reusing the very same handle avoids
    // reopening (and re-locking) the file for every connection. Until the
    // reservation succeeds this is not a range download yet, so the result
    // stays "not attempted" and the caller keeps its single-stream fallback.
    FILE* file = fopen(part.c_str(), resuming ? "r+b" : "w+b");
    if (!file) return RangeResult{};
    setvbuf(file, nullptr, _IONBF, 0);
    if (!resuming) {
        bool reserved = fseeko(file, (off_t)(total - 1), SEEK_SET) == 0 &&
                        fputc(0, file) != EOF && fflush(file) == 0;
        if (!reserved) {
            fclose(file);
            return RangeResult{};
        }
    }

    result.attempted = true;
    result.total = total;

    std::unique_ptr<std::atomic<uint64_t>[]> stored(
        new std::atomic<uint64_t>[(size_t)connections]);
    std::atomic<uint64_t> received{0};
    for (int i = 0; i < connections; i++) {
        stored[(size_t)i].store(segments[(size_t)i]);
        received.fetch_add(segments[(size_t)i], std::memory_order_relaxed);
    }
    std::atomic<bool> abort{false};
    std::mutex fileMutex;
    std::mutex stateMutex;
    auto lastSave = std::chrono::steady_clock::now();

    auto persist = [&](bool force) {
        std::unique_lock<std::mutex> lock(stateMutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - lastSave < std::chrono::seconds(1)) return;
        lastSave = now;
        std::vector<uint64_t> snapshot((size_t)connections);
        for (int i = 0; i < connections; i++)
            snapshot[(size_t)i] = stored[(size_t)i].load();
        saveResumeInfo(path, total, snapshot);
    };
    std::function<void()> persistThrottled = [&persist] { persist(false); };

    uint64_t chunk = total / (uint64_t)connections;
    report(received.load(std::memory_order_relaxed), total);

    std::vector<std::thread> threads;
    std::vector<std::string> errors((size_t)connections);
    threads.reserve((size_t)connections);
    for (int i = 0; i < connections; i++) {
        uint64_t start = chunk * (uint64_t)i;
        uint64_t length =
            i == connections - 1 ? total - start : chunk;
        threads.emplace_back([&, i, start, length] {
            uint64_t done = std::min(stored[(size_t)i].load(), length);
            // Baidu needs one request per 4 MiB, so a segment larger than that
            // takes several requests. A successful request therefore only
            // advances `done`; the retry budget counts failures.
            const uint64_t cap = baidu ? kBaiduRangeMax : 0;
            int fails = 0;
            while (done < length && fails < kSegmentAttempts) {
                if (abort.load() || cancelled()) return;
                uint64_t written = 0;
                uint64_t want = length - done;
                if (cap && want > cap) want = cap;
                std::string error =
                    runRange(url, headerBlock, file, &fileMutex, start + done,
                             want, total, &received, &abort, cancelled,
                             report, &written, &stored[(size_t)i], done,
                             &persistThrottled);
                done += written;
                if (error.empty()) {
                    // This request stored everything it asked for; for a
                    // capped host there may be another chunk left.
                    if (done >= length) errors[(size_t)i].clear();
                    continue;
                }
                errors[(size_t)i] = error;
                downloadLog("seg " + std::to_string(i) + " off=" +
                            std::to_string(start + done - written) + " need=" +
                            std::to_string(length - done) + " got=" +
                            std::to_string(written) + " err=" + error);
                // A broken destination or an expired url will not get better by
                // asking again: stop the other connections too.
                const bool cardError =
                    error.find("write failed") != std::string::npos ||
                    error.find("destination file") != std::string::npos;
                const bool refused =
                    error.compare(0, 11, "range http ") == 0 &&
                    error.size() > 11 && (error[11] == '4' || error[11] == '5');
                if (cardError || refused) {
                    abort.store(true);
                    return;
                }
                if (cancelled()) return;
                fails++;
                // Back off a little so a flaky CDN gets a fresh connection
                // instead of a hot retry loop.
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(400 * fails));
            }
            if (done >= length) {
                errors[(size_t)i].clear();
            } else if (errors[(size_t)i].empty()) {
                errors[(size_t)i] = "incomplete range download";
            }
        });
    }
    for (auto& thread : threads) thread.join();
    persist(true);
    bool flushed = fflush(file) == 0;
    fclose(file);
    if (!flushed) {
        result.error = "write failed";
        return result;
    }

    // A connection is only done once its whole segment is on the card. The
    // part file stays either way: the next pass — or the next session — only
    // asks for the bytes still missing. This runs before the cancel check so a
    // stopped transfer still reports what it stored, which is what decides
    // whether the part file is worth keeping.
    bool complete = true;
    const std::string* firstError = nullptr;
    for (int i = 0; i < connections; i++) {
        uint64_t start = chunk * (uint64_t)i;
        uint64_t length = i == connections - 1 ? total - start : chunk;
        const uint64_t have = std::min(stored[(size_t)i].load(), length);
        result.stored += have;
        if (have < length) complete = false;
        if (!firstError && !errors[(size_t)i].empty())
            firstError = &errors[(size_t)i];
    }
    downloadLog("range-end host=" + urlHost(url) + " stored=" +
                std::to_string(result.stored) + "/" + std::to_string(total) +
                " err=" + (firstError ? *firstError : std::string("none")));
    if (!complete) {
        if (cancelled())
            result.error = "cancelled";
        else
            result.error = firstError ? *firstError
                                      : std::string("incomplete range download");
        return result;
    }
    result.ok = true;
    report(total, total);
    return result;
}

cpr::Header parseHeaders(const std::string& block) {
    cpr::Header headers;
    size_t start = 0;
    while (start < block.size()) {
        size_t end = block.find('\n', start);
        std::string line = block.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string name = line.substr(0, colon);
            std::string value = line.substr(colon + 1);
            size_t first = value.find_first_not_of(' ');
            if (first != std::string::npos) value = value.substr(first);
            name.erase(0, name.find_first_not_of(' '));
            name.erase(name.find_last_not_of(' ') + 1);
            if (!name.empty()) headers[name] = value;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return headers;
}

}  // namespace

DownloadManager& DownloadManager::instance() {
    static DownloadManager manager;
    return manager;
}

DownloadManager::DownloadManager() { this->loadHistory(); }

void DownloadManager::loadHistory() {
    std::ifstream in(nxkit::dataPath(kHistoryFileName));
    if (!in) return;

    nlohmann::json root = nlohmann::json::parse(in, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return;

    std::lock_guard<std::mutex> lock(this->mutex);
    for (const auto& item : root) {
        if (!item.is_object()) continue;

        auto state = std::make_shared<TaskState>();
        state->name = item.value("name", std::string());
        state->provider = item.value("provider", std::string());
        state->providerId = item.value("provider_id", std::string());
        state->directory = item.value("directory", std::string());
        state->path = item.value("path", std::string());
        state->error = item.value("error", std::string());
        state->kind = item.value("kind", 0) == 1 ? TransferKind::Upload
                                                 : TransferKind::Download;
        state->viaModule = item.value("via_module", false);
        state->localPath = item.value("local_path", std::string());
        state->parentId = item.value("parent_id", std::string());
        if (state->name.empty()) continue;

        int raw = item.value("state", (int)DownloadState::Failed);
        if (raw < (int)DownloadState::Queued ||
            raw > (int)DownloadState::Cancelled)
            raw = (int)DownloadState::Failed;
        state->state = (DownloadState)raw;
        state->received = item.value("received", (uint64_t)0);
        state->total = item.value("total", (uint64_t)0);
        state->file.id = item.value("file_id", std::string());
        // A record whose part file is still on the card can be resumed, so the
        // provider is looked up again instead of leaving it dead in the list.
        if (state->kind == TransferKind::Download && !state->file.id.empty())
            state->providerRef =
                resolveProvider(state->providerId, state->provider);
        state->cancelled.store(true);
        // id 要用回来的那个，不能重新发号。卡上的 <id>.part / <id>.part.N /
        // <id>.ranges / <id>.state 全是按它存的：换了号，模块就找不到续传点而
        // 从头再下，overlay 那一条也永远等不到人来更新它 —— 表现就是「中断的
        // 那条一直停在中断，重试反而多出一条新的」。
        const uint64_t storedId = item.value("id", (uint64_t)0);
        state->id = storedId != 0 ? storedId : this->nextId++;
        if (state->id >= this->nextId) this->nextId = state->id + 1;

        // 对账：app 不在的时候模块把它下完了（或者还在下），真相在 <id>.state
        // 里。不对账的话恢复出来的是「已中断 · 可重试」，而成品早就躺在卡上了
        // —— 用户打开应用看到的就是「已中断」，重试反而再下一份。
        bool resumePolling = false;
        if (state->kind == TransferKind::Download) {
            const ProDownloadProgress progress =
                proDownloadProgress(std::to_string(state->id));
            if (progress.valid) {
                state->received = (uint64_t)progress.received;
                if (progress.total > 0)
                    state->total = (uint64_t)progress.total;
                if (progress.state == "done") {
                    state->state = DownloadState::Done;
                    // 旧错误（interrupted / error）跟着终态一起作废：不然一条
                    // 「已完成」的行打开弹窗，里面躺着一句「已中断」。
                    state->error.clear();
                } else if (progress.state == "running") {
                    state->state = DownloadState::Running;
                }
            }
            // 没下完的就一律轮询起来：关应用那一刻模块多半还在下，而这一笔读取
            // 也可能正好落在它写 .state 的间隙里。不轮询的话，恢复出来的「已中断」
            // 会一直中断下去 —— 用户锁屏、模块下完，回到应用内看到的还是中断。
            resumePolling = state->state != DownloadState::Done;
            state->cancelled.store(!resumePolling);
        } else {
            state->cancelled.store(true);
        }

        this->tasks.push_back(state);
        // 模块还在下的那条要接着轮询，否则进度永远停在恢复那一刻。pollModuleTask
        // 自己不拿锁（cpr::async + brls::sync），在锁里调是安全的。
        if (resumePolling) this->pollModuleTask(state);
    }
}

void DownloadManager::saveHistory() {
    constexpr size_t kMaxRecords = 200;

    nlohmann::json root = nlohmann::json::array();
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        // Newest first while collecting, then flip back: keeps the file
        // bounded without keeping stale entries forever.
        size_t kept = 0;
        for (auto it = this->tasks.rbegin();
             it != this->tasks.rend() && kept < kMaxRecords; ++it, ++kept) {
            const auto& task = *it;
            nlohmann::json item;
            item["id"] = task->id;
            item["name"] = task->name;
            item["provider"] = task->provider;
            item["provider_id"] = task->providerId;
            item["directory"] = task->directory;
            item["path"] = task->path;
            item["kind"] = task->kind == TransferKind::Upload ? 1 : 0;
            item["via_module"] = task->viaModule;
            item["local_path"] = task->localPath;
            item["parent_id"] = task->parentId;
            item["file_id"] = task->file.id;
            item["received"] = task->received;
            item["total"] = task->total;
            if (task->state == DownloadState::Queued ||
                task->state == DownloadState::Running) {
                // Cannot resume after a restart: remember it as interrupted.
                item["state"] = (int)DownloadState::Failed;
                item["error"] = "interrupted";
            } else {
                item["state"] = (int)task->state;
                item["error"] = task->error;
            }
            root.push_back(std::move(item));
        }
    }
    std::reverse(root.begin(), root.end());

    nxkit::ensureDataDirectory();
    std::ofstream out(nxkit::dataPath(kHistoryFileName), std::ios::trunc);
    if (!out) return;
    out << root.dump();
}

uint64_t DownloadManager::start(std::shared_ptr<DriveProvider> provider,
                                const DriveFile& file,
                                const std::string& directory, bool viaModule) {
    auto state = std::make_shared<TaskState>();
    state->name = file.name;
    state->viaModule = viaModule;
    state->provider = provider ? provider->name() : std::string();
    state->providerId = provider ? provider->id() : std::string();
    state->directory = directory;
    state->providerRef = provider;
    state->file = file;
    // 总大小在网盘列表里就知道 —— 不等下载开始才写。排队中的行也显示真实大小，
    // 而不是 0 B；锁屏、重试、重启之后也还是它。
    state->total = file.size;
    {
        std::lock_guard<std::mutex> lock(mutex);
        // 已经在跑的就去看那一条，不再起第二条。点一下起一条的话，连点两下就是
        // 两条任务抢同一个目的地 —— 真机上出现过一条「已取消」和一条「已完成」
        // 并排，指向同一个 (5).mov。
        //
        // 「已经下完」不在这里问：弹窗得等栈稳定之后再开，而调用方
        // （file_list_page 的 downloadFile）在 push 选择器之前就能问到，见
        // existingTaskFor()。
        uint64_t existingId = 0;
        std::shared_ptr<TaskState> rerouted;
        if (!file.id.empty()) {
            for (const auto& existing : tasks) {
                if (existing->providerId != state->providerId ||
                    existing->file.id != file.id ||
                    existing->directory != directory)
                    continue;
                if (existing->state == DownloadState::Queued ||
                    existing->state == DownloadState::Running) {
                    // 排队中的可以改道：它还没动一个字节，而用户这次点的是另一
                    // 条路 —— 不改的话新选的路被这条旧任务吃掉，看上去就是「选
                    // 了后台却走前台」。已经在跑的不改：半路换路要对齐两套续传
                    // 格式，代价比省下的多。
                    if (existing->state == DownloadState::Queued &&
                        existing->viaModule != viaModule) {
                        existing->viaModule = viaModule;
                        rerouted = existing;
                    }
                    existingId = existing->id;
                    break;
                }
            }
        }
        if (existingId != 0) {
            if (rerouted) this->launch(rerouted);
            return existingId;
        }
        state->id = nextId++;
        tasks.push_back(state);
    }

    this->launch(state);
    // Remember the task right away so an app exit mid-download still leaves a
    // visible history entry.
    this->saveHistory();
    this->syncScreenDimming();
    return state->id;
}

uint64_t DownloadManager::upload(std::shared_ptr<DriveProvider> provider,
                                 const std::string& parentId,
                                 const std::string& localPath,
                                 const std::string& name,
                                 std::function<void(bool)> onDone) {
    auto state = std::make_shared<TaskState>();
    state->kind = TransferKind::Upload;
    state->name = name;
    state->provider = provider ? provider->name() : std::string();
    state->providerId = provider ? provider->id() : std::string();
    state->parentId = parentId;
    state->localPath = localPath;
    state->providerRef = provider;
    state->onUploadDone = std::move(onDone);
    {
        std::lock_guard<std::mutex> lock(mutex);
        state->id = nextId++;
        tasks.push_back(state);
    }

    this->launchUpload(state);
    this->saveHistory();
    this->syncScreenDimming();
    return state->id;
}

void DownloadManager::launchUpload(const std::shared_ptr<TaskState>& state) {
    auto provider = state->providerRef;
    if (!provider) {
        this->update(state, [](TaskState& task) {
            task.state = DownloadState::Failed;
            task.error = "missing drive provider";
        });
        return;
    }

    struct stat info;
    if (stat(state->localPath.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
        this->update(state, [](TaskState& task) {
            task.state = DownloadState::Failed;
            task.error = "cloud/upload/file_missing";
        });
        return;
    }

    const std::string name = state->name;
    const std::string localPath = state->localPath;
    const std::string parentId = state->parentId;
    {
        std::lock_guard<std::mutex> lock(mutex);
        state->total = (uint64_t)info.st_size;
        state->received = 0;
        state->error.clear();
        state->state = DownloadState::Running;
    }

    auto last = std::make_shared<std::chrono::steady_clock::time_point>(
        std::chrono::steady_clock::now());
    provider->uploadFile(
        parentId, name, localPath,
        [state, last](uint64_t sent, uint64_t total) {
            // The providers report per chunk; the list only refreshes twice a
            // second, so drop the rest instead of hammering the mutex.
            auto now = std::chrono::steady_clock::now();
            if (now - *last < std::chrono::milliseconds(200)) return;
            *last = now;
            DownloadManager::instance().update(
                state, [&](TaskState& task) {
                    if (total > 0) task.total = total;
                    task.received = sent;
                });
        },
        [state](const std::string& error) {
            DownloadManager::instance().update(state, [&](TaskState& task) {
                if (state->cancelled.load()) {
                    task.state = DownloadState::Cancelled;
                    return;
                }
                if (!error.empty()) {
                    task.state = DownloadState::Failed;
                    task.error = error;
                    return;
                }
                task.received = task.total;
                task.state = DownloadState::Done;
            });
            if (state->onUploadDone) {
                auto done = state->onUploadDone;
                state->onUploadDone = nullptr;
                const bool ok = error.empty();
                brls::sync([done, ok] { done(ok); });
            }
        });
}

void DownloadManager::launch(const std::shared_ptr<TaskState>& state) {
    auto provider = state->providerRef;
    if (!provider) {
        this->update(state, [](TaskState& task) {
            task.state = DownloadState::Failed;
            task.error = "missing drive provider";
        });
        return;
    }

    provider->downloadInfo(
        state->file.id,
        [state, provider, name = state->name,
         directory = state->directory](const std::string& url,
                                       const std::string& headers,
                                       const std::string& error) {
            // Cancelled while the provider was still resolving the url.
            if (state->cancelled.load()) {
                DownloadManager::instance().update(
                    state, [](TaskState& task) {
                        task.state = DownloadState::Cancelled;
                    });
                return;
            }
            if (!error.empty() || url.empty()) {
                DownloadManager::instance().update(
                    state, [&](TaskState& task) {
                        task.state = DownloadState::Failed;
                        task.error = error.empty() ? "empty download url" : error;
                    });
                return;
            }

            std::string dir = normalizeDirectory(directory);
            if (dir.empty()) {
                DownloadManager::instance().update(
                    state, [](TaskState& task) {
                        task.state = DownloadState::Failed;
                        task.error = "no download folder selected";
                    });
                return;
            }
            makeDirs(dir);
            if (!isDirectory(dir)) {
                DownloadManager::instance().update(
                    state, [&](TaskState& task) {
                        task.state = DownloadState::Failed;
                        task.error = "cannot access download folder: " + dir;
                    });
                return;
            }
            // A task retried after a failure keeps its destination while the
            // part file is still on the card, so the resume state lines up with
            // the bytes already downloaded.
            std::string path;
            if (hasResumePart(state->path)) {
                path = state->path;
            } else {
                std::string fileName = sanitizeName(name);
#ifdef __SWITCH__
                // FatFs happily opens and renames a non-ASCII name, but
                // readdir() does not hand it back, so the file would be
                // invisible in the SD browser (and in upload pickers) even
                // though it sits on the card. Keep the original title for
                // display, store it under an ASCII name.
                if (hasNonAscii(fileName)) fileName = asciiName(name);
#endif
                path = uniquePath(joinPath(dir, fileName));
            }
            // 这一条任务选的路。用户点下载时问的，进了列表就不再改 —— 两条路的
            // 续传格式不同，中途换路要对齐两边的断点。模块中途挂了（心跳过期）就
            // 退回应用内，至少还能下完。
            const bool toModule = state->viaModule && proModuleAvailable();
            // 面包屑：真机上「选了后台却像走前台」时分不清是弹窗没问、还是这里
            // 判错了。留一行就能分辨。
            TraceLog::instance().add(std::string("download: task ") +
                                     std::to_string(state->id) +
                                     " route=" +
                                     (toModule ? "module" : "inapp"));
            {
                std::lock_guard<std::mutex> lock(
                    DownloadManager::instance().mutex);
                state->path = path;
                // 交给模块的任务先记成排队。模块只有一条工作线程，第二条要等第一
                // 条跑完才认领 —— 记成 Running 的话 app 会显示「下载中 0%」，看起
                // 来像是卡住了。pollModuleTask 读到 .state 之后会把它提成 Running。
                state->state = toModule ? DownloadState::Queued
                                        : DownloadState::Running;
            }
            // 目的地是异步定下来的：start() 里那次 saveHistory 跑在这之前，记下
            // 的是空 path。不补一次的话，重启后这条记录没有目的地，点「已完成」
            // 的行播不了，只能打开弹窗看一条旧错误。
            DownloadManager::instance().saveHistory();

            // Pro 在跑就交给模块：它不在 app 的生命周期里，app 按 HOME 被
            // suspend 之后下载照走。
            if (toModule) {
                DownloadManager::instance().launchInModule(state, url, headers,
                                                           path);
                return;
            }

            // 走 app 内这条路时，<id>.state 由 app 自己写 —— overlay 读的就是它。
            // 不写的话，没装 sysmodule（或者装了还没重启）的用户打开 overlay 会一直
            // 看到「没有进行中的下载」，哪怕 app 正在下。总数带上列表里就知道的真
            // 实大小，overlay 第一帧就不会是 0 B。
            proWriteTaskState(std::to_string(state->id), name, "running", 0,
                              state->total, std::string());

            cpr::async([state, url, headers, path, dir, name] {
                std::string dest = path;
                // Everything lands in "<name>.part" and is renamed on success:
                // a stopped transfer therefore never shows up as a playable
                // file, and its bytes stay available for the next attempt.
                // A part file left by an earlier attempt must survive this
                // check: "wb" would truncate it and take the resume data with
                // it, so an existing part is opened read/write instead.
                FILE* file = fopen(partPathFor(dest).c_str(), "r+b");
                if (!file) file = fopen(partPathFor(dest).c_str(), "wb");
                if (!file) {
                    int openError = errno;
                    // FatFs on Switch reports ENOENT for names it cannot
                    // encode (non-ASCII, reserved chars). Probe the folder to
                    // tell a bad name apart from an unwritable directory.
                    std::string probePath = joinPath(dir, "cloud_probe.tmp");
                    FILE* probeFile = fopen(probePath.c_str(), "wb");
                    if (!probeFile) {
                        std::string reason = strerror(errno);
                        DownloadManager::instance().update(
                            state, [&](TaskState& task) {
                                task.state = DownloadState::Failed;
                                task.error = "cannot write to download folder: " +
                                             dir + " (" + reason + ")";
                            });
                        return;
                    }
                    fclose(probeFile);
                    unlink(probePath.c_str());

                    dest = uniquePath(joinPath(dir, asciiName(name)));
                    DownloadManager::instance().update(
                        state, [&](TaskState& task) { task.path = dest; });
                    file = fopen(partPathFor(dest).c_str(), "wb");
                    if (!file) {
                        std::string reason = strerror(openError);
                        DownloadManager::instance().update(
                            state, [&](TaskState& task) {
                                task.state = DownloadState::Failed;
                                task.error = "cannot open destination file: " +
                                             dest + " (" + reason + ")";
                            });
                        return;
                    }
                }

                fclose(file);

                bool finished = false;
                std::string failure;
                // Kept outside the transfer block: the failure path needs to
                // know whether the part file can serve as a resume point.
                RangeResult ranges;

                auto report = [state, name](uint64_t received, uint64_t total) {
                    uint64_t shown = total;
                    DownloadManager::instance().update(
                        state, [&](TaskState& task) {
                            // 同 progress 回调：续传的 total 是这一趟的字节数，
                            // 不是整份文件。已种好的总数不许被覆盖。
                            if (total > 0 && task.total == 0)
                                task.total = total;
                            // .state 也写展示用的总数：overlay 读的就是它。
                            shown = task.total;
                            task.received = received;
                        });
                    proWriteTaskState(std::to_string(state->id), name, "running",
                                      received, shown, std::string());
                };

                if (!state->cancelled.load()) {
                    DownloadManager::instance().update(
                        state, [](TaskState& task) { task.received = 0; });

                    // Large files go through several ranged streams; the plain
                    // download below is the fallback when Range is unsupported.
                    // A second pass resumes the segments the first one stored,
                    // so a single refused connection never restarts the file.
                    // Every host is probed for range support: a hit serves the
                    // file through the resume engine — four connections for the
                    // CDNs that handle them well, one otherwise — so a stopped
                    // transfer continues instead of starting over. A second pass
                    // only asks for what the first one left behind; a host that
                    // stores nothing is handed to the plain stream below.
                    const int connections = preferredConnections(url);
                    downloadLog("start host=" + urlHost(url) +
                                " conn=" + std::to_string(connections));
                    for (int pass = 0; pass < kRangePasses; pass++) {
                        ranges = downloadRanges(
                            url, headers, dest, report,
                            [state] { return state->cancelled.load(); },
                            connections, state->file.size);
                        if (!ranges.attempted || ranges.ok) break;
                        if (state->cancelled.load() || ranges.stored == 0) break;
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(700));
                    }
                    if (ranges.attempted && (ranges.ok || ranges.stored > 0)) {
                        finished = ranges.ok;
                        if (!finished)
                            failure = ranges.error.empty() ? "download failed"
                                                           : ranges.error;
                    } else if (!state->cancelled.load()) {
                        downloadLog("single host=" + urlHost(url));
                        // The stream starts the file over, so any state left by
                        // an earlier attempt no longer describes the part file.
                        dropResumeInfo(dest);
                        FILE* target = fopen(partPathFor(dest).c_str(), "wb");
                        if (!target) {
                            failure = std::string("cannot open destination "
                                                  "file: ") +
                                      strerror(errno);
                        } else {
                            cpr::Header baseHeaders = parseHeaders(headers);

                            // Network reads and SD writes run in parallel (see
                            // TransferPipeline); the writer is joined before
                            // fclose().
                            auto pipeline =
                                std::make_shared<TransferPipeline>(target);

                            cpr::Session session;
                            session.SetUrl(cpr::Url{url});
                            session.SetOption(baseHeaders);
                            session.SetOption(cpr::ConnectTimeout{20000});
                            // 同上：停住的传输要有尽头，否则退出时 join 线程池
                            // 会一直转圈。5 分钟是留给大文件的总时长上限。
                            session.SetOption(cpr::Timeout{300000});
                            session.SetOption(cpr::Redirect{true});
                            nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
                            session.SetOption(cpr::VerifySsl{false});
#endif
                            session.SetWriteCallback(cpr::WriteCallback(
                                [pipeline, state](std::string data,
                                                  intptr_t) -> bool {
                                    if (state->cancelled.load()) return false;
                                    if (data.empty()) return true;
                                    return pipeline->write(data);
                                }));
                            session.SetProgressCallback(cpr::ProgressCallback(
                                [state](cpr::cpr_pf_arg_t total,
                                        cpr::cpr_pf_arg_t now, cpr::cpr_pf_arg_t,
                                        cpr::cpr_pf_arg_t, intptr_t) -> bool {
                                    // While the system menu is in front, stop
                                    // reading so neither the network nor the SD
                                    // card competes with the console's UI; the
                                    // transfer continues once the app regains
                                    // focus.
                                    while (!brls::Application::isWindowFocused() &&
                                           !state->cancelled.load())
                                        std::this_thread::sleep_for(
                                            std::chrono::milliseconds(50));
                                    DownloadManager::instance().update(
                                        state, [&](TaskState& task) {
                                            // 续传时 curl 的 total 是「这一趟的
                                            // 字节数」= 原大小减去已下载的。任务
                                            // 的总数在 start() 里就种好了，不许
                                            // 被它覆盖 —— 否则每续传一次展示的
                                            // 总大小就小一圈。
                                            if (total > 0 && task.total == 0)
                                                task.total = (uint64_t)total;
                                            task.received = (uint64_t)now;
                                        });
                                    return !state->cancelled.load();
                                }));

                            cpr::Response response = session.Get();
                            bool written = pipeline->finish();
                            fclose(target);

                            if (!written) {
                                // Writing to the card failed; the socket was
                                // aborted, so report the card error instead of a
                                // curl write error.
                                failure = pipeline->errorText();
                                if (failure.empty())
                                    failure = "download write failed";
                            } else if (!response.error.message.empty() ||
                                       (response.status_code != 200 &&
                                        response.status_code != 206)) {
                                failure = response.error.message;
                                if (failure.empty())
                                    failure = "http " +
                                              std::to_string(
                                                  response.status_code);
                                // Baidu puts the real reason (expire / sign
                                // error) in a tiny error body. Without it the
                                // report only says "http 403".
                                if (isBaiduHost(url)) {
                                    const std::string part = partPathFor(dest);
                                    if (fileSize(part) > 0 &&
                                        fileSize(part) <= 2048) {
                                        std::ifstream in(part, std::ios::binary);
                                        std::string body(
                                            (std::istreambuf_iterator<char>(in)),
                                            std::istreambuf_iterator<char>());
                                        for (char& c : body) {
                                            if (c == '\r' || c == '\n' ||
                                                c == '\t')
                                                c = ' ';
                                        }
                                        if (body.size() > 200) {
                                            size_t end = 200;
                                            while (end > 0 &&
                                                   ((unsigned char)body[end] &
                                                    0xC0) == 0x80)
                                                end--;
                                            body.resize(end);
                                        }
                                        downloadLog("http-error " + failure +
                                                    " host=" + urlHost(url) +
                                                    " body=" + body);
                                    }
                                }
                            } else {
                                finished = true;
                            }
                        }
                    }
                }

                if (finished && !state->cancelled.load() &&
                    !commitPart(dest)) {
                    finished = false;
                    failure = "cannot finalize download file";
                }

                if (state->cancelled.load()) {
                    // A cancel is "stop for now", not "throw the bytes away":
                    // the part file and its state stay so 重试 continues from
                    // where it stopped. Deleting the record (or clearing the
                    // list) is what actually discards the data.
                    DownloadManager::instance().update(
                        state, [](TaskState& task) {
                            task.state = DownloadState::Cancelled;
                        });
                } else if (!finished) {
                    // Only a part file with bytes behind a resume state is
                    // worth keeping; anything else cannot be continued.
                    if (ranges.stored == 0) dropPartialDownload(dest);
                    DownloadManager::instance().update(
                        state, [&](TaskState& task) {
                            task.state = DownloadState::Failed;
                            task.error = failure.empty() ? "download failed"
                                                         : failure;
                        });
                } else {
                    DownloadManager::instance().update(
                        state, [&](TaskState& task) {
                            uint64_t size = fileSize(dest);
                            // A transfer that ends early must not pass as done.
                            if (task.total > 0 && size + 1024 < task.total) {
                                task.received = size;
                                task.state = DownloadState::Failed;
                                task.error = "incomplete download";
                            } else {
                                task.received = size;
                                task.total = size;
                                task.state = DownloadState::Done;
                            }
                        });
                }

                // 终态也要落盘，否则 overlay 会一直停在上一次那次 progress 写的
                // 「running」上 —— 下载早就完了，面板还在转。
                if (state->state == DownloadState::Done)
                    dropStalePart(dest);
                const char* moduleState =
                    state->state == DownloadState::Done
                        ? "done"
                        : state->state == DownloadState::Failed
                              ? "error"
                              : state->state == DownloadState::Cancelled
                                    ? "cancelled"
                                    : "running";
                proWriteTaskState(std::to_string(state->id), name, moduleState,
                                  state->received, state->total, state->error);
            });
        });
}

void DownloadManager::launchInModule(const std::shared_ptr<TaskState>& state,
                                     const std::string& url,
                                     const std::string& headers,
                                     const std::string& path) {
    std::vector<std::string> headerList;
    if (!headers.empty())
        headerList.push_back(headers);

    // token 变化即视为新任务：重试、续传、换目的地都要让模块看见变化。
    const long token = (long)std::chrono::steady_clock::now().time_since_epoch()
                           .count();
    // 模块没有 romfs，验证书要的 CA 包得先在卡上。
    ensureModuleCaCert();
    proRequestDownload(std::to_string(state->id), url, path, headerList, token);

    // 轮询要挂在 UI 线程上：brls::delay 的回调由它派发，而这个回调是从
    // downloadInfo 的工作线程进来的。
    brls::sync([this, state] { this->pollModuleTask(state); });
}

void DownloadManager::pollModuleTask(const std::shared_ptr<TaskState>& state) {
    const std::string id = std::to_string(state->id);

    if (state->cancelled.load()) {
        proCancelDownload(id);
        this->update(state, [](TaskState& task) {
            task.state = DownloadState::Cancelled;
        });
        return;
    }

    // 读 .state 是卡上的一次 fopen+fread，而下载进行中卡一直被模块写着。这一笔
    // 原先在 UI 线程上、每 500 ms 一次；真机上「下载中切回前台卡几十秒」就是它
    // 和一堆积压的回调一起挤在 UI 线程上。挪到工作线程，结果用 brls::sync 送回
    // UI 线程再改状态 —— 改状态要在 UI 线程上，brls::delay 的回调也由它派发。
    cpr::async([this, state, id] {
        const ProDownloadProgress progress = proDownloadProgress(id);
        brls::sync([this, state, progress] {
            bool keepPolling = true;
            if (progress.valid && !progress.state.empty()) {
                this->update(state, [&](TaskState& task) {
                    task.received = (uint64_t)progress.received;
                    if (progress.total > 0)
                        task.total = (uint64_t)progress.total;
                    if (progress.state == "done") {
                        task.state = DownloadState::Done;
                    } else if (progress.state == "error") {
                        task.state = DownloadState::Failed;
                        task.error = progress.error.empty()
                                         ? "download failed"
                                         : progress.error;
                    } else if (progress.state == "cancelled") {
                        task.state = DownloadState::Cancelled;
                    } else if (progress.state == "interrupted") {
                        // 模块开机时标的那一笔：它没在下，别把行提成「下载中」。
                        task.state = DownloadState::Failed;
                        task.error = "interrupted";
                    } else {
                        task.state = DownloadState::Running;
                    }
                });
                if (state->state == DownloadState::Done)
                    dropStalePart(state->path);
                keepPolling = state->state == DownloadState::Running;
            }
            if (keepPolling)
                brls::delay(500, [this, state] {
                    this->pollModuleTask(state);
                });
        });
    });
}

void DownloadManager::retry(uint64_t id) {
    std::shared_ptr<TaskState> target;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& task : tasks) {
            if (task->id != id) continue;
            if (!task->providerRef) {
                // Restored after a restart: resolve the provider again so the
                // part file still on the card can be resumed.
                if (task->kind == TransferKind::Download &&
                    !task->file.id.empty())
                    task->providerRef =
                        resolveProvider(task->providerId, task->provider);
                if (!task->providerRef) return;
            }
            if (task->state == DownloadState::Queued ||
                task->state == DownloadState::Running)
                return;
            task->cancelled.store(false);
            task->received = 0;
            task->total = 0;
            // Keep the destination while a part file is waiting there: the
            // resume state and the already downloaded bytes belong to it.
            if (!hasResumePart(task->path)) task->path.clear();
            task->error.clear();
            task->state = DownloadState::Queued;
            target = task;
            break;
        }
    }
    if (target) {
        if (target->kind == TransferKind::Upload)
            this->launchUpload(target);
        else
            this->launch(target);
    }
}

void DownloadManager::remove(uint64_t id) {
    std::string partial;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = tasks.begin(); it != tasks.end(); ++it) {
            if ((*it)->id != id) continue;
            if ((*it)->state == DownloadState::Queued ||
                (*it)->state == DownloadState::Running) {
                (*it)->cancelled.store(true);
                if ((*it)->state == DownloadState::Queued)
                    (*it)->state = DownloadState::Cancelled;
            }
            if ((*it)->state != DownloadState::Done) partial = (*it)->path;
            tasks.erase(it);
            break;
        }
    }
    // The record is gone, so the part file would never be resumed.
    if (!partial.empty()) dropPartialDownload(partial);
    // 卡上的 .state 也一起走 —— overlay 列的就是它，留着的话面板上永远挂着这
    // 条已经删掉的记录。
    dropRecordFiles(id);
    this->saveHistory();
    this->syncScreenDimming();
}

void DownloadManager::cancel(uint64_t id) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& task : tasks) {
            if (task->id != id) continue;
            if (task->state == DownloadState::Done ||
                task->state == DownloadState::Failed ||
                task->state == DownloadState::Cancelled)
                return;
            task->cancelled.store(true);
            // Persist right away, otherwise an exit before the worker notices
            // would leave a stale queued record behind.
            task->state = DownloadState::Cancelled;
            changed = true;
            break;
        }
    }
    if (changed) {
        this->saveHistory();
        this->syncScreenDimming();
    }
}

void DownloadManager::clearFinished() {
    std::vector<std::string> partials;
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& task : tasks) {
            if (task->state == DownloadState::Done ||
                task->state == DownloadState::Failed ||
                task->state == DownloadState::Cancelled) {
                if (!task->path.empty())
                    partials.push_back(task->path);
                ids.push_back(task->id);
            }
        }
        tasks.erase(std::remove_if(tasks.begin(), tasks.end(),
                                   [](const std::shared_ptr<TaskState>& task) {
                                       return task->state == DownloadState::Done ||
                                              task->state == DownloadState::Failed ||
                                              task->state ==
                                                  DownloadState::Cancelled;
                                   }),
                    tasks.end());
    }
    // Clearing the list drops the records, so their part files are orphans.
    for (const auto& path : partials) dropPartialDownload(path);
    for (const uint64_t id : ids) dropRecordFiles(id);
    this->saveHistory();
    this->syncScreenDimming();
}

std::vector<DownloadTask> DownloadManager::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<DownloadTask> result;
    result.reserve(tasks.size());
    // Newest first so the task just queued sits at the top of the list.
    for (auto it = tasks.rbegin(); it != tasks.rend(); ++it) {
        const auto& task = *it;
        DownloadTask info;
        info.id = task->id;
        info.name = task->name;
        info.provider = task->provider;
        info.path = task->kind == TransferKind::Upload ? task->localPath
                                                       : task->path;
        info.received = task->received;
        info.total = task->total;
        info.state = task->state;
        info.error = task->error;
        info.kind = task->kind;
        info.viaModule = task->viaModule;
        info.retryable = task->providerRef != nullptr;
        result.push_back(std::move(info));
    }
    return result;
}

size_t DownloadManager::taskCount() const {
    std::lock_guard<std::mutex> lock(mutex);
    return tasks.size();
}

bool DownloadManager::hasActiveTransfer() const {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& task : tasks)
        if (task->state == DownloadState::Queued ||
            task->state == DownloadState::Running)
            return true;
    return false;
}

DownloadManager::ExistingTask DownloadManager::existingTaskFor(
    const std::string& providerId, const std::string& fileId) const {
    if (fileId.empty())
        return ExistingTask::None;
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& task : tasks) {
        if (task->providerId != providerId || task->file.id != fileId)
            continue;
        if (task->state == DownloadState::Queued ||
            task->state == DownloadState::Running)
            return ExistingTask::InFlight;
        if (task->state == DownloadState::Done)
            return ExistingTask::Done;
    }
    return ExistingTask::None;
}

void DownloadManager::update(const std::shared_ptr<TaskState>& state,
                             std::function<void(TaskState&)> mutate) {
    bool finished = false;
    std::string failure;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const DownloadState before = state->state;
        mutate(*state);
        finished = state->state == DownloadState::Done ||
                   state->state == DownloadState::Failed ||
                   state->state == DownloadState::Cancelled;
        // One breadcrumb per task that turns failed; repeated updates for the
        // same task are ignored.
        if (before != DownloadState::Failed &&
            state->state == DownloadState::Failed) {
            failure = std::string("transfer: 失败 kind=") +
                      (state->kind == TransferKind::Upload ? "upload"
                                                           : "download") +
                      " provider=" + state->provider +
                      " error=" +
                      (state->error.empty() ? std::string("unknown")
                                            : state->error);
        }
    }
    // Persist history whenever a task reaches a final state.
    if (finished) this->saveHistory();
    if (!failure.empty()) ErrorLog::instance().writeScrubbed(failure);
    // A finished task may have emptied the queue; release the keep-awake lock.
    if (finished) this->syncScreenDimming();
}

void DownloadManager::syncScreenDimming() {
#ifdef __SWITCH__
    // Keep the console awake while any transfer is queued or running. The
    // screen dimming / system sleep timer would otherwise suspend the download
    // thread mid-transfer and the connection times out, which is what a user
    // sees as "the download stops when the screen goes black".
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        for (const auto& task : this->tasks) {
            if (task->state == DownloadState::Queued ||
                task->state == DownloadState::Running) {
                active = true;
                break;
            }
        }
    }
    // Only touch the reference-counted hold on an actual transition, so the
    // many calls (start, finish, cancel, remove) do not drift the count.
    const bool previous = this->screenHoldActive.exchange(active);
    if (previous != active) {
        if (active)
            keepAwake("downloads");
        else
            releaseAwake("downloads");
    }
#endif
}

}  // namespace cloud
