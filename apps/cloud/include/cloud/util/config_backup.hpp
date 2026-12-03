//
// cloud: portable backup of config.json + playback / recent stores.
//

#pragma once

#include <string>

namespace cloud {

struct ConfigBackupResult {
    bool ok = false;
    /// Written archive (export) or the safety copy made before an import.
    std::string path;
    /// Short technical reason, already a user-facing i18n key when it is ours.
    std::string error;
};

/// Directory holding the exported archives. On the console this is
/// sdmc:/switch/AnyCloud/backup/, so the file can be copied from a PC.
std::string configBackupDirectory();

/// Suggested file name for a new export, e.g. anycloud-backup-20261204-1830.zip
std::string configBackupPath();

/// Packs config.json, positions.json and recent.json into a zip (stored, no
/// compression: the JSON is small and this keeps the writer tiny).
/// Note: config.json contains account credentials.
ConfigBackupResult exportConfigBackup(const std::string& zipPath);

/// Backs up the current state to configBackupDirectory(), then replaces
/// config.json / positions.json / recent.json with the archive's copies and
/// reloads every store in memory.
ConfigBackupResult importConfigBackup(const std::string& zipPath);

}  // namespace cloud
