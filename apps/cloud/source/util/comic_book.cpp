//
// cloud: comic book (CBZ / CBR) page listing and loading.
//

#include "cloud/util/comic_book.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>

#include "cloud/util/archive_extract.hpp"
#include "cloud/util/zip_reader.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr int kMaxScanDepth = 4;

bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

uint64_t fileSize(const std::string& path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0) return 0;
    return (uint64_t)info.st_size;
}

int64_t fileMTime(const std::string& path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0) return 0;
    return (int64_t)info.st_mtime;
}

std::string lowerExtension(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string base =
        slash == std::string::npos ? path : path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) return std::string();
    std::string ext = base.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

std::string baseName(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool isImageName(const std::string& name) {
    const std::string ext = lowerExtension(name);
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "gif" ||
           ext == "bmp" || ext == "webp";
}

/// Ignore macOS resource forks and dot files that zip tools add silently.
bool isIgnoredEntry(const std::string& name) {
    if (name.find("__MACOSX/") != std::string::npos) return true;
    const std::string base = baseName(name);
    return base.empty() || base[0] == '.';
}

bool readWholeFile(const std::string& path, std::string* out) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    bool ok = true;
    if (fseeko(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    off_t end = ftello(file);
    if (end < 0) {
        fclose(file);
        return false;
    }
    out->resize((size_t)end);
    if (end > 0 && fseeko(file, 0, SEEK_SET) == 0)
        ok = fread(&(*out)[0], 1, (size_t)end, file) == (size_t)end;
    else if (end > 0)
        ok = false;
    fclose(file);
    return ok;
}

/// Natural (human) order: page 2 comes before page 10 and before page 100.
int naturalCompare(const std::string& a, const std::string& b) {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
        const bool digitA = isdigit((unsigned char)a[i]) != 0;
        const bool digitB = isdigit((unsigned char)b[j]) != 0;
        if (digitA && digitB) {
            size_t startA = i;
            size_t startB = j;
            while (startA < a.size() && a[startA] == '0') startA++;
            while (startB < b.size() && b[startB] == '0') startB++;
            size_t endA = startA;
            size_t endB = startB;
            while (endA < a.size() && isdigit((unsigned char)a[endA])) endA++;
            while (endB < b.size() && isdigit((unsigned char)b[endB])) endB++;
            const size_t lenA = endA - startA;
            const size_t lenB = endB - startB;
            if (lenA != lenB) return lenA < lenB ? -1 : 1;
            const int cmp = a.compare(startA, lenA, b, startB, lenB);
            if (cmp != 0) return cmp < 0 ? -1 : 1;
            i = endA;
            j = endB;
            continue;
        }
        const unsigned char la = (unsigned char)tolower((unsigned char)a[i]);
        const unsigned char lb = (unsigned char)tolower((unsigned char)b[j]);
        if (la != lb) return la < lb ? -1 : 1;
        i++;
        j++;
    }
    if (i == a.size() && j == b.size()) return 0;
    return i == a.size() ? -1 : 1;
}

void collectImages(const std::string& directory, int depth,
                   std::vector<std::string>* out) {
    if (depth > kMaxScanDepth) return;
    DIR* dir = opendir(directory.c_str());
    if (!dir) return;
    std::vector<std::string> names;
    while (struct dirent* entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end(), comicNameLess);

    for (const std::string& name : names) {
        if (name.empty() || name[0] == '.') continue;
        const std::string path = directory + "/" + name;
        if (isDirectory(path)) {
            collectImages(path, depth + 1, out);
            continue;
        }
        if (isImageName(name)) out->push_back(path);
    }
}

/// Stable cache directory for archives that have to be unpacked.
std::string cacheDirectoryFor(const std::string& path) {
    const uint64_t size = fileSize(path);
    const int64_t mtime = fileMTime(path);
    uint64_t hash = 1469598103934665603ULL;
    auto mix = [&hash](uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ULL;
    };
    for (unsigned char c : path) mix(c);
    mix(size);
    mix((uint64_t)mtime);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%016llx", (unsigned long long)hash);
    return nxkit::dataPath(std::string("books/comics/") + buffer);
}

bool markerExists(const std::string& directory) {
    FILE* file = fopen((directory + "/.ready").c_str(), "rb");
    if (!file) return false;
    fclose(file);
    return true;
}

void writeMarker(const std::string& directory) {
    FILE* file = fopen((directory + "/.ready").c_str(), "wb");
    if (!file) return;
    fwrite("1", 1, 1, file);
    fclose(file);
}

}  // namespace

bool comicNameLess(const std::string& a, const std::string& b) {
    return naturalCompare(a, b) < 0;
}

bool isComicArchive(const std::string& path) {
    const std::string ext = lowerExtension(path);
    return ext == "cbz" || ext == "zip" || ext == "cbr" || ext == "cb7" ||
           ext == "rar" || ext == "7z";
}

bool isComicFile(const std::string& path) {
    const std::string ext = lowerExtension(path);
    return ext == "cbz" || ext == "cbr" || ext == "cb7";
}

std::string comicTitleOf(const std::string& path) {
    const std::string base = baseName(path);
    const size_t dot = base.find_last_of('.');
    return dot == std::string::npos ? base : base.substr(0, dot);
}

std::shared_ptr<ComicBook> openComic(const std::string& path) {
    auto book = std::make_shared<ComicBook>();
    book->path = path;
    book->title = comicTitleOf(path);

    const std::string ext = lowerExtension(path);
    if (ext == "cbz" || ext == "zip") {
        book->zip = std::make_shared<ZipReader>();
        if (!book->zip->open(path, &book->error)) return book;
        for (const ZipEntryInfo& entry : book->zip->entries()) {
            if (!entry.name.empty() && entry.name.back() == '/') continue;
            if (isIgnoredEntry(entry.name)) continue;
            if (!isImageName(entry.name)) continue;
            book->pages.push_back(entry.name);
        }
        std::sort(book->pages.begin(), book->pages.end(), comicNameLess);
        if (book->pages.empty()) {
            book->error = "no images in archive";
            return book;
        }
        book->ok = true;
        return book;
    }

    // rar / 7z cannot be read page by page, so unpack once and keep the
    // result: reopening the comic is then as fast as a folder.
    const std::string cache = cacheDirectoryFor(path);
    if (markerExists(cache)) {
        collectImages(cache, 0, &book->pages);
    } else {
        nxkit::ensureDirectory(cache);
        ArchiveExtractResult result = extractArchive(path, cache);
        if (!result.ok) {
            book->error = result.error.empty() ? "cannot extract archive"
                                               : result.error;
            return book;
        }
        writeMarker(cache);
        collectImages(cache, 0, &book->pages);
    }
    std::sort(book->pages.begin(), book->pages.end(), comicNameLess);
    if (book->pages.empty()) {
        book->error = "no images in archive";
        return book;
    }
    book->extracted = true;
    book->ok = true;
    return book;
}

bool readComicPage(ComicBook& book, size_t index, std::string* bytes) {
    std::lock_guard<std::mutex> lock(book.mutex);
    if (index >= book.pages.size()) return false;
    const std::string& page = book.pages[index];
    if (book.extracted) return readWholeFile(page, bytes);
    if (!book.zip) return false;
    std::string error;
    return book.zip->read(page, bytes, &error) && !bytes->empty();
}

}  // namespace cloud
