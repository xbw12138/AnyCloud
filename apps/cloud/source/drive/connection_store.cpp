//
// cloud: saved drive accounts, so several SMB shares can live side by side.
//

#include "cloud/drive/connection_store.hpp"

#include <cstdlib>

#include <nlohmann/json.hpp>

#include "nxkit/auth_store.hpp"

namespace cloud {

namespace {

const char* kKeyList = "cloud.connections";
const char* kSmbPrefix = "cloud.conn.smb.";
const char* kKeyActiveConnection = "cloud.active_connection";
/// Monotonic id counter per provider, so a removed account never hands its
/// stale credentials to the next one ("quark2" stays retired).
const char* kKeySeqPrefix = "cloud.conn_seq.";

/// Old single-account keys, migrated once into the connection list.
struct LegacyField {
    const char* key;
    const char* field;
};

struct LegacyAccount {
    const char* provider;
    const char* label;
    std::vector<LegacyField> fields;
};

const std::vector<LegacyAccount>& legacyAccounts() {
    static const std::vector<LegacyAccount> accounts = {
        {"quark",
         "夸克网盘",
         {{"cloud.quark.cookie", "cookie"},
          {"cloud.quark.nickname", "nickname"}}},
        {"aliyun",
         "阿里云盘",
         {{"cloud.aliyun.refresh_token", "refresh_token"},
          {"cloud.aliyun.access_token", "access_token"},
          {"cloud.aliyun.drive_id", "drive_id"},
          {"cloud.aliyun.nickname", "nickname"},
          {"cloud.aliyun.expires_at", "expires_at"}}},
        {"115",
         "115网盘",
         {{"cloud.115.cookie", "cookie"},
          {"cloud.115.nickname", "nickname"}}},
        {"baidu",
         "百度网盘",
         {{"cloud.baidu.cookie", "cookie"},
          {"cloud.baidu.uid", "uid"},
          {"cloud.baidu.nickname", "nickname"}}},
        {"webdav",
         "WebDAV",
         {{"cloud.webdav.url", "url"},
          {"cloud.webdav.user", "user"},
          {"cloud.webdav.password", "password"},
          {"cloud.webdav.signed_out", "signed_out"}}},
        {"jellyfin",
         "Jellyfin / Emby",
         {{"cloud.jellyfin.url", "url"},
          {"cloud.jellyfin.user", "user"},
          {"cloud.jellyfin.password", "password"},
          {"cloud.jellyfin.token", "token"},
          {"cloud.jellyfin.user_id", "user_id"},
          {"cloud.jellyfin.signed_out", "signed_out"}}},
    };
    return accounts;
}

const LegacyAccount* findLegacyAccount(const std::string& provider) {
    for (const auto& account : legacyAccounts())
        if (provider == account.provider) return &account;
    return nullptr;
}

/// Old single-share keys, migrated once into the connection list.
const char* kLegacyServer = "cloud.smb.server";
const char* kLegacyShare = "cloud.smb.share";
const char* kLegacyUser = "cloud.smb.user";
const char* kLegacyPassword = "cloud.smb.password";
const char* kLegacySignedOut = "cloud.smb.signed_out";

std::string smbKey(const std::string& id) {
    return std::string(kSmbPrefix) + id;
}

/// Share name when set, otherwise the server: a readable default for the
/// account list.
std::string defaultSmbName(const SmbConfig& config) {
    return config.share.empty() ? config.server : config.share;
}

std::string encodeSmb(const SmbConfig& config, bool signedOut) {
    nlohmann::json root;
    root["server"] = config.server;
    root["share"] = config.share;
    root["user"] = config.user;
    root["password"] = config.password;
    root["signed_out"] = signedOut;
    return root.dump();
}

SmbConfig decodeSmb(const std::string& text, bool* signedOut = nullptr) {
    SmbConfig config;
    if (signedOut) *signedOut = false;
    const nlohmann::json root =
        nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return config;
    config.server = root.value("server", std::string());
    config.share = root.value("share", std::string());
    config.user = root.value("user", std::string());
    config.password = root.value("password", std::string());
    if (signedOut) *signedOut = root.value("signed_out", false);
    return config;
}

}  // namespace

ConnectionStore& ConnectionStore::instance() {
    static ConnectionStore store;
    return store;
}

ConnectionStore::ConnectionStore() { this->reload(); }

void ConnectionStore::reload() {
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        this->loadLocked();
    }
    this->migrateLegacySmb();
    this->migrateLegacyDrives();
}

std::vector<Connection> ConnectionStore::list() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->connections;
}

std::vector<Connection> ConnectionStore::byProvider(
    const std::string& provider) const {
    std::lock_guard<std::mutex> lock(this->mutex);
    std::vector<Connection> result;
    for (const auto& connection : this->connections)
        if (connection.provider == provider) result.push_back(connection);
    return result;
}

Connection ConnectionStore::find(const std::string& id) const {
    if (id.empty()) return Connection();
    std::lock_guard<std::mutex> lock(this->mutex);
    for (const auto& connection : this->connections)
        if (connection.id == id) return connection;
    return Connection();
}

std::string ConnectionStore::makeName(const std::string& provider,
                                      const std::string& base) const {
    std::lock_guard<std::mutex> lock(this->mutex);
    const std::string root = base.empty() ? provider : base;
    std::string candidate = root;
    int suffix = 2;
    for (;;) {
        bool used = false;
        for (const auto& connection : this->connections) {
            if (connection.provider == provider && connection.name == candidate) {
                used = true;
                break;
            }
        }
        if (!used) return candidate;
        candidate = root + " (" + std::to_string(suffix++) + ")";
    }
}

Connection ConnectionStore::add(const std::string& provider,
                                const std::string& name) {
    const std::string unique = this->makeName(provider, name);

    std::lock_guard<std::mutex> lock(this->mutex);
    Connection connection;
    connection.id = this->nextIdLocked(provider);
    connection.provider = provider;
    connection.name = unique;
    this->connections.push_back(connection);
    this->saveLocked();
    return connection;
}

void ConnectionStore::rename(const std::string& id, const std::string& name) {
    if (id.empty() || name.empty()) return;
    const Connection existing = this->find(id);
    if (!existing.valid() || existing.name == name) return;

    const std::string unique = this->makeName(existing.provider, name);
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        for (auto& connection : this->connections) {
            if (connection.id != id) continue;
            connection.name = unique;
            break;
        }
        this->saveLocked();
    }
}

void ConnectionStore::remove(const std::string& id) {
    Connection removed;
    {
        std::lock_guard<std::mutex> lock(this->mutex);
        for (auto it = this->connections.begin(); it != this->connections.end();
             ++it) {
            if (it->id != id) continue;
            removed = *it;
            this->connections.erase(it);
            break;
        }
        if (!removed.valid()) return;
        this->saveLocked();
    }

    // Drop every credential of the account, so a later account reusing the
    // service never starts from a stale cookie.
    if (removed.provider == "smb") {
        nxkit::AuthStore::instance().remove(smbKey(removed.id));
        return;
    }
    if (const LegacyAccount* fields = findLegacyAccount(removed.provider)) {
        CredentialStore store(removed.provider, removed.id);
        for (const auto& field : fields->fields) store.remove(field.field);
    }
}

Connection ConnectionStore::addSmb(const std::string& name,
                                   const SmbConfig& config) {
    const std::string unique =
        this->makeName("smb", name.empty() ? defaultSmbName(config) : name);

    std::lock_guard<std::mutex> lock(this->mutex);
    Connection connection;
    connection.id = this->nextIdLocked("smb");
    connection.provider = "smb";
    connection.name = unique;
    this->connections.push_back(connection);

    nxkit::AuthStore::instance().set(smbKey(connection.id),
                                     encodeSmb(config, false));
    this->saveLocked();
    return connection;
}

void ConnectionStore::updateSmb(const std::string& id, const std::string& name,
                                const SmbConfig& config) {
    const Connection existing = this->find(id);
    if (!existing.valid()) return;

    // The stored name defaults to the share (or the server when the form is
    // switched to "all shares"). Recompute it when the target changed so the
    // account card does not keep the previous share's name.
    const SmbConfig previous = this->smbConfig(id);
    std::string desired = name;
    if (desired.empty() &&
        (previous.server != config.server || previous.share != config.share))
        desired = defaultSmbName(config);

    std::string unique = existing.name;
    if (!desired.empty() && desired != existing.name)
        unique = this->makeName("smb", desired);

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        for (auto& connection : this->connections) {
            if (connection.id != id) continue;
            connection.name = unique;
            break;
        }
    }

    nxkit::AuthStore::instance().set(smbKey(id), encodeSmb(config, false));
    std::lock_guard<std::mutex> lock(this->mutex);
    this->saveLocked();
}

SmbConfig ConnectionStore::smbConfig(const std::string& id) const {
    if (id.empty()) return SmbConfig();
    std::lock_guard<std::mutex> lock(this->mutex);
    const std::string text = nxkit::AuthStore::instance().get(smbKey(id));
    return decodeSmb(text);
}

bool ConnectionStore::smbSignedOut(const std::string& id) const {
    if (id.empty()) return false;
    std::lock_guard<std::mutex> lock(this->mutex);
    bool signedOut = false;
    decodeSmb(nxkit::AuthStore::instance().get(smbKey(id)), &signedOut);
    return signedOut;
}

void ConnectionStore::setSmbSignedOut(const std::string& id, bool signedOut) {
    if (id.empty()) return;
    std::lock_guard<std::mutex> lock(this->mutex);
    const SmbConfig config =
        decodeSmb(nxkit::AuthStore::instance().get(smbKey(id)));
    nxkit::AuthStore::instance().set(smbKey(id),
                                     encodeSmb(config, signedOut));
}

std::string ConnectionStore::nextIdLocked(
    const std::string& provider) {
    int next = 1;
    for (const auto& connection : this->connections) {
        if (connection.provider != provider) continue;
        if (connection.id.rfind(provider, 0) != 0) continue;
        if (connection.id.size() == provider.size()) continue;
        const int value = atoi(connection.id.c_str() + provider.size());
        if (value >= next) next = value + 1;
    }
    // Removed accounts leave no trace in the list, so the counter keeps their
    // ids retired instead of recycling the credentials still stored for them.
    const std::string seqKey = std::string(kKeySeqPrefix) + provider;
    const std::string saved = nxkit::AuthStore::instance().get(seqKey);
    if (!saved.empty()) {
        const int value = atoi(saved.c_str()) + 1;
        if (value > next) next = value;
    }
    nxkit::AuthStore::instance().set(seqKey, std::to_string(next));
    return provider + std::to_string(next);
}

void ConnectionStore::loadLocked() {
    const std::string text =
        nxkit::AuthStore::instance().get(kKeyList);
    this->connections.clear();
    if (text.empty()) return;

    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return;

    for (const auto& item : root) {
        if (!item.is_object()) continue;
        Connection connection;
        connection.id = item.value("id", std::string());
        connection.provider = item.value("provider", std::string());
        connection.name = item.value("name", std::string());
        if (!connection.valid()) continue;
        this->connections.push_back(std::move(connection));
    }
}

void ConnectionStore::saveLocked() const {
    nlohmann::json root = nlohmann::json::array();
    for (const auto& connection : this->connections) {
        root.push_back({{"id", connection.id},
                        {"provider", connection.provider},
                        {"name", connection.name}});
    }
    nxkit::AuthStore::instance().set(kKeyList, root.dump());
}

void ConnectionStore::migrateLegacySmb() {
    nxkit::AuthStore& store = nxkit::AuthStore::instance();
    const std::string server = store.get(kLegacyServer);
    if (server.empty()) return;

    {
        std::lock_guard<std::mutex> lock(this->mutex);
        for (const auto& connection : this->connections)
            if (connection.provider == "smb") return;
    }

    SmbConfig config;
    config.server = smbNormalizeServer(server);
    config.share = smbNormalize(store.get(kLegacyShare));
    if (config.share == "/") config.share.clear();
    else if (!config.share.empty() && config.share[0] == '/')
        config.share.erase(config.share.begin());
    config.user = store.get(kLegacyUser);
    config.password = store.get(kLegacyPassword);
    const bool signedOut = store.get(kLegacySignedOut) == "1";

    const Connection connection = this->addSmb("", config);
    if (signedOut) this->setSmbSignedOut(connection.id, true);
    store.set(kKeyActiveConnection, connection.id);

    store.remove(kLegacyServer);
    store.remove(kLegacyShare);
    store.remove(kLegacyUser);
    store.remove(kLegacyPassword);
    store.remove(kLegacySignedOut);
}

void ConnectionStore::migrateLegacyDrives() {
    nxkit::AuthStore& auth = nxkit::AuthStore::instance();
    for (const auto& legacy : legacyAccounts()) {
        bool hasData = false;
        for (const auto& field : legacy.fields)
            if (!auth.get(field.key).empty()) {
                hasData = true;
                break;
            }
        // Nothing stored, or the drive already has accounts: the old keys are
        // either absent or superseded by the per-account ones.
        if (!hasData || !this->byProvider(legacy.provider).empty()) continue;

        const Connection connection = this->add(legacy.provider, legacy.label);
        CredentialStore store(legacy.provider, connection.id);
        for (const auto& field : legacy.fields) {
            const std::string value = auth.get(field.key);
            if (!value.empty()) store.set(field.field, value);
            auth.remove(field.key);
        }
    }
}

}  // namespace cloud
