//
// cloud: Pro（后台播放与后台下载）的解锁状态与 sysmodule 安装。
//

#include "cloud/util/pro_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>

#include "nxkit/config.hpp"

namespace cloud {

namespace {

constexpr const char* kActivationKey = "pro.activated";
constexpr const char* kModuleNspResource = "romfs:/anycloud.nsp";
constexpr const char* kHeartbeatPath = "sdmc:/anycloud/heartbeat";
constexpr const char* kPlayerStatePath = "sdmc:/anycloud/player.state";
constexpr const char* kPlaylistPath = "sdmc:/anycloud/playlist.txt";
constexpr const char* kPlayerCommandPath = "sdmc:/anycloud/player.cmd";
constexpr const char* kDownloadsDir = "sdmc:/anycloud/downloads";

/// 读一个小文本文件。与模块那侧的 common.c 是同一套协议，两边各写一份解析。
bool readTextFile(const char* path, char* out, size_t cap) {
    if (cap == 0)
        return false;
    out[0] = '\0';

    FILE* file = fopen(path, "rb");
    if (!file)
        return false;
    size_t read = fread(out, 1, cap - 1, file);
    fclose(file);
    out[read] = '\0';
    return true;
}

bool writeTextFile(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    if (!file)
        return false;
    size_t length = strlen(text);
    bool ok = fwrite(text, 1, length, file) == length;
    fclose(file);
    return ok;
}

/// atmosphere/contents/<tid>/ —— 目录名是不带 0x 的大写十六进制。
std::string moduleContentsDir() {
    char buffer[96];
    snprintf(buffer, sizeof(buffer), "sdmc:/atmosphere/contents/%016llX",
             kProModuleTitleId);
    return buffer;
}

bool fileExists(const char* path) {
    struct stat info;
    return stat(path, &info) == 0;
}

/// mkdir -p，已存在不算失败。最后一段也要建 —— 只在前缀的 '/' 上动手的话，
/// "…/<tid>/flags" 这种以叶子结尾的路径永远建不出最后一层。
void makeDirectoryTree(const std::string& path) {
    std::string current;
    for (size_t i = 0; i < path.size(); i++) {
        current.push_back(path[i]);
        if (path[i] == '/')
            mkdir(current.c_str(), 0777);
    }
    if (!path.empty() && path.back() != '/')
        mkdir(path.c_str(), 0777);
}

}  // namespace

bool proActivated() {
    return nxkit::Config::instance().getBool(kActivationKey, false);
}

void setProActivated(bool value) {
    auto& config = nxkit::Config::instance();
    config.setBool(kActivationKey, value);
    config.save();
}

bool proModuleAlive() {
    return fileExists(kHeartbeatPath);
}

bool proModuleAvailable() {
    return proModuleState() == ProModuleState::Running;
}

/// 读 "key=value" 一行行的状态文件。找不到返回空字符串。
std::string stateValue(const std::string& text, const std::string& key) {
    const std::string prefix = key + "=";
    size_t start = text.find(prefix);
    if (start == std::string::npos)
        return std::string();
    start += prefix.size();
    size_t end = text.find('\n', start);
    if (end == std::string::npos)
        end = text.size();
    return text.substr(start, end - start);
}

/// stoll 在空串上会抛，状态文件里缺项是常态。
long long parseLong(const std::string& text) {
    if (text.empty())
        return 0;
    char* end = nullptr;
    long long value = strtoll(text.c_str(), &end, 10);
    return end == text.c_str() ? 0 : value;
}

bool proModulePlaysAudio() {
    char buffer[1024];
    if (!readTextFile(kPlayerStatePath, buffer, sizeof(buffer)))
        return false;
    const std::string state = stateValue(buffer, "state");
    return state == "playing" || state == "paused";
}

void proSetPlaylist(const std::vector<std::string>& entries) {
    std::string text;
    for (const std::string& entry : entries) {
        text += entry;
        text += '\n';
    }
    writeTextFile(kPlaylistPath, text.c_str());
}

void proSendCommand(const std::string& command) {
    writeTextFile(kPlayerCommandPath, command.c_str());
}

void proRequestDownload(const std::string& id, const std::string& url,
                        const std::string& path,
                        const std::vector<std::string>& headers, long token) {
    std::string text;
    text += "token=" + std::to_string(token) + "\n";
    text += "url=" + url + "\n";
    text += "path=" + path + "\n";
    for (const std::string& header : headers) {
        if (header.empty())
            continue;
        text += "header=" + header + "\n";
    }

    std::string dir = std::string(kDownloadsDir);
    mkdir(dir.c_str(), 0777);
    std::string target = dir + "/" + id + ".req";
    FILE* file = fopen(target.c_str(), "wb");
    if (!file)
        return;
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
}

void proCancelDownload(const std::string& id) {
    std::string target = std::string(kDownloadsDir) + "/" + id + ".cancel";
    FILE* file = fopen(target.c_str(), "wb");
    if (file)
        fclose(file);
}

ProDownloadProgress proDownloadProgress(const std::string& id) {
    ProDownloadProgress progress;
    std::string target = std::string(kDownloadsDir) + "/" + id + ".state";
    char buffer[1024];
    if (!readTextFile(target.c_str(), buffer, sizeof(buffer)))
        return progress;

    progress.valid = true;
    progress.state = stateValue(buffer, "state");
    progress.received = parseLong(stateValue(buffer, "received"));
    progress.total = parseLong(stateValue(buffer, "total"));
    progress.error = stateValue(buffer, "error");
    return progress;
}

ProModuleState proModuleState() {
    std::string nsp = moduleContentsDir() + "/exefs.nsp";
    if (!fileExists(nsp.c_str()))
        return ProModuleState::NotInstalled;
    return proModuleAlive() ? ProModuleState::Running : ProModuleState::Installed;
}

bool proInstallModule() {
    FILE* source = fopen(kModuleNspResource, "rb");
    if (!source)
        return false;

    std::string dir = moduleContentsDir();
    makeDirectoryTree(dir);
    makeDirectoryTree(dir + "/flags");

    std::string target = dir + "/exefs.nsp";
    FILE* destination = fopen(target.c_str(), "wb");
    if (!destination) {
        fclose(source);
        return false;
    }

    char buffer[16384];
    size_t read = 0;
    bool ok = true;
    while ((read = fread(buffer, 1, sizeof(buffer), source)) > 0) {
        if (fwrite(buffer, 1, read, destination) != read) {
            ok = false;
            break;
        }
    }
    fclose(source);
    fclose(destination);

    if (!ok)
        return false;

    // 没有 boot2.flag，Atmosphere 开机时不会加载这个模块。
    FILE* flag = fopen((dir + "/flags/boot2.flag").c_str(), "wb");
    if (flag)
        fclose(flag);

    return true;
}

}  // namespace cloud