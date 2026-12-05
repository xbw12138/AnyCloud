//
// cloud: saved drive accounts, so several SMB shares can live side by side.
//

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/smb_session.hpp"

namespace cloud {

/// One saved account. Cloud drives keep a single implicit account, SMB shares
/// are stored here (one entry per server/share pair).
struct Connection {
    /// Stable and unique, used inside the provider id ("smb:<id>").
    std::string id;
    /// Provider kind, e.g. "smb".
    std::string provider;
    /// Display name, e.g. the share name.
    std::string name;

    bool valid() const { return !id.empty() && !provider.empty(); }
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

    std::string nextIdLocked(const std::string& provider) const;

    mutable std::mutex mutex;
    std::vector<Connection> connections;
};

}  // namespace cloud
