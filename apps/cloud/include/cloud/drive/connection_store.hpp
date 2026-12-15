//
// cloud: saved drive accounts, so several SMB shares can live side by side.
//

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/smb_session.hpp"
#include "nxkit/auth_store.hpp"

namespace cloud {

/// One saved account. Every drive (cloud, network share, media server) keeps
/// one entry per account, so several accounts of the same service can be
/// switched between without overwriting each other.
struct Connection {
    /// Stable and unique, used inside the provider id ("quark:<id>").
    std::string id;
    /// Provider kind, e.g. "smb".
    std::string provider;
    /// Display name, e.g. the share name or the account name.
    std::string name;

    bool valid() const { return !id.empty() && !provider.empty(); }
};

/// Credentials of one saved account. Fields are namespaced by the connection,
/// so two accounts of the same service keep separate cookies / tokens:
///   cloud.conn.<provider>.<id>.<field>
class CredentialStore {
public:
    CredentialStore() = default;
    CredentialStore(const std::string& provider, const std::string& connectionId)
        : prefix("cloud.conn." + provider + "." + connectionId + ".") {}

    std::string get(const std::string& field) const {
        return nxkit::AuthStore::instance().get(this->prefix + field);
    }
    void set(const std::string& field, const std::string& value) const {
        nxkit::AuthStore::instance().set(this->prefix + field, value);
    }
    void remove(const std::string& field) const {
        nxkit::AuthStore::instance().remove(this->prefix + field);
    }

private:
    std::string prefix;
};

/// Persists saved connections and their credentials in Config (AuthStore).
/// Keys:
///   cloud.connections          -> [{id, provider, name}, ...]
///   cloud.conn.smb.<id>        -> {server, share, user, password, signed_out}
///   cloud.active_connection    -> id of the last used SMB share
class ConnectionStore {
public:
    static ConnectionStore& instance();

    /// Re-reads the saved list, e.g. after a config backup was imported.
    void reload();

    std::vector<Connection> list() const;
    std::vector<Connection> byProvider(const std::string& provider) const;
    /// Invalid Connection when the id is unknown.
    Connection find(const std::string& id) const;

    /// Adds an account of any provider, without credentials. `name` falls back
    /// to the provider name; duplicate names get " (2)" ... appended.
    Connection add(const std::string& provider, const std::string& name);
    /// Renames an account, keeping the name unique inside the provider.
    void rename(const std::string& id, const std::string& name);
    /// Forgets an account and every credential stored for it.
    void remove(const std::string& id);

    /// Adds an SMB share. An empty name falls back to the share / server name,
    /// duplicate names get " (2)" ... appended.
    Connection addSmb(const std::string& name, const SmbConfig& config);
    /// Updates an existing share, keeping its name when `name` is empty.
    void updateSmb(const std::string& id, const std::string& name,
                   const SmbConfig& config);

    SmbConfig smbConfig(const std::string& id) const;
    bool smbSignedOut(const std::string& id) const;
    void setSmbSignedOut(const std::string& id, bool signedOut);

    /// Unique display name for a provider, appending " (n)" when needed.
    std::string makeName(const std::string& provider,
                         const std::string& base) const;

private:
    ConnectionStore();

    void loadLocked();
    void saveLocked() const;
    /// Turns the single old cloud.smb.* share into a saved connection.
    void migrateLegacySmb();
    /// Turns every single-account cloud drive's old keys into its first
    /// connection, so an update keeps the account that was already signed in.
    void migrateLegacyDrives();

    std::string nextIdLocked(const std::string& provider);

    mutable std::mutex mutex;
    std::vector<Connection> connections;
};

}  // namespace cloud
