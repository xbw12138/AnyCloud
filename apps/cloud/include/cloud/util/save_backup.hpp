//
// cloud: game save backup (export a title's save data into a zip, restore it).
//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cloud {

/// One title's save data as listed from the console.
struct GameSave {
    uint64_t applicationId = 0;
    /// 16 lowercase hex digits, used for directory / file names.
    std::string titleId;
    /// NACP name of the title (falls back to the title id).
    std::string title;
    /// Size reported by the save data info reader.
    uint64_t size = 0;
    /// Newest local archive, empty when this title was never backed up.
    std::string backupPath;
    uint64_t backupSize = 0;
};

/// Which archive a restore / lookup targets. Every export keeps the previous
/// file around, so a bad save can be rolled back one step.
enum class SaveSlot { Latest, Previous };

struct SaveBackupResult {
    bool ok = false;
    std::string path;
    /// Empty when ok, otherwise a user-facing i18n key.
    std::string error;
};

/// Directory holding the per-title archives:
/// sdmc:/switch/AnyCloud/save/<titleid>/save.zip
std::string saveBackupDirectory();

/// Archive path for one slot, empty when it does not exist.
std::string saveArchivePath(const GameSave& save, SaveSlot slot);

/// Lists every title on the console that has save data. Blocks while the
/// console reports its titles, so call it from a worker thread.
std::vector<GameSave> listGameSaves();

/// Exports the title's save data into its archive directory, keeping the
/// earlier archive as "save-prev.zip".
SaveBackupResult exportGameSave(const GameSave& save);

/// Restores an archive into the title's save data. The current save data is
/// replaced, so callers should confirm first.
SaveBackupResult importGameSave(const GameSave& save, SaveSlot slot);

/// Restores an arbitrary archive (a cloud download) into the title's save data.
SaveBackupResult importGameSaveArchive(const GameSave& save,
                                       const std::string& zipPath);

}  // namespace cloud
