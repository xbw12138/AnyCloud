//
// cloud: registry of available drive providers.
//

#include "cloud/drive/drive_manager.hpp"

#include <algorithm>

#include "cloud/drive/aliyun_drive.hpp"
#include "cloud/drive/baidu_drive.hpp"
#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive115.hpp"
#include "cloud/drive/quark_drive.hpp"
#include "cloud/drive/smb_bridge.hpp"
#include "cloud/drive/smb_drive.hpp"
#include "cloud/drive/webdav_drive.hpp"
#include "nxkit/auth_store.hpp"

namespace cloud {

namespace {

/// Prefix of a saved share's provider id ("smb:<connection>").
const char* kSmbIdPrefix = "smb:";

}  // namespace

DriveManager& DriveManager::instance() {
    static DriveManager manager;
    return manager;
}

void DriveManager::registerProvider(std::shared_ptr<DriveProvider> provider) {
    providerList.push_back(std::move(provider));
}

void DriveManager::setCurrent(const std::string& id) {
    for (auto& provider : providerList) {
        if (provider->id() == id) {
            active = provider;
            switchGeneration++;
            nxkit::AuthStore& store = nxkit::AuthStore::instance();
            store.set("cloud.active_provider", provider->id());
            if (provider->kind() == "smb")
                store.set("cloud.active_connection",
                          provider->id().substr(std::string(kSmbIdPrefix).size()));
            else
                store.remove("cloud.active_connection");
            return;
        }
    }
}

std::shared_ptr<DriveProvider> DriveManager::find(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& provider : providerList)
        if (provider->id() == id) return provider;
    // Records written before several shares were supported stored the bare
    // type as the provider id.
    if (id == "smb") {
        for (const auto& provider : providerList)
            if (provider->kind() == "smb") return provider;
    }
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
    // Land on the share the user picked last instead of the first one.
    if (kind == "smb") {
        const std::string saved =
            nxkit::AuthStore::instance().get("cloud.active_connection");
        if (!saved.empty()) {
            const std::string id = std::string(kSmbIdPrefix) + saved;
            for (const auto& provider : providerList)
                if (provider->id() == id) return provider;
        }
    }
    for (const auto& provider : providerList)
        if (provider->kind() == kind) return provider;
    return nullptr;
}

void DriveManager::init() {
    registerProvider(std::make_shared<QuarkDrive>());
    registerProvider(std::make_shared<AliyunDrive>());
    registerProvider(std::make_shared<Drive115>());
    registerProvider(std::make_shared<BaiduDrive>());
    // Every saved share is its own provider, named after the connection.
    for (const auto& connection : ConnectionStore::instance().byProvider("smb"))
        registerProvider(std::make_shared<SmbDrive>(connection));
    registerProvider(std::make_shared<WebDavDrive>());
    for (auto& provider : providerList) provider->loadCredentials();

    // Keep the drive the user picked last time.
    nxkit::AuthStore& store = nxkit::AuthStore::instance();
    if (auto provider = find(store.get("cloud.active_provider")))
        setCurrent(provider->id());
    else if (auto provider =
                 find(std::string(kSmbIdPrefix) +
                      store.get("cloud.active_connection")))
        setCurrent(provider->id());
    if (!active && !providerList.empty()) active = providerList.front();
}

void DriveManager::reloadConnections() {
    const std::string activeId = active ? active->id() : std::string();

    // Drop the credentials of the shares that are about to be rebuilt, so a
    // removed connection cannot keep serving through the local bridge.
    for (auto& provider : providerList) {
        if (auto smb = std::dynamic_pointer_cast<SmbDrive>(provider))
            SmbBridge::instance().removeConfig(smb->connectionId());
    }

    providerList.erase(
        std::remove_if(providerList.begin(), providerList.end(),
                       [](const std::shared_ptr<DriveProvider>& provider) {
                           return provider->kind() == "smb";
                       }),
        providerList.end());

    std::vector<std::shared_ptr<DriveProvider>> shares;
    for (const auto& connection : ConnectionStore::instance().byProvider("smb")) {
        auto drive = std::make_shared<SmbDrive>(connection);
        drive->loadCredentials();
        shares.push_back(drive);
    }
    // Keep the original tab order: shares sit between Baidu and WebDAV.
    auto position = providerList.end();
    for (auto it = providerList.begin(); it != providerList.end(); ++it) {
        if ((*it)->kind() == "webdav") {
            position = it;
            break;
        }
    }
    providerList.insert(position, shares.begin(), shares.end());

    active.reset();
    for (auto& provider : providerList)
        if (provider->id() == activeId) active = provider;
    if (!active)
        active = find(std::string(kSmbIdPrefix) +
                      nxkit::AuthStore::instance().get("cloud.active_connection"));
    if (!active && !providerList.empty()) active = providerList.front();
    switchGeneration++;
}

}  // namespace cloud
