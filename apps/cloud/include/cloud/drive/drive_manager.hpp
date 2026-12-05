//
// cloud: registry of available drive providers.
//

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// Owns every known provider and tracks the active one.
class DriveManager {
public:
    static DriveManager& instance();

    void registerProvider(std::shared_ptr<DriveProvider> provider);
    std::vector<std::shared_ptr<DriveProvider>>& providers() { return providerList; }

    /// The active provider, never null after init() (defaults to Quark).
    std::shared_ptr<DriveProvider> current() const { return active; }
    void setCurrent(const std::string& id);
    /// Resolves a provider by its stable id (nullptr when unknown/removed).
    std::shared_ptr<DriveProvider> find(const std::string& id) const;
    /// Resolves a provider by id or by its display name.
    std::shared_ptr<DriveProvider> findByNameOrId(const std::string& key) const;
    /// One provider per drive type: the active account when it matches,
    /// otherwise the last used account of that type.
    std::shared_ptr<DriveProvider> findKind(const std::string& kind) const;

    /// Bumped every time the active provider changes, so pages built against
    /// the old one know they have to reload when they come back on screen.
    int generation() const { return switchGeneration; }

    /// Registers built-in providers and loads their credentials.
    void init();

    /// Rebuilds the SMB providers from the saved connections, keeping the
    /// active share when it still exists.
    void reloadConnections();

private:
    DriveManager() = default;

    std::vector<std::shared_ptr<DriveProvider>> providerList;
    std::shared_ptr<DriveProvider> active;
    int switchGeneration = 0;
};

}  // namespace cloud
