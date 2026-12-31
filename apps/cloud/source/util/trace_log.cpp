//
// cloud: in-memory playback / network breadcrumb ring.
//

#include "cloud/util/trace_log.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <vector>

#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr size_t kMaxLines = 256;
constexpr long kMaxFileBytes = 128 * 1024;

std::string tracePath() { return nxkit::dataPath("player_trace.log"); }

std::string clockText() {
    const time_t now = time(nullptr);
    struct tm tmv {};
    localtime_r(&now, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%H:%M:%S", &tmv);
    return buf;
}

long fileSize(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return 0;
    return (long)st.st_size;
}

}  // namespace

TraceLog& TraceLog::instance() {
    static TraceLog log;
    return log;
}

void TraceLog::add(const std::string& event) {
    if (event.empty()) return;
    std::string line = clockText();
    line += ' ';
    line += event;
    if (line.size() > 480) line.resize(480);
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->lines.push_back(line);
        while (this->lines.size() > kMaxLines) this->lines.pop_front();
        this->pending.push_back(line);
        if (!this->workerStarted) {
            this->workerStarted = true;
            this->worker = std::thread([this] { this->workerLoop(); });
        }
    }
    this->drained.notify_one();
}

/// Writes whatever add() queued, in batches, off the UI thread.
///
/// add() used to write through: every breadcrumb was an fopen+fwrite+fclose on
/// the card, on the UI thread. While a download runs the card is saturated by
/// the sysmodule's 4 KB writes, so that one IO could take seconds — and it
/// stopped the whole main loop with it ("按 home 卡住"、"切回前台阻塞" 都是这
/// 个). Batching here keeps the UI thread off the card entirely; the ring still
/// holds everything for flush(), so a native crash loses at most the lines the
/// worker had not drained yet.
void TraceLog::workerLoop() {
    for (;;) {
        std::vector<std::string> batch;
        {
            std::unique_lock<std::mutex> lock(this->mutex);
            this->drained.wait(lock, [this] {
                return !this->pending.empty() || this->stopping;
            });
            if (this->stopping && this->pending.empty())
                return;
            batch.assign(this->pending.begin(), this->pending.end());
            this->pending.clear();
        }
        nxkit::ensureDataDirectory();
        FILE* file = fopen(tracePath().c_str(), "ab");
        if (!file) continue;
        for (const auto& line : batch) {
            fwrite(line.data(), 1, line.size(), file);
            fputc('\n', file);
        }
        fclose(file);
    }
}

TraceLog::~TraceLog() {
    // instance() 是函数局部静态量，它的析构跑在 main 之后。worker 线程那时还
    // joinable —— 析构一个 joinable 的 std::thread 就是 std::terminate。真机上
    // 「退出应用崩溃」的 trace 最后一行正是 std::terminate，就死在这里。
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->stopping = true;
    }
    this->drained.notify_one();
    if (this->worker.joinable())
        this->worker.join();
}

void TraceLog::flush(const std::string& reason) {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (this->lines.empty()) return;

    // A failing stream can report warnings many times per second; writing the
    // ring on every one of them would recreate the SD churn this replaced.
    const auto now = std::chrono::steady_clock::now();
    const bool forced = reason == "exit" || reason == "terminate";
    if (!forced && now - this->lastFlushAt < std::chrono::seconds(3)) return;
    this->lastFlushAt = now;

    nxkit::ensureDataDirectory();
    const std::string path = tracePath();
    FILE* file = fopen(path.c_str(), "ab");
    if (!file) return;

    std::string header = "===== " + reason + " @ " + clockText() + " =====\n";
    fwrite(header.data(), 1, header.size(), file);
    for (const auto& line : this->lines) {
        fwrite(line.data(), 1, line.size(), file);
        fputc('\n', file);
    }
    fclose(file);

    if (fileSize(path) <= kMaxFileBytes) return;
    // Keep the newest half: the crash that matters is at the end.
    std::ifstream in(path, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    const size_t keep = (size_t)kMaxFileBytes / 2;
    if (content.size() > keep) content = content.substr(content.size() - keep);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) out << content;
}

std::string TraceLog::tail(size_t maxLines) const {
    std::lock_guard<std::mutex> lock(this->mutex);
    std::string text;
    const size_t begin =
        this->lines.size() > maxLines ? this->lines.size() - maxLines : 0;
    for (size_t i = begin; i < this->lines.size(); i++) {
        text += this->lines[i];
        text += '\n';
    }
    return text;
}

}  // namespace cloud
