//
// cloud: registry of available drive providers.
//

#include "cloud/drive/drive_manager.hpp"

#include <utility>

#include "cloud/drive/aliyun_drive.hpp"
#include "cloud/drive/baidu_drive.hpp"
#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/ctfile_drive.hpp"
#include "cloud/drive/ctyun_drive.hpp"
#include "cloud/drive/drive115.hpp"
#include "cloud/drive/jellyfin_drive.hpp"
#include "cloud/drive/quark_drive.hpp"
#include "cloud/drive/smb_bridge.hpp"
#include "cloud/drive/smb_drive.hpp"
#include "cloud/drive/thunder_drive.hpp"
#include "cloud/drive/webdav_drive.hpp"
#include "cloud/drive/yun139_drive.hpp"
#include "nxkit/auth_store.hpp"

namespace cloud {

namespace {

struct KindEntry {
    const char* kind;
    const char* label;
};

/// Drive types in tab order. Every type keeps at least one account, otherwise
/// its login form would have no connection to write the credentials to.
const KindEntry kKinds[] = {
    {"quark", "夸克网盘"},
    {"aliyun", "阿里云盘"},
    {"115", "115网盘"},
    {"baidu", "百度网盘"},
    {"189", "天翼云盘"},
    // 移动云盘 139 / 迅雷云盘 / 城通网盘先不对外露出：
    //   - 139 真机登录后拉不到列表；
    //   - 迅雷列表要人机校验令牌，用安卓客户端身份有封号风险；
    //   - 城通的开放接口只对会员开放，普通账号拿不到 session。
    // provider 代码都保留，加回这里即可启用。
    {"smb", "网络邻居(smb)"},
    {"webdav", "WebDAV"},
    // 飞牛私有云（fnOS）没有给第三方准备长期有效的 HTTP token：文件浏览走它自带
    // 的 WebDAV（默认 5005，要在 NAS 的「设置 → 文件共享协议」里手动开），媒体库
    // 走 8005 上的 Emby/Jellyfin 兼容接口。两条路 AnyCloud 都已经实现了，所以这
    // 一源只是「预设好端口的 WebDAV 入口」，不另写一个 provider。
    {"fnos", "飞牛私有云"},
    {"jellyfin", "Jellyfin / Emby"},
};

std::shared_ptr<DriveProvider> createProvider(const Connection& connection) {
    const std::string& kind = connection.provider;
    if (kind == "quark") return std::make_shared<QuarkDrive>(connection);
    if (kind == "aliyun") return std::make_shared<AliyunDrive>(connection);
    if (kind == "115") return std::make_shared<Drive115>(connection);
    if (kind == "baidu") return std::make_shared<BaiduDrive>(connection);
    if (kind == "189") return std::make_shared<CtyunDrive>(connection);
    if (kind == "139") return std::make_shared<Yun139Drive>(connection);
    if (kind == "xunlei") return std::make_shared<ThunderDrive>(connection);
    if (kind == "ctfile") return std::make_shared<CtfileDrive>(connection);
    if (kind == "smb") return std::make_shared<SmbDrive>(connection);
    if (kind == "webdav") return std::make_shared<WebDavDrive>(connection);
    // 飞牛私有云的文件浏览就是 WebDAV，用同一个实现。
    if (kind == "fnos") return std::make_shared<WebDavDrive>(connection);
    if (kind == "jellyfin") return std::make_shared<JellyfinDrive>(connection);
    return nullptr;
}

/// Last account used for one drive type, so switching back to a type lands on
/// the account the user picked instead of the first one.
std::string activeKey(const std::string& kind) {
    return "cloud.active_kind." + kind;
}

}  // namespace

DriveManager& DriveManager::instance() {
    static DriveManager manager;
    return manager;
}

void DriveManager::setCurrent(const std::string& id) {
    for (auto& provider : providerList) {
        if (provider->id() != id) continue;
        active = provider;
        switchGeneration++;
        nxkit::AuthStore& store = nxkit::AuthStore::instance();
        store.set("cloud.active_provider", provider->id());
        store.set(activeKey(provider->kind()), provider->id());
        return;
    }
}

std::shared_ptr<DriveProvider> DriveManager::find(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& provider : providerList)
        if (provider->id() == id) return provider;
    // Records written before drives kept several accounts stored the bare type
    // as the provider id, e.g. "quark" instead of "quark:quark1".
    if (id.find(':') == std::string::npos) return findKind(id);
    return nullptr;
}

std::shared_ptr<DriveProvider> DriveManager::findByNameOrId(
    const std::string& key) const {
    if (key.empty()) return nullptr;
    for (const auto& provider : providerList)
        if (provider->id() == key || provider->name() == key) return provider;
    for (const auto& provider : providerList)
        if (provider->kind() == key) return provider;
    return nullptr;
}

std::shared_ptr<DriveProvider> DriveManager::findKind(
    const std::string& kind) const {
    if (kind.empty()) return nullptr;
    if (active && active->kind() == kind) return active;
    // Land on the account the user picked last instead of the first one.
    const std::string saved =
        nxkit::AuthStore::instance().get(activeKey(kind));
    if (!saved.empty())
        for (const auto& provider : providerList)
            if (provider->id() == saved) return provider;
    for (const auto& provider : providerList)
        if (provider->kind() == kind) return provider;
    return nullptr;
}

void DriveManager::init() {
    // Every drive type needs an account before a provider can be built for it.
    // Shares are the exception: without a saved server the picker offers the
    // form itself, so an empty "smb" entry would only be clutter.
    auto& connections = ConnectionStore::instance();
    for (const auto& entry : kKinds) {
        if (std::string(entry.kind) == "smb") continue;
        if (connections.byProvider(entry.kind).empty())
            connections.add(entry.kind, entry.label);
    }
    this->rebuild();
}

void DriveManager::rebuild() {
    const std::string activeId = active ? active->id() : std::string();

    // Drop the credentials of the shares that are about to be rebuilt, so a
    // removed connection cannot keep serving through the local bridge.
    for (auto& provider : providerList) {
        if (auto smb = std::dynamic_pointer_cast<SmbDrive>(provider))
            SmbBridge::instance().removeConfig(smb->connectionId());
    }

    providerList.clear();
    auto& connections = ConnectionStore::instance();
    for (const auto& entry : kKinds) {
        for (const auto& connection : connections.byProvider(entry.kind)) {
            auto provider = createProvider(connection);
            if (!provider) continue;
            provider->loadCredentials();
            providerList.push_back(std::move(provider));
        }
    }

    active.reset();
    for (auto& provider : providerList)
        if (provider->id() == activeId) active = provider;
    if (!active)
        active = find(nxkit::AuthStore::instance().get("cloud.active_provider"));
    if (!active && !providerList.empty()) active = providerList.front();
    switchGeneration++;
}

void DriveManager::reloadConnections() { this->rebuild(); }

}  // namespace cloud
