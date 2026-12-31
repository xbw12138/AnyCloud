//
// cloud: Pro（后台下载）的解锁状态与 sysmodule 安装。
//

#include "cloud/util/pro_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>

#include <borealis.hpp>
#include <cpr/async.h>
#include <nlohmann/json.hpp>

#include "cloud/util/error_log.hpp"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"

namespace cloud {

namespace {

constexpr const char* kActivationKey = "pro.activated";
/// 授权成功后把码本身也记下来：换设备、重装模块、导出配置备份之后都还能知道
/// 当初是哪个码解的锁，也方便用户对着后台核对自己的授权。
constexpr const char* kActivationCodeKey = "pro.code";
constexpr const char* kModuleNspResource = "romfs:/anycloud.nsp";
constexpr const char* kCaCertResource = "romfs:/cacert.pem";
constexpr const char* kHeartbeatPath = "sdmc:/anycloud/heartbeat";
constexpr const char* kCaCertPath = "sdmc:/anycloud/cacert.pem";
constexpr const char* kDownloadsDir = "sdmc:/anycloud/downloads";
constexpr const char* kOverlayResource = "romfs:/ovl-anycloud.ovl";
constexpr const char* kOverlayDir = "sdmc:/switch/.overlays";
constexpr const char* kOverlayPath = "sdmc:/switch/.overlays/ovl-anycloud.ovl";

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

/// 把 romfs 里的文件拷到卡上。
bool copyResource(const char* resource, const char* target) {
    FILE* source = fopen(resource, "rb");
    if (!source)
        return false;

    FILE* destination = fopen(target, "wb");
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
    return ok;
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

/// 单按钮的结果卡。授权这条路上要说的都是「事后会找不到」的事（要重启、面板要靠
/// Tesla），toast 一闪就没了，所以一律用弹窗。
void proNotice(const char* key) {
    brls::Dialog* dialog = new brls::Dialog(brls::getStr(key));
    dialog->addButton(brls::getStr("cloud/profile/ok"), [] {});
    dialog->open();
}

/// 递归删掉一个目录。remove() 只删文件，目录得自己走一遍。
void removeTree(const std::string& path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0)
        return;
    if (!S_ISDIR(info.st_mode)) {
        remove(path.c_str());
        return;
    }

    DIR* dir = opendir(path.c_str());
    if (dir != nullptr) {
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;
            removeTree(path + "/" + entry->d_name);
        }
        closedir(dir);
    }
    rmdir(path.c_str());
}

}  // namespace

bool proActivated() {
    return nxkit::Config::instance().getBool(kActivationKey, false);
}

std::string proCodeStored() {
    return nxkit::Config::instance().getString(kActivationCodeKey, std::string());
}

void setProActivated(bool value) {
    auto& config = nxkit::Config::instance();
    config.setBool(kActivationKey, value);
    // 取消授权时把码一起清掉：那是唯一该重新问码的情形。
    if (!value)
        config.remove(kActivationCodeKey);
    config.save();
}

void validateProCode(const std::string& code,
                     std::function<void(bool, const std::string&)> onDone) {
    // 授权码不区分大小写：键盘大小写混着来是常态，后台统一转大写，app 这侧也
    // 统一转 —— 否则用户输小写就被拒，还得猜是不是自己打错了。
    std::string upper;
    upper.reserve(code.size());
    for (char c : code)
        upper.push_back((char)toupper((unsigned char)c));

    cpr::async([upper, onDone] {
        nxkit::HttpClient client;
        client.setBaseUrl("https://ecfun.cc");
        client.setTimeout(8000);
        nlohmann::json body = {
            {"code", upper},
            {"deviceId", ErrorLog::instance().deviceId()},
        };
        nxkit::HttpResult result = client.postJson("/api/v1/activation", {}, body);
        if (!result.ok) {
            onDone(false, result.error.empty() ? "网络不可达" : result.error);
            return;
        }
        nlohmann::json reply = result.json();
        if (reply.is_discarded()) {
            onDone(false, "后台回的不是 JSON");
            return;
        }
        const bool ok = reply.value("ok", false);
        if (ok) {
            // 授权结果落本地配置：之后卸载再安装模块（插卡、重刷、换 sysmodule）
            // 都不该再问一遍码 —— 资格是设备级的，不是安装级的。
            setProActivated(true);
            nxkit::Config::instance().setString(kActivationCodeKey, upper);
            nxkit::Config::instance().save();
        }
        onDone(ok, reply.value("message", std::string()));
    });
}

void activatePro() {
    setProActivated(true);
    if (!proInstallModule()) {
        proNotice("cloud/settings/pro_install_failed");
        return;
    }

    // overlay 跟 sysmodule 一块装：那个面板是给「后台下载」用的，用户解锁了才需要。
    // 放在启动时无条件拷的话，没用 Pro 的人也多一次写卡。
    //
    // 而 overlay 是被 Tesla 的 nx-ovlloader 加载进当前进程的 —— 用户没装 Tesla 的
    // 话，这个 .ovl 就只是躺在 switch/.overlays/ 里的一个文件，没有任何东西会去
    // 打开它。所以先看一眼菜单在不在，不在就说清楚，免得用户以为面板坏了。
    ensureOverlay();
    struct stat teslaMenu {};
    if (stat("sdmc:/switch/.overlays/ovlmenu.ovl", &teslaMenu) != 0) {
        proNotice("cloud/settings/pro_needs_tesla");
        return;
    }
    proNotice("cloud/settings/pro_reboot_warn");
}

/// 模块每 5 秒写一次心跳。只看「文件在不在」不够：模块挂掉或者卡死之后那个文件
/// 还留在卡上，app 会一直把任务交给一个不干活的人，也永远回落到前台那条路。
/// 半分钟没动就算不在。
bool proModuleAlive() {
    struct stat info;
    if (stat(kHeartbeatPath, &info) != 0)
        return false;
    return time(nullptr) - info.st_mtime <= 30;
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

    // 上一次的终态得清掉。留着的话重试同一个 id 时，pollModuleTask 第一次轮询
    // 就读到旧的 done / error，当场把任务定死，模块随后写的新状态没人再看。
    remove((dir + "/" + id + ".state").c_str());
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
    std::string dir = moduleContentsDir();
    makeDirectoryTree(dir);
    makeDirectoryTree(dir + "/flags");

    if (!copyResource(kModuleNspResource, (dir + "/exefs.nsp").c_str()))
        return false;

    // 没有 boot2.flag，Atmosphere 开机时不会加载这个模块。
    FILE* flag = fopen((dir + "/flags/boot2.flag").c_str(), "wb");
    if (flag)
        fclose(flag);

    return true;
}

void proUninstallModule() {
    // 只卸模块，不动授权：资格是设备级的，卸的是开机路径里那份 sysmodule。原先
    // 这里顺手 setProActivated(false)，于是「卸了再装」又要把码输一遍 —— 真机上
    // 用户点卸载、再点安装，键盘又弹出来，就是这一行。
    removeTree(moduleContentsDir());
}

bool ensureModuleCaCert() {
    if (fileExists(kCaCertPath))
        return true;
    return copyResource(kCaCertResource, kCaCertPath);
}

void proWriteTaskState(const std::string& id, const std::string& name,
                       const std::string& state, uint64_t received,
                       uint64_t total, const std::string& error) {
    std::string text = "name=" + name + "\nstate=" + state + "\nreceived=" +
                       std::to_string(received) + "\ntotal=" +
                       std::to_string(total);
    if (!error.empty())
        text += "\nerror=" + error;
    text += "\n";

    std::string target = std::string(kDownloadsDir) + "/" + id + ".state";
    FILE* file = fopen(target.c_str(), "wb");
    if (!file)
        return;
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
}

bool ensureOverlay() {
    makeDirectoryTree(kOverlayDir);
    // 每次都拷，不比大小也不比时间：overlay 会随 app 一起改版，而「不存在才拷」
    // 会让老版本一直留在卡上。一个几百 KB 的文件，启动时写一次不算开销。
    return copyResource(kOverlayResource, kOverlayPath);
}

}  // namespace cloud