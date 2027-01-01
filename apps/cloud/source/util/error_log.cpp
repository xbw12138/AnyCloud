//
// cloud: local crash / playback error log with one-click upload.
//

#include "cloud/util/error_log.hpp"

#include <cpr/cpr.h>
#include <dirent.h>
#include <malloc.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

#ifdef __SWITCH__
#include <switch.h>

// Set once while libnx loads the NRO; their difference is the heap ceiling.
// Keep these at global scope: GCC 15 mangles extern "C" variables declared
// inside an anonymous namespace, which breaks the link against libnx.
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
#endif

#include "cloud/util/trace_log.hpp"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr const char* kLogFile = "error.log";
constexpr const char* kPendingFile = "pending";
constexpr const char* kReportFile = "report.txt";
constexpr const char* kUploadUrl = "https://ecfun.cc/api/v1/device/logs";
// Hard cap for the on-card log. Everything above is dropped, so the report
// stays small even after months of failures.
constexpr long kMaxLogBytes = 128 * 1024;
constexpr size_t kMaxLineLength = 500;

std::string errorDirectory() {
    const std::string directory = nxkit::dataPath("error/");
    nxkit::ensureDirectory(directory);
    return directory;
}

bool exists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

long fileSize(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return 0;
    return (long)st.st_size;
}

std::string timestamp() {
    const time_t now = time(nullptr);
    struct tm tmv {};
    localtime_r(&now, &tmv);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
}

/// Last `maxBytes` of a file, used to recover the breadcrumb ring that was
/// flushed by the session that died before it could flush again.
std::string tailFile(const std::string& path, size_t maxBytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    if (size <= 0) return std::string();
    const std::streamoff start =
        size > (std::streamoff)maxBytes ? size - (std::streamoff)maxBytes : 0;
    in.seekg(start);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

/// One line, no control characters, bounded length.
std::string cleanLine(const std::string& message) {
    std::string line;
    line.reserve(message.size());
    for (char c : message) {
        if (c == '\r') continue;
        line += c == '\n' ? ' ' : c;
    }
    if (line.size() > kMaxLineLength) {
        size_t end = kMaxLineLength;
        // Do not split a UTF-8 sequence in half.
        while (end > 0 && (line[end] & 0xC0) == 0x80) end--;
        line.resize(end);
    }
    return line;
}

/// Replaces URLs and card paths with placeholders: provider / library error
/// strings may carry signed links or local file names, which must not end up
/// in an uploaded report.
std::string scrubText(const std::string& message) {
    std::string result;
    result.reserve(message.size());
    size_t i = 0;
    while (i < message.size()) {
        size_t end = message.find_first_of(" \t\r\n", i);
        if (end == std::string::npos) end = message.size();
        std::string token = message.substr(i, end - i);
        const size_t scheme = token.find("://");
        if (scheme != std::string::npos) {
            token = token.substr(0, scheme) + "://<redacted>";
        } else if (token.rfind("sdmc:/", 0) == 0 ||
                   token.rfind("romfs:/", 0) == 0) {
            token = "<path>";
        }
        result += token;
        if (end < message.size()) result += ' ';
        i = end + 1;
    }
    return result;
}

#ifdef __SWITCH__
/// Atmosphere writes a report for every hard crash (SIGSEGV / aborts) that our
/// own log can never see, because the process dies before writing anything.
/// Pick the newest report and keep its header, trace and the code/stack
/// registers: the anonymous register bank and the memory dumps are dropped,
/// they can echo file names or URLs from the heap.
std::string recentCrashReport() {
    constexpr const char* kCrashDir = "sdmc:/atmosphere/crash_reports";

    // 文件名里的不是我们自己的标题 id：从转发器启动是 010ff000ffff01a0，从相册
    // 启动是 0100000000000045，而大气层的标题覆盖（按 R 进 hbmenu）启动时报告
    // 记在宿主标题下（例如 hbloader 的 0100ea80032ea000）。按文件名筛会漏掉，
    // 这里改成按 mtime 从新到旧找第一份"进程名是 cloud"的报告。
    std::vector<std::pair<time_t, std::string>> candidates;
    if (DIR* dir = opendir(kCrashDir)) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() < 4 || name.compare(name.size() - 4, 4, ".log") != 0)
                continue;
            struct stat st {};
            const std::string path = std::string(kCrashDir) + "/" + name;
            if (stat(path.c_str(), &st) != 0) continue;
            candidates.push_back({(time_t)st.st_mtime, path});
        }
        closedir(dir);
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });

    std::string newest;
    time_t newestTime = 0;
    for (const auto& candidate : candidates) {
        std::ifstream probe(candidate.second);
        if (!probe) continue;
        std::string line;
        bool ours = false;
        for (int i = 0; i < 16 && std::getline(probe, line); i++) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.find("Process Name:") != std::string::npos &&
                line.find("cloud") != std::string::npos) {
                ours = true;
                break;
            }
        }
        if (!ours) continue;
        newest = candidate.second;
        newestTime = candidate.first;
        break;
    }
    if (newest.empty()) return std::string();

    std::ifstream in(newest);
    if (!in) return std::string();

    char when[32] = "";
    struct tm tmv {};
    localtime_r(&newestTime, &tmv);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tmv);

    std::ostringstream summary;
    summary << "[" << newest.substr(newest.find_last_of('/') + 1) << "] "
            << when << "\n";
    std::string line;
    bool sawBody = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // Everything from the memory dump on can echo heap contents (file
        // names, URLs), so the report stops right before it.
        if (line.find("Stack Dump:") != std::string::npos) break;
        if (line.find("TLS Address:") != std::string::npos) break;

        const size_t start = line.find_first_not_of(' ');
        if (start == std::string::npos) continue;
        // Anonymous registers are dropped, but PC / LR / SP / FP are kept:
        // they are plain code and stack addresses and make the trace usable
        // even when the stack itself is corrupted (e.g. a jump to garbage).
        if (line.compare(start, 10, "Registers:") == 0) continue;
        if (line[start] == 'X' && start + 1 < line.size() &&
            line[start + 1] == '[')
            continue;

        summary << line << "\n";
        sawBody = true;
    }
    if (!sawBody) return std::string();
    return summary.str();
}
#else
std::string recentCrashReport() { return std::string(); }
#endif

/// Firmware, heap and SD figures that make a crash report reproducible.
std::string environmentInfo() {
    std::ostringstream info;
#ifdef __SWITCH__
    const u32 version = hosversionGet();
    info << "firmware: " << (int)HOSVER_MAJOR(version) << "."
         << (int)HOSVER_MINOR(version) << "." << (int)HOSVER_MICRO(version);
    if (hosversionIsAtmosphere()) info << " (Atmosphere)";
    info << "\n";

    // 不用 mallinfo()：newlib 的实现不加锁地遍历 malloc 空闲链表，播放时解码
    // 线程正在改它，真机上会踩空指针崩溃。这里只读堆顶，不做遍历。
    const char* heapBegin = fake_heap_start;
    const char* heapEnd = fake_heap_end;
    const char* heapBrk = (const char*)sbrk(0);
    if (heapBegin && heapEnd && heapEnd > heapBegin) {
        const unsigned long long committed =
            heapBrk && heapBrk > heapBegin
                ? (unsigned long long)(heapBrk - heapBegin)
                : 0;
        info << "heap: committed=" << (committed / 1024) << "KB total="
             << (unsigned long long)(heapEnd - heapBegin) / 1024 << "KB\n";
    }

    u64 total = 0, used = 0;
    if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize,
                               CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize,
                               CUR_PROCESS_HANDLE, 0))) {
        info << "process_memory: " << (used / (1024 * 1024)) << "MB / "
             << (total / (1024 * 1024)) << "MB\n";
    }

    struct statvfs vfs {};
    if (statvfs("sdmc:/", &vfs) == 0) {
        const u64 freeBytes =
            (u64)vfs.f_bavail * (u64)vfs.f_frsize;
        info << "sd_free: " << (freeBytes / (1024 * 1024)) << "MB\n";
    }
#else
    info << "firmware: desktop\n";
#endif
    return info.str();
}

}  // namespace

ErrorLog& ErrorLog::instance() {
    static ErrorLog log;
    return log;
}

void ErrorLog::beginSession(const std::string& version) {
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);

    const std::string directory = errorDirectory();
    const std::string pending = directory + kPendingFile;
    const std::string logPath = directory + kLogFile;

    this->crashed = false;
    this->sessionStart = time(nullptr);
    if (exists(pending)) {
        // The marker stores how large the log was when the session started.
        // Only an unclean exit that also wrote something counts as a crash,
        // so closing the app from the HOME menu does not raise a false alarm.
        std::ifstream marker(pending);
        std::string line;
        std::getline(marker, line);
        long startOffset = 0;
        const size_t space = line.find_last_of(' ');
        if (space != std::string::npos)
            startOffset = atol(line.c_str() + space + 1);
        this->crashed = fileSize(logPath) > startOffset;
    }
    if (this->crashed) {
        // Keep the previous run's lines; the marker explains the abrupt end.
        this->write("[session] 上次运行未正常退出，可能是崩溃");
    }
    unlink(pending.c_str());

    // A breadcrumb per launch: when the app dies hard, the last lines show
    // what it was doing right before, which is all a native crash leaves.
    this->write(std::string("[session] 启动 ") + version);

    const long offset = fileSize(logPath);
    std::ofstream pendingFile(pending, std::ios::binary | std::ios::trunc);
    if (pendingFile)
        pendingFile << version << " " << timestamp() << " " << offset;

    // Refuse to grow forever: a fresh file after the cap loses old history,
    // which is acceptable for a crash report.
    if (fileSize(logPath) > kMaxLogBytes) unlink(logPath.c_str());
}

void ErrorLog::endSession() {
    TraceLog::instance().flush("exit");
    unlink((errorDirectory() + kPendingFile).c_str());
}

void ErrorLog::write(const std::string& message) {
    const std::string line = cleanLine(message);
    if (line.empty()) return;

    // An error is exactly the moment the breadcrumb ring is worth writing:
    // the app may die before the next flush point.
    TraceLog::instance().add("[error] " + line);

    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);

    const std::string directory = errorDirectory();
    const std::string path = directory + kLogFile;
    const std::string text = timestamp() + "  " + line + "\n";
    FILE* file = fopen(path.c_str(), "ab");
    if (!file) return;
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);

    if (fileSize(path) > kMaxLogBytes) {
        // Keep the newest half instead of dropping everything: the crash that
        // matters is usually the last thing that happened.
        std::ifstream in(path, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
        const size_t keep = (size_t)kMaxLogBytes / 2;
        if (content.size() > keep) content = content.substr(content.size() - keep);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out) out << content;
    }
    TraceLog::instance().flush("error");
}

void ErrorLog::writeScrubbed(const std::string& message) {
    this->write(scrubText(message));
}

uint64_t ErrorLog::size() const {
    return (uint64_t)fileSize(errorDirectory() + kLogFile);
}

std::string ErrorLog::reportText(const std::string& version) const {
    std::ifstream in(errorDirectory() + kLogFile, std::ios::binary);
    std::string log((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    if (log.size() > (size_t)kMaxLogBytes)
        log = log.substr(log.size() - (size_t)kMaxLogBytes);

    std::ostringstream report;
    report << "AnyCloud crash report\n";
    report << "version: " << version << "\n";
    report << "platform: " <<
#ifdef __SWITCH__
        "Nintendo Switch";
#else
        "desktop";
#endif
    report << "\ntime: " << timestamp() << "\n";
    if (this->sessionStart > 0) {
        long uptime = (long)(time(nullptr) - this->sessionStart);
        if (uptime < 0) uptime = 0;
        report << "session_uptime: " << uptime << "s\n";
    }
    report << "last_session_crashed: " << (this->crashed ? "yes" : "no") << "\n";
    report << environmentInfo();
    report << "privacy: 本文件仅包含应用版本、随机设备标识、系统环境与崩溃/播放错误信息；"
              "URL 与本地路径在上报前已脱敏，不含账号、Cookie、文件名与播放记录。\n";
    report << "----\n";
    if (log.empty())
        report << "(no error lines)\n";
    else
        report << log;

    report << "\n---- player trace (last events) ----\n";
    const std::string trace = TraceLog::instance().tail(120);
    report << (trace.empty() ? "(none)\n" : trace);
    if (this->crashed) {
        // The ring belongs to this session; after a hard crash only the file
        // the previous session flushed can still explain what happened.
        const std::string persisted =
            tailFile(nxkit::dataPath("player_trace.log"), 8 * 1024);
        if (!persisted.empty())
            report << "---- player trace (previous session) ----\n"
                   << persisted;
    }

    // Native crashes never reach our own log; the system report is the only
    // trace. Attach it only when the previous session really died, otherwise
    // an old report would be mistaken for the current problem.
    if (this->crashed) {
        const std::string crash = recentCrashReport();
        if (!crash.empty())
            report << "\n---- latest system crash report ----\n" << crash;
    } else {
        report << "\n---- latest system crash report ----\n"
                  "(skipped: the previous session exited normally)\n";
    }
    return report.str();
}

std::string ErrorLog::buildReport(const std::string& version) const {
    const std::string text = this->reportText(version);
    const std::string path = errorDirectory() + kReportFile;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return std::string();
    out << text;
    return path;
}

bool ErrorLog::upload(const std::string& version, std::string& error) const {
    const std::string report = this->buildReport(version);
    if (report.empty()) {
        error = "cloud/errorlog/report_failed";
        return false;
    }

    cpr::Session session;
    session.SetUrl(cpr::Url{kUploadUrl});
    session.SetHeader(cpr::Header{{"X-Device-Id", this->deviceId()}});
    session.SetMultipart(cpr::Multipart{
        {"version", version},
        // Backend groups uploads by app; the admin log list filters on it.
        {"app", "cloud"},
        {"file", cpr::File{report, "cloud-crash.log"}},
    });
    nxkit::HttpClient::applyCaBundle(session);
    session.SetVerifySsl(false);
    session.SetTimeout(cpr::Timeout{30000});
    cpr::Response response = session.Post();
    if (response.error.code != cpr::ErrorCode::OK) {
        error = response.error.message.empty() ? "cloud/errorlog/network"
                                               : response.error.message;
        return false;
    }
    if (response.status_code != 200) {
        error = "cloud/errorlog/http_" + std::to_string(response.status_code);
        return false;
    }
    error.clear();
    return true;
}

std::string ErrorLog::deviceId() const {
    auto& config = nxkit::Config::instance();
    std::string id = config.getString("error.deviceId", "");
    if (id.size() >= 8 && id.size() <= 64) {
        bool valid = true;
        for (char c : id) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) {
                valid = false;
                break;
            }
        }
        if (valid) return id;
    }

    // Random per install, not derived from any console identifier.
    char buf[33];
    const uint64_t mix = (uint64_t)time(nullptr) ^
                         ((uint64_t)(uintptr_t)&id) ^
                         ((uint64_t)clock() << 17) ^
                         ((uint64_t)getpid() << 33);
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)mix);
    id = std::string(buf) + std::to_string((unsigned long long)(mix >> 32));
    config.setString("error.deviceId", id);
    config.save();
    return id;
}

}  // namespace cloud
