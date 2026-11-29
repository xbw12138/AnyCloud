//
// cloud: provider abstraction for cloud drives.
//

#include "cloud/drive/drive_provider.hpp"

#include <algorithm>
#include <cctype>
#include <memory>

namespace cloud {

namespace {

bool hasExtension(const std::string& name, std::initializer_list<const char*> exts) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    for (const char* candidate : exts) {
        if (ext == candidate) return true;
    }
    return false;
}

}  // namespace

bool isAuthError(const std::string& error) {
    if (error.empty()) return false;
    if (error.find("未登录") != std::string::npos) return true;

    std::string lower = error;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    static const char* kMarkers[] = {
        "not logged in", "not login", "unauthorized", "401",
        "token expired",   "session expired", "invalid token",
    };
    for (const char* marker : kMarkers) {
        if (lower.find(marker) != std::string::npos) return true;
    }
    return false;
}

void DriveProvider::searchFiles(
    const std::string& dirId, const std::string& keyword,
    std::function<void(const std::vector<DriveFile>& files, int total,
                       const std::string& error)> callback) {
    std::string needle = keyword;
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    if (needle.empty()) {
        callback(std::vector<DriveFile>{}, 0, "");
        return;
    }

    // Walking the folder page by page needs the state to outlive every async
    // reply. Pages are capped so a huge folder cannot hammer the drive.
    static const int kScanPageSize = 100;
    static const int kMaxScanPages = 20;
    static const size_t kMaxMatches = 500;

    auto matches = std::make_shared<std::vector<DriveFile>>();
    auto scanned = std::make_shared<int>(0);
    auto finished = std::make_shared<bool>(false);
    auto complete = [callback, matches, finished](const std::string& error) {
        if (*finished) return;
        *finished = true;
        callback(*matches, error.empty() ? (int)matches->size() : -1, error);
    };
    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weakStep = step;
    *step = [this, dirId, needle, matches, scanned, complete, weakStep]() {
        const int next = *scanned + 1;
        if (next > kMaxScanPages || matches->size() >= kMaxMatches) {
            complete("");
            return;
        }
        this->listFiles(
            dirId, next, kScanPageSize,
            [this, dirId, needle, matches, scanned, complete,
             weakStep](const std::vector<DriveFile>& files, int total,
                       const std::string& error) {
                if (!error.empty()) {
                    complete(error);
                    return;
                }
                *scanned += 1;
                for (const auto& file : files) {
                    std::string name = file.name;
                    std::transform(name.begin(), name.end(), name.begin(),
                                   [](unsigned char c) {
                                       return (char)std::tolower(c);
                                   });
                    if (name.find(needle) != std::string::npos)
                        matches->push_back(file);
                }
                const bool more =
                    (int)files.size() >= kScanPageSize &&
                    (total < 0 || *scanned * kScanPageSize < total) &&
                    *scanned < kMaxScanPages && matches->size() < kMaxMatches;
                if (!more) {
                    complete("");
                    return;
                }
                if (auto nextStep = weakStep.lock()) (*nextStep)();
            });
    };
    (*step)();
}

MediaKind DriveFile::mediaKind() const {    if (isDir) return MediaKind::None;
    if (category == 1 ||  // Quark video category
        hasExtension(name, {"mp4", "mkv", "avi", "rmvb", "rm", "flv", "mov",
                            "wmv", "ts", "m2ts", "webm", "mpg", "mpeg", "vob"}))
        return MediaKind::Video;
    if (hasExtension(name, {"mp3", "flac", "aac", "wav", "ogg", "m4a", "ape",
                            "wma", "opus", "dsf"}))
        return MediaKind::Audio;
    if (hasExtension(name, {"jpg", "jpeg", "png", "gif", "bmp", "webp", "heic",
                            "svg", "ico"}))
        return MediaKind::Image;
    return MediaKind::None;
}

}  // namespace cloud
