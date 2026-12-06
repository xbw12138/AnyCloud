//
// cloud: random access reader for zip archives (store + deflate entries).
//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cloud {

struct ZipEntryInfo {
    std::string name;
    uint64_t size = 0;
    uint64_t compressedSize = 0;
    bool encrypted = false;
};

/// Reads individual members of a zip without unpacking it to disk. Used by the
/// EPUB parser, the bookshelf (covers / metadata) and the comic reader.
class ZipReader {
public:
    ZipReader() = default;
    ~ZipReader();

    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;

    bool open(const std::string& path, std::string* error);
    bool isOpen() const { return this->file != nullptr; }

    /// Central directory listing in archive order.
    const std::vector<ZipEntryInfo>& entries() const { return this->listing; }

    /// Reads one entry by its archive path. Encrypted entries and entries
    /// larger than 64 MB are rejected.
    bool read(const std::string& name, std::string* out,
              std::string* error) const;

private:
    struct Entry {
        std::string name;
        uint16_t flags = 0;
        uint16_t method = 0;
        uint64_t compressedSize = 0;
        uint64_t size = 0;
        uint64_t localOffset = 0;
    };

    FILE* file = nullptr;
    uint64_t archiveSize = 0;
    std::vector<Entry> records;
    std::vector<ZipEntryInfo> listing;
};

}  // namespace cloud
