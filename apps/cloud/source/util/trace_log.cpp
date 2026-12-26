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
    std::lock_guard<std::mutex> lock(this->mutex);
    std::string line = clockText();
    line += ' ';
    line += event;
    if (line.size() > 480) line.resize(480);
    this->lines.push_back(line);
    while (this->lines.size() > kMaxLines) this->lines.pop_front();

    // Write through. A native crash never reaches flush(), so everything the
    // ring held dies with the process and the crash report is all that is
    // left — and its stack is full of slots reused by earlier, deeper calls.
    // Appending as we go leaves the last few steps on the card.
    nxkit::ensureDataDirectory();
    FILE* file = fopen(tracePath().c_str(), "ab");
    if (!file) return;
    fwrite(line.data(), 1, line.size(), file);
    fputc('\n', file);
    fclose(file);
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
