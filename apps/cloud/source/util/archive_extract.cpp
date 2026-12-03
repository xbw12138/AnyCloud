//
// cloud: archive extraction backed by libarchive.
//
// The download page keeps its own zip reader (it is small and has no external
// dependency); this one is the general purpose path used by "extract local
// file" in the settings, so it delegates every format to libarchive.
//

#include "cloud/util/archive_extract.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "cloud/util/text_encoding.hpp"

namespace cloud {

namespace {

constexpr size_t kChunk = 64 * 1024;

bool pathExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool isDirectory(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool ensureDir(const std::string& path) {
    if (path.empty()) return false;
    if (isDirectory(path)) return true;
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        std::string parent = path.substr(0, slash);
        if (!isDirectory(parent)) ensureDir(parent);
    }
    if (mkdir(path.c_str(), 0777) == 0) return true;
    return isDirectory(path);
}

/// Recursively deletes a directory this extractor created; used to drop the
/// half-written tree after a failure or a cancel.
void removeTree(const std::string& path) {
    DIR* dir = opendir(path.c_str());
    if (!dir) return;
    while (struct dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        const std::string child = path + "/" + name;
        if (isDirectory(child))
            removeTree(child);
        else
            unlink(child.c_str());
    }
    closedir(dir);
    rmdir(path.c_str());
}

std::string parentDir(const std::string& path) {    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string joinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (dir.back() == '/') return dir + name;
    return dir + "/" + name;
}

std::string shortHash(const std::string& text) {
    uint32_t hash = 2166136261u;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 16777619u;
    }
    char buf[8];
    snprintf(buf, sizeof(buf), "%06x", hash & 0xFFFFFF);
    return buf;
}

/// Same rules as the zip reader: keep the bytes FAT/exFAT accept, collapse the
/// rest, and trim names that would overflow one directory entry.
std::string sanitizeComponent(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == '?' ||
            c == '*' || c == '"' || c == '<' || c == '>' || c == '|') {
            out.push_back('_');
        } else {
            out.push_back((char)c);
        }
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();
    if (out.size() > 180) {
        out.resize(180);
        while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80)
            out.pop_back();
        if (!out.empty() && (unsigned char)out.back() >= 0xC0) out.pop_back();
    }
    if (out.empty()) out = "file";
    return out;
}

/// ASCII-only fallback used when FatFs refuses the original UTF-8 name.
std::string asciiComponent(const std::string& raw) {
    std::string out;
    bool lastUnderscore = false;
    for (unsigned char c : raw) {
        bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                       c == '-';
        if (allowed) {
            out.push_back((char)c);
            lastUnderscore = false;
        } else if (!lastUnderscore) {
            out.push_back('_');
            lastUnderscore = true;
        }
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' '))
        out.pop_back();

    size_t dot = out.find_last_of('.');
    std::string stem = dot == std::string::npos ? out : out.substr(0, dot);
    std::string ext = dot == std::string::npos ? "" : out.substr(dot);
    if (stem.find_first_not_of("_-") == std::string::npos)
        out = "_" + shortHash(raw) + ext;

    if (out.size() > 80) {
        size_t mark = out.find_last_of('.');
        std::string extension =
            (mark != std::string::npos && out.size() - mark <= 10)
                ? out.substr(mark)
                : std::string();
        out = out.substr(0, 80 - extension.size()) + extension;
    }
    if (out.empty()) out = "file";
    return out;
}

/// Returns an empty string for entries that would escape the output directory.
std::string sanitizeRelative(const std::string& raw, bool* unsafe) {
    std::string name = raw;
    for (char& c : name)
        if (c == '\\') c = '/';
    *unsafe = false;

    std::string out;
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find('/', start);
        std::string part = name.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (end == std::string::npos)
            start = name.size() + 1;
        else
            start = end + 1;

        if (part.empty() || part == ".") continue;
        if (part == "..") {
            *unsafe = true;
            return std::string();
        }
        if (part.size() == 2 && part[1] == ':') continue;  // "C:" prefix
        std::string clean = sanitizeComponent(part);
        if (!out.empty()) out += '/';
        out += clean;
    }
    return out;
}

std::string asciiRelative(const std::string& relative) {
    std::string out;
    size_t start = 0;
    while (start <= relative.size()) {
        size_t end = relative.find('/', start);
        std::string part = relative.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!part.empty()) {
            if (!out.empty()) out += '/';
            out += asciiComponent(part);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

std::string uniquePath(const std::string& path) {
    if (!pathExists(path)) return path;
    size_t slash = path.find_last_of('/');
    size_t dot = path.find_last_of('.');
    std::string stem = path;
    std::string extension;
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        stem = path.substr(0, dot);
        extension = path.substr(dot);
    }
    for (int i = 2; i < 10000; i++) {
        std::string candidate =
            stem + " (" + std::to_string(i) + ")" + extension;
        if (!pathExists(candidate)) return candidate;
    }
    return path;
}

bool isValidUtf8(const std::string& text) {
    size_t i = 0;
    while (i < text.size()) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t extra = 0;
        if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;
        if (i + extra >= text.size()) return false;
        for (size_t k = 1; k <= extra; k++)
            if (((unsigned char)text[i + k] & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return true;
}

/// Zip files written on Chinese Windows store GBK names; libarchive hands them
/// over untouched when it has no iconv, so decode them the same way the zip
/// reader does.
std::string entryName(const char* raw) {
    if (!raw) return std::string();
    std::string name = raw;
    if (isValidUtf8(name)) return name;
    return subtitleToUtf8(name);
}

bool skipEntry(const std::string& name) {
    if (name.compare(0, 9, "__MACOSX/") == 0) return true;
    size_t slash = name.find_last_of('/');
    std::string base = slash == std::string::npos ? name : name.substr(slash + 1);
    return base == ".DS_Store" || base == "Thumbs.db" || base == "desktop.ini";
}

/// Opens the destination, falling back to an ASCII name when FatFs refuses the
/// UTF-8 path. Returns false when neither variant can be created.
FILE* openDestination(const std::string& outputDir, const std::string& relative,
                      std::string* openedPath) {
    std::string path = uniquePath(joinPath(outputDir, relative));
    ensureDir(parentDir(path));
    FILE* file = fopen(path.c_str(), "wb");
    if (file) {
        *openedPath = path;
        return file;
    }

    std::string ascii = asciiRelative(relative);
    if (ascii.empty() || ascii == relative) return nullptr;
    path = uniquePath(joinPath(outputDir, ascii));
    ensureDir(parentDir(path));
    file = fopen(path.c_str(), "wb");
    if (file) *openedPath = path;
    return file;
}

std::string archiveError(struct archive* reader) {
    const char* message = archive_error_string(reader);
    return message ? std::string(message) : std::string("unknown archive error");
}

bool mentionsPassword(const std::string& message) {
    std::string lower = message;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    return lower.find("passphrase") != std::string::npos ||
           lower.find("password") != std::string::npos ||
           lower.find("encrypted") != std::string::npos;
}

}  // namespace

bool archiveNeedsPassword(const std::string& error) {
    return error == "passphrase" || mentionsPassword(error);
}

/// Every zip ends with an end-of-central-directory record (also for zip64
/// archives). Its absence means the file itself was cut short.
bool zipIsTruncated(const std::string& path) {
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, ".zip") != 0)
        return false;

    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    const long size = ftell(file);
    if (size <= 0) {
        fclose(file);
        return true;
    }
    const long window = std::min<long>(size, 66 * 1024);
    std::string tail((size_t)window, '\0');
    fseek(file, size - window, SEEK_SET);
    const size_t read = fread(&tail[0], 1, (size_t)window, file);
    fclose(file);
    tail.resize(read);
    return tail.find("PK\x05\x06") == std::string::npos;
}

ArchiveExtractResult extractArchive(
    const std::string& archivePath, const std::string& outputDir,
    const std::string& password, const std::function<bool()>& cancelled,
    const std::function<void(uint64_t, uint64_t, int, const std::string&)>&
        progress) {
    ArchiveExtractResult result;
    result.outputDir = outputDir;

    if (!pathExists(archivePath)) {
        result.error = "archive not found";
        return result;
    }
    if (!ensureDir(outputDir)) {
        result.error = "cannot create output directory";
        return result;
    }
    // A zip copy that lost its tail (interrupted download) has no central
    // directory; libarchive would otherwise extract hundreds of members and
    // only fail on the last one, which reads like a code bug instead of a
    // broken file.
    if (zipIsTruncated(archivePath)) {
        result.error = "incomplete archive";
        return result;
    }

    struct archive* reader = archive_read_new();
    if (!reader) {
        result.error = "cannot open archive";
        return result;
    }
    archive_read_support_filter_all(reader);
    archive_read_support_format_all(reader);
    archive_read_support_format_raw(reader);
    if (!password.empty()) archive_read_add_passphrase(reader, password.c_str());

    std::vector<char> buffer(kChunk);
    if (archive_read_open_filename(reader, archivePath.c_str(), kChunk) !=
        ARCHIVE_OK) {
        std::string message = archiveError(reader);
        result.error = mentionsPassword(message) ? "passphrase" : message;
        archive_read_free(reader);
        return result;
    }

    // First pass sums the uncompressed sizes so the card can draw a real
    // progress bar; opening the archive twice is cheap next to extracting it.
    uint64_t total = 0;
    while (progress) {
        struct archive_entry* scan = nullptr;
        int status = archive_read_next_header(reader, &scan);
        if (status == ARCHIVE_EOF || status < ARCHIVE_WARN) break;
        const std::string scanName = entryName(archive_entry_pathname(scan));
        if (scanName.empty() || skipEntry(scanName)) continue;
        bool unsafe = false;
        const std::string relative = sanitizeRelative(scanName, &unsafe);
        if (unsafe || relative.empty()) continue;
        if (archive_entry_filetype(scan) != AE_IFREG) continue;
        const la_int64_t size = archive_entry_size(scan);
        if (size > 0) total += (uint64_t)size;
    }
    if (progress) {
        archive_read_free(reader);
        reader = archive_read_new();
        if (!reader) {
            result.error = "cannot open archive";
            return result;
        }
        archive_read_support_filter_all(reader);
        archive_read_support_format_all(reader);
        archive_read_support_format_raw(reader);
        if (!password.empty())
            archive_read_add_passphrase(reader, password.c_str());
        if (archive_read_open_filename(reader, archivePath.c_str(), kChunk) !=
            ARCHIVE_OK) {
            std::string message = archiveError(reader);
            result.error = mentionsPassword(message) ? "passphrase" : message;
            archive_read_free(reader);
            return result;
        }
    }

    struct archive_entry* entry = nullptr;
    bool failed = false;
    while (!failed) {
        if (cancelled && cancelled()) {
            result.error = "cancelled";
            failed = true;
            break;
        }
        int status = archive_read_next_header(reader, &entry);
        if (status == ARCHIVE_EOF) break;
        if (status < ARCHIVE_WARN) {
            std::string message = archiveError(reader);
            if (mentionsPassword(message)) {
                result.error = "passphrase";
            } else {
                result.error = message;
            }
            failed = true;
            break;
        }

        const std::string name = entryName(archive_entry_pathname(entry));
        if (name.empty() || skipEntry(name)) continue;

        bool unsafe = false;
        std::string relative = sanitizeRelative(name, &unsafe);
        if (unsafe || relative.empty()) continue;

        if (archive_entry_filetype(entry) == AE_IFDIR) {
            ensureDir(joinPath(outputDir, relative));
            continue;
        }
        // Links, devices and pipes could point outside the output directory.
        if (archive_entry_filetype(entry) != AE_IFREG) continue;

        std::string openedPath;
        FILE* out = openDestination(outputDir, relative, &openedPath);
        if (!out) {
            result.error = "cannot create " + relative;
            failed = true;
            break;
        }

        if (progress) progress(result.bytes, total, result.files, relative);

        bool writeFailed = false;
        while (true) {
            if (cancelled && cancelled()) {
                result.error = "cancelled";
                writeFailed = true;
                break;
            }
            la_ssize_t got = archive_read_data(reader, buffer.data(), kChunk);
            if (got == 0) break;
            if (got < 0) {
                std::string message = archiveError(reader);
                result.error = mentionsPassword(message) ? "passphrase" : message;
                writeFailed = true;
                break;
            }
            if (fwrite(buffer.data(), 1, (size_t)got, out) != (size_t)got) {
                result.error = "cannot write " + relative;
                writeFailed = true;
                break;
            }
            result.bytes += (uint64_t)got;
            if (progress) progress(result.bytes, total, result.files, relative);
        }
        bool flushed = fflush(out) == 0;
        fclose(out);

        if (writeFailed || !flushed) {
            // A partially written file is worse than none at all.
            unlink(openedPath.c_str());
            if (!writeFailed) result.error = "cannot write " + relative;
            failed = true;
            break;
        }
        result.files++;
        if (progress) progress(result.bytes, total, result.files, relative);
    }

    if (!failed) {
        // libarchive reports checksum problems while walking the last entry.
        int status = archive_read_close(reader);
        if (status < ARCHIVE_WARN && result.files == 0) {
            result.error = archiveError(reader);
            failed = true;
        }
    }
    archive_read_free(reader);

    result.ok = !failed;
    // Cancelling or failing must not leave a partial tree on the SD card.
    if (!result.ok) removeTree(outputDir);
    return result;
}

}  // namespace cloud
