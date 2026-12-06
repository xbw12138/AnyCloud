//
// cloud: random access reader for zip archives (store + deflate entries).
//

#include "cloud/util/zip_reader.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace cloud {

namespace {

constexpr uint32_t kEocdSig = 0x06054b50;
constexpr uint32_t kZip64LocatorSig = 0x07064b50;
constexpr uint32_t kZip64EocdSig = 0x06064b50;
constexpr uint32_t kCentralSig = 0x02014b50;
constexpr uint32_t kLocalSig = 0x04034b50;

/// Largest member the readers accept: comic pages can be heavy, text entries
/// are far below this.
constexpr uint64_t kMaxEntrySize = 64ULL * 1024ULL * 1024ULL;

uint16_t rd16(const unsigned char* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

uint32_t rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint64_t rd64(const unsigned char* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

bool readAt(FILE* file, uint64_t offset, void* out, size_t size) {
    if (fseeko(file, (off_t)offset, SEEK_SET) != 0) return false;
    return fread(out, 1, size, file) == size;
}

}  // namespace

ZipReader::~ZipReader() {
    if (this->file) fclose(this->file);
}

bool ZipReader::open(const std::string& path, std::string* error) {
    this->file = fopen(path.c_str(), "rb");
    if (!this->file) {
        *error = "cannot open file";
        return false;
    }
    if (fseeko(this->file, 0, SEEK_END) != 0) {
        *error = "cannot read file";
        return false;
    }
    off_t end = ftello(this->file);
    if (end < 22) {
        *error = "not a zip archive";
        return false;
    }
    this->archiveSize = (uint64_t)end;

    size_t tailSize =
        (size_t)std::min<uint64_t>(this->archiveSize, 65557);
    std::string tail(tailSize, '\0');
    if (!readAt(this->file, this->archiveSize - tailSize, &tail[0], tailSize)) {
        *error = "cannot read archive";
        return false;
    }
    size_t eocd = std::string::npos;
    for (size_t i = tailSize - 22 + 1; i-- > 0;) {
        if (rd32((const unsigned char*)tail.data() + i) == kEocdSig) {
            eocd = i;
            break;
        }
    }
    if (eocd == std::string::npos) {
        *error = "not a zip archive";
        return false;
    }

    uint64_t totalEntries = rd16((const unsigned char*)tail.data() + eocd + 10);
    uint64_t centralSize = rd32((const unsigned char*)tail.data() + eocd + 12);
    uint64_t centralOffset =
        rd32((const unsigned char*)tail.data() + eocd + 16);
    if (totalEntries == 0xFFFF || centralSize == 0xFFFFFFFF ||
        centralOffset == 0xFFFFFFFF) {
        uint64_t eocdPosition = this->archiveSize - tailSize + eocd;
        unsigned char locator[20];
        if (eocdPosition >= 20 &&
            readAt(this->file, eocdPosition - 20, locator, sizeof(locator)) &&
            rd32(locator) == kZip64LocatorSig) {
            unsigned char record[56];
            uint64_t zip64Offset = rd64(locator + 8);
            if (readAt(this->file, zip64Offset, record, sizeof(record)) &&
                rd32(record) == kZip64EocdSig) {
                totalEntries = rd64(record + 32);
                centralSize = rd64(record + 40);
                centralOffset = rd64(record + 48);
            }
        }
    }
    if (centralOffset > this->archiveSize ||
        centralSize > this->archiveSize - centralOffset ||
        centralSize > 64ULL * 1024ULL * 1024ULL) {
        *error = "corrupt central directory";
        return false;
    }

    std::string central((size_t)centralSize, '\0');
    if (!readAt(this->file, centralOffset, &central[0], central.size())) {
        *error = "cannot read central directory";
        return false;
    }

    size_t pos = 0;
    while (pos + 46 <= central.size()) {
        const unsigned char* header = (const unsigned char*)central.data() + pos;
        if (rd32(header) != kCentralSig) break;
        Entry entry;
        entry.flags = rd16(header + 8);
        entry.method = rd16(header + 10);
        entry.compressedSize = rd32(header + 20);
        entry.size = rd32(header + 24);
        uint16_t nameLen = rd16(header + 28);
        uint16_t extraLen = rd16(header + 30);
        uint16_t commentLen = rd16(header + 32);
        entry.localOffset = rd32(header + 42);
        if (pos + 46 + nameLen + extraLen + commentLen > central.size()) break;
        entry.name = central.substr(pos + 46, nameLen);
        std::replace(entry.name.begin(), entry.name.end(), '\\', '/');
        this->listing.push_back(ZipEntryInfo{entry.name, entry.size,
                                             entry.compressedSize,
                                             (entry.flags & 0x0001) != 0});
        this->records.push_back(std::move(entry));
        pos += 46 + (size_t)nameLen + extraLen + commentLen;
    }
    if (this->records.empty()) {
        *error = "archive has no entries";
        return false;
    }
    return true;
}

bool ZipReader::read(const std::string& name, std::string* out,
                     std::string* error) const {
    const Entry* entry = nullptr;
    for (const Entry& candidate : this->records)
        if (candidate.name == name) {
            entry = &candidate;
            break;
        }
    if (!entry) {
        *error = "missing " + name;
        return false;
    }
    if (entry->flags & 0x0001) {
        *error = "encrypted archive";
        return false;
    }
    if (entry->size > kMaxEntrySize || entry->compressedSize > kMaxEntrySize) {
        *error = "entry too large";
        return false;
    }

    unsigned char local[30];
    if (!readAt(this->file, entry->localOffset, local, sizeof(local)) ||
        rd32(local) != kLocalSig) {
        *error = "corrupt local header";
        return false;
    }
    uint16_t nameLen = rd16(local + 26);
    uint16_t extraLen = rd16(local + 28);
    uint64_t dataOffset = entry->localOffset + 30 + nameLen + extraLen;
    if (dataOffset > this->archiveSize ||
        entry->compressedSize > this->archiveSize - dataOffset) {
        *error = "invalid entry size";
        return false;
    }

    std::string compressed((size_t)entry->compressedSize, '\0');
    if (!compressed.empty() &&
        !readAt(this->file, dataOffset, &compressed[0], compressed.size())) {
        *error = "cannot read entry";
        return false;
    }
    if (entry->method == 0) {
        if (compressed.size() != entry->size) {
            *error = "invalid stored entry";
            return false;
        }
        *out = std::move(compressed);
        return true;
    }
    if (entry->method != 8) {
        *error = "unsupported compression";
        return false;
    }

    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
        *error = "cannot initialise zlib";
        return false;
    }
    out->assign((size_t)entry->size, '\0');
    stream.next_in = (Bytef*)compressed.data();
    stream.avail_in = (uInt)compressed.size();
    stream.next_out = (Bytef*)&(*out)[0];
    stream.avail_out = (uInt)out->size();
    int ret = inflate(&stream, Z_FINISH);
    size_t written = out->size() - stream.avail_out;
    inflateEnd(&stream);
    if (ret != Z_STREAM_END || written != entry->size) {
        *error = "corrupt deflate data";
        out->clear();
        return false;
    }
    return true;
}

}  // namespace cloud
