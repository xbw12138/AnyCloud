//
// cloud: minimal "stored" zip writer shared by the backup modules.
//

#pragma once

#include <string>
#include <vector>

namespace cloud {

struct ZipWriteEntry {
    std::string name;
    std::string data;
};

/// Writes a zip archive with the "stored" method (no compression), UTF-8
/// names and no encryption. Both the in-app extractor and a PC unzip accept
/// it, and keeping the writer tiny is worth more than saving a few KB.
bool writeStoredZip(const std::string& path, std::vector<ZipWriteEntry>& entries);

}  // namespace cloud
