//
// cloud: minimal "stored" zip writer shared by the backup modules.
//

#include "cloud/util/zip_writer.hpp"

#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <ctime>

namespace cloud {

namespace {

void put16(FILE* file, uint16_t value) {
    unsigned char bytes[2] = {(unsigned char)(value & 0xFF),
                              (unsigned char)((value >> 8) & 0xFF)};
    fwrite(bytes, 1, 2, file);
}

void put32(FILE* file, uint32_t value) {
    unsigned char bytes[4] = {(unsigned char)(value & 0xFF),
                              (unsigned char)((value >> 8) & 0xFF),
                              (unsigned char)((value >> 16) & 0xFF),
                              (unsigned char)((value >> 24) & 0xFF)};
    fwrite(bytes, 1, 4, file);
}

void put64(FILE* file, uint64_t value) {
    put32(file, (uint32_t)(value & 0xFFFFFFFF));
    put32(file, (uint32_t)(value >> 32));
}

}  // namespace

bool writeStoredZip(const std::string& path, std::vector<ZipWriteEntry>& entries) {
    FILE* file = fopen(path.c_str(), "wb");
    if (!file) return false;

    const time_t now = time(nullptr);
    struct tm tmv {};
    localtime_r(&now, &tmv);
    const uint16_t dosTime = (uint16_t)((tmv.tm_hour << 11) |
                                        (tmv.tm_min << 5) | (tmv.tm_sec / 2));
    const uint16_t dosDate = (uint16_t)(((tmv.tm_year - 80) << 9) |
                                        ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);

    std::vector<uint32_t> crc(entries.size(), 0);
    std::vector<uint64_t> offset(entries.size(), 0);
    for (size_t i = 0; i < entries.size(); i++) {
        auto& item = entries[i];
        offset[i] = (uint64_t)ftello(file);
        crc[i] = (uint32_t)crc32(0, (const Bytef*)item.data.data(),
                                 (uInt)item.data.size());

        put32(file, 0x04034b50);          // local file header
        put16(file, 20);                  // version needed
        put16(file, 0x0800);              // UTF-8 names
        put16(file, 0);                   // method: stored
        put16(file, dosTime);
        put16(file, dosDate);
        put32(file, crc[i]);
        put32(file, (uint32_t)item.data.size());
        put32(file, (uint32_t)item.data.size());
        put16(file, (uint16_t)item.name.size());
        put16(file, 0);                   // extra length
        fwrite(item.name.data(), 1, item.name.size(), file);
        if (!item.data.empty())
            fwrite(item.data.data(), 1, item.data.size(), file);
    }

    const uint64_t centralStart = (uint64_t)ftello(file);
    for (size_t i = 0; i < entries.size(); i++) {
        const auto& item = entries[i];
        put32(file, 0x02014b50);          // central directory header
        put16(file, 20);                  // version made by
        put16(file, 20);                  // version needed
        put16(file, 0x0800);
        put16(file, 0);
        put16(file, dosTime);
        put16(file, dosDate);
        put32(file, crc[i]);
        put32(file, (uint32_t)item.data.size());
        put32(file, (uint32_t)item.data.size());
        put16(file, (uint16_t)item.name.size());
        put16(file, 0);                   // extra
        put16(file, 0);                   // comment
        put16(file, 0);                   // disk start
        put16(file, 0);                   // internal attributes
        put32(file, 0);                   // external attributes
        put32(file, (uint32_t)offset[i]);
        fwrite(item.name.data(), 1, item.name.size(), file);
    }
    const uint64_t centralEnd = (uint64_t)ftello(file);

    put32(file, 0x06054b50);              // end of central directory
    put16(file, 0);
    put16(file, 0);
    put16(file, (uint16_t)entries.size());
    put16(file, (uint16_t)entries.size());
    put32(file, (uint32_t)(centralEnd - centralStart));
    put32(file, (uint32_t)centralStart);
    put16(file, 0);

    const bool ok = ferror(file) == 0;
    fclose(file);
    return ok;
}

}  // namespace cloud
