//
// cloud: archive extraction backed by libarchive.
//

#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace cloud {

struct ArchiveExtractResult {
    bool ok = false;
    int files = 0;
    uint64_t bytes = 0;
    std::string outputDir;
    std::string error;
};

/// Extracts whatever libarchive can read: zip, 7z, rar / rar5, tar, tar.gz,
/// tar.bz2, tar.xz, tar.zst, gz, bz2, xz, zst, iso and cpio. Names FatFs
/// rejects are rewritten to ASCII, unsafe entries ("../", absolute paths,
/// symlinks) are skipped.
///
/// `progress` receives the bytes written so far, the archive's total
/// uncompressed size (0 when the format cannot report it) and the file count,
/// which is what the extraction card draws its bar from.
ArchiveExtractResult extractArchive(
    const std::string& archivePath, const std::string& outputDir,
    const std::string& password = std::string(),
    const std::function<bool()>& cancelled = {},
    const std::function<void(uint64_t done, uint64_t total, int files,
                             const std::string& name)>& progress = {});

/// True when the failure means the archive is encrypted and needs a password.
bool archiveNeedsPassword(const std::string& error);

}  // namespace cloud
