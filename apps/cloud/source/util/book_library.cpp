//
// cloud: local bookshelf index (books on the SD card + finished downloads).
//

#include "cloud/util/book_library.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <stb_image.h>

#include "cloud/drive/download_manager.hpp"
#include "cloud/util/book_text.hpp"
#include "cloud/util/comic_book.hpp"
#include "cloud/util/zip_reader.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr int kMaxScanDepth = 4;
constexpr size_t kMaxBooks = 500;

bool isDirectory(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool isRegularFile(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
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

std::string baseName(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string lowerExtension(const std::string& path) {
    const std::string base = baseName(path);
    size_t dot = base.find_last_of('.');
    if (dot == std::string::npos) return std::string();
    std::string ext = base.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

std::string titleFromPath(const std::string& path) {
    const std::string base = baseName(path);
    const size_t dot = base.find_last_of('.');
    return dot == std::string::npos ? base : base.substr(0, dot);
}

bool isBookExtension(const std::string& extension) {
    return extension == "epub" || extension == "txt" || extension == "md" ||
           extension == "markdown" || extension == "pdf" ||
           extension == "cbz" || extension == "cbr" || extension == "cb7" ||
           extension == "zip";
}

bool isImageName(const std::string& name) {
    const std::string ext = lowerExtension(name);
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "gif" ||
           ext == "bmp" || ext == "webp";
}

bool isIgnoredEntry(const std::string& name) {
    if (name.find("__MACOSX/") != std::string::npos) return true;
    const std::string base = baseName(name);
    return base.empty() || base[0] == '.';
}

std::string hashOf(const std::string& text) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%016llx", (unsigned long long)hash);
    return buffer;
}

void collectBookFiles(const std::string& directory, int depth,
                      std::vector<std::string>* out) {
    if (depth > kMaxScanDepth || out->size() >= kMaxBooks) return;
    DIR* dir = opendir(directory.c_str());
    if (!dir) return;

    std::vector<std::string> names;
    while (struct dirent* entry = readdir(dir)) {
        std::string name = entry->d_name;
        if (name == "." || name == ".." || name.empty() || name[0] == '.')
            continue;
        names.push_back(name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end());

    for (const std::string& name : names) {
        const std::string path = directory + "/" + name;
        if (isDirectory(path)) {
            collectBookFiles(path, depth + 1, out);
            if (out->size() >= kMaxBooks) return;
            continue;
        }
        if (isBookExtension(lowerExtension(name)))
            out->push_back(path);
    }
}

/// Writes a 24 bit bottom-up BMP: small, dependency free and readable by the
/// same stb decoder the app already uses for covers.
bool writeBmp(const std::string& file, const unsigned char* rgb, int width,
              int height) {
    if (width <= 0 || height <= 0) return false;
    const int rowSize = ((width * 3) + 3) & ~3;
    const uint32_t pixelBytes = (uint32_t)(rowSize * height);

    unsigned char header[54] = {0};
    header[0] = 'B';
    header[1] = 'M';
    const uint32_t fileSize = 54 + pixelBytes;
    memcpy(header + 2, &fileSize, 4);
    const uint32_t offset = 54;
    memcpy(header + 10, &offset, 4);
    const uint32_t infoSize = 40;
    memcpy(header + 14, &infoSize, 4);
    memcpy(header + 18, &width, 4);
    memcpy(header + 22, &height, 4);
    const uint16_t planes = 1;
    memcpy(header + 26, &planes, 2);
    const uint16_t bits = 24;
    memcpy(header + 28, &bits, 2);
    memcpy(header + 34, &pixelBytes, 4);

    FILE* handle = fopen(file.c_str(), "wb");
    if (!handle) return false;
    bool ok = fwrite(header, 1, sizeof(header), handle) == sizeof(header);

    unsigned char* row = new unsigned char[rowSize];
    for (int y = height - 1; ok && y >= 0; y--) {
        memset(row, 0, rowSize);
        const unsigned char* source = rgb + (size_t)y * width * 3;
        // BMP stores BGR.
        for (int x = 0; x < width; x++) {
            row[x * 3 + 0] = source[x * 3 + 2];
            row[x * 3 + 1] = source[x * 3 + 1];
            row[x * 3 + 2] = source[x * 3 + 0];
        }
        ok = fwrite(row, 1, rowSize, handle) == (size_t)rowSize;
    }
    delete[] row;
    fclose(handle);
    return ok;
}

/// Box-downsamples to at most 240x360. Full size covers would be several MB
/// each; fifty of them would exhaust the GPU texture pool. The shelf draws
/// covers at 148x198, so 240x360 stays sharp while using ~36% less texture
/// memory than the old 300x450 thumbnails.
constexpr int kCoverMaxWidth = 240;
constexpr int kCoverMaxHeight = 360;

bool scaleToThumbnail(const unsigned char* pixels, int width, int height,
                      std::vector<unsigned char>* out, int* outWidth,
                      int* outHeight) {
    if (width <= 0 || height <= 0) return false;
    const int maxWidth = kCoverMaxWidth;
    const int maxHeight = kCoverMaxHeight;
    int targetWidth = width;
    int targetHeight = height;
    if (targetWidth > maxWidth || targetHeight > maxHeight) {
        const double scale = std::min(
            (double)maxWidth / width, (double)maxHeight / height);
        targetWidth = std::max(1, (int)(width * scale));
        targetHeight = std::max(1, (int)(height * scale));
    }
    if (targetWidth == width && targetHeight == height) {
        out->assign(pixels, pixels + (size_t)width * height * 3);
        *outWidth = width;
        *outHeight = height;
        return true;
    }

    out->resize((size_t)targetWidth * targetHeight * 3);
    for (int y = 0; y < targetHeight; y++) {
        const int y0 = y * height / targetHeight;
        const int y1 = std::max(y0 + 1, (y + 1) * height / targetHeight);
        for (int x = 0; x < targetWidth; x++) {
            const int x0 = x * width / targetWidth;
            const int x1 = std::max(x0 + 1, (x + 1) * width / targetWidth);
            unsigned sum[3] = {0, 0, 0};
            unsigned count = 0;
            for (int sy = y0; sy < y1 && sy < height; sy++) {
                for (int sx = x0; sx < x1 && sx < width; sx++) {
                    const unsigned char* p =
                        pixels + ((size_t)sy * width + sx) * 3;
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                    count++;
                }
            }
            if (count == 0) count = 1;
            unsigned char* target =
                &(*out)[((size_t)y * targetWidth + x) * 3];
            target[0] = (unsigned char)(sum[0] / count);
            target[1] = (unsigned char)(sum[1] / count);
            target[2] = (unsigned char)(sum[2] / count);
        }
    }
    *outWidth = targetWidth;
    *outHeight = targetHeight;
    return true;
}

/// Decodes and stores a cover thumbnail in the cache. Formats the bundled stb
/// cannot read (e.g. some WebP) simply leave the generated cover in place.
bool writeCover(const std::string& bookPath, const std::string& bytes,
                std::string* outPath) {
    if (bytes.empty()) return false;

    int width = 0;
    int height = 0;
    int channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(
        (const stbi_uc*)bytes.data(), (int)bytes.size(), &width, &height,
        &channels, 3);
    if (!pixels) return false;

    std::vector<unsigned char> thumbnail;
    int thumbWidth = 0;
    int thumbHeight = 0;
    const bool scaled =
        scaleToThumbnail(pixels, width, height, &thumbnail, &thumbWidth,
                         &thumbHeight);
    stbi_image_free(pixels);
    if (!scaled) return false;

    const std::string directory = nxkit::dataPath("books/covers");
    nxkit::ensureDirectory(directory);
    const std::string file = directory + "/" + hashOf(bookPath) + ".bmp";
    if (!writeBmp(file, thumbnail.data(), thumbWidth, thumbHeight)) return false;
    *outPath = file;
    return true;
}

bool coverExists(const std::string& path) {
    return !path.empty() && isRegularFile(path);
}

/// Older builds cached 300x450 covers. Reading the BMP header lets a rescan
/// migrate them to the smaller thumbnail without re-parsing every book.
bool coverIsOversized(const std::string& path) {
    if (path.empty()) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) return false;
    unsigned char header[26] = {0};
    input.read((char*)header, sizeof(header));
    if (!input || header[0] != 'B' || header[1] != 'M') return false;
    const int32_t width = (int32_t)((uint32_t)header[18] |
                                    ((uint32_t)header[19] << 8) |
                                    ((uint32_t)header[20] << 16) |
                                    ((uint32_t)header[21] << 24));
    const int32_t height = (int32_t)((uint32_t)header[22] |
                                     ((uint32_t)header[23] << 8) |
                                     ((uint32_t)header[24] << 16) |
                                     ((uint32_t)header[25] << 24));
    return width > kCoverMaxWidth || height > kCoverMaxHeight;
}

/// Decides whether a zip is a comic (images, no XHTML) and grabs its first
/// page as the cover. Returns false for archives that are not books.
bool inspectComicZip(const std::string& path, BookEntry* entry) {
    ZipReader archive;
    std::string error;
    if (!archive.open(path, &error)) return false;

    bool textual = false;
    std::string firstImage;
    int images = 0;
    for (const ZipEntryInfo& item : archive.entries()) {
        if (!item.name.empty() && item.name.back() == '/') continue;
        const std::string ext = lowerExtension(item.name);
        if (item.name == "META-INF/container.xml" || ext == "xhtml" ||
            ext == "html" || ext == "opf" || ext == "ncx")
            textual = true;
        if (isIgnoredEntry(item.name) || !isImageName(item.name)) continue;
        images++;
        if (firstImage.empty()) firstImage = item.name;
    }
    if (textual || images == 0) return false;

    entry->format = lowerExtension(path);
    entry->comic = true;
    if (!entry->coverPath.empty() && coverExists(entry->coverPath) &&
        !coverIsOversized(entry->coverPath))
        return true;

    std::string bytes;
    if (!firstImage.empty()) archive.read(firstImage, &bytes, &error);
    writeCover(path, bytes, &entry->coverPath);
    return true;
}

/// Reads title / author / cover of a new or changed book. Returns false when
/// a generic `.zip` turns out not to be a comic.
bool refreshMetadata(const std::string& path, BookEntry* entry) {
    const std::string ext = lowerExtension(path);
    entry->format = ext;
    entry->comic = false;

    if (ext == "zip") return inspectComicZip(path, entry);

    if (ext == "cbz") {
        entry->comic = true;
        if (coverExists(entry->coverPath) && !coverIsOversized(entry->coverPath))
            return true;
        ZipReader archive;
        std::string error;
        if (!archive.open(path, &error)) return true;
        std::string firstImage;
        for (const ZipEntryInfo& item : archive.entries()) {
            if (!item.name.empty() && item.name.back() == '/') continue;
            if (isIgnoredEntry(item.name) || !isImageName(item.name)) continue;
            firstImage = item.name;
            break;
        }
        std::string bytes;
        if (!firstImage.empty()) archive.read(firstImage, &bytes, &error);
        writeCover(path, bytes, &entry->coverPath);
        return true;
    }

    if (ext == "cbr" || ext == "cb7") {
        entry->comic = true;
        return true;
    }

    if (ext == "epub") {
        BookMeta meta;
        if (!loadBookMeta(path, &meta)) return true;
        if (!meta.title.empty()) entry->title = meta.title;
        if (!meta.author.empty()) entry->author = meta.author;
        if ((!coverExists(entry->coverPath) ||
             coverIsOversized(entry->coverPath)) &&
            !meta.coverEntry.empty()) {
            std::string bytes;
            if (loadBookEntry(path, meta.coverEntry, &bytes))
                writeCover(path, bytes, &entry->coverPath);
        }
    }
    return true;
}

}  // namespace

BookLibrary& BookLibrary::instance() {
    static BookLibrary library;
    return library;
}

std::string BookLibrary::booksDirectory() {
#ifdef __SWITCH__
    return "sdmc:/switch/AnyCloud/books";
#else
    return nxkit::dataPath("books/library");
#endif
}

void BookLibrary::loadLocked() {
    if (this->loaded) return;
    this->loaded = true;

    std::ifstream input(nxkit::dataPath("books.json"));
    if (!input.is_open()) return;
    nlohmann::json root = nlohmann::json::parse(input, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return;
    auto books = root.find("books");
    if (books == root.end() || !books->is_array()) return;

    for (const auto& item : *books) {
        if (!item.is_object()) continue;
        BookEntry entry;
        entry.path = item.value("path", std::string());
        if (entry.path.empty()) continue;
        entry.title = item.value("title", std::string());
        entry.author = item.value("author", std::string());
        entry.format = item.value("format", std::string());
        entry.size = item.value("size", (uint64_t)0);
        entry.addedAt = item.value("addedAt", (int64_t)0);
        entry.lastReadAt = item.value("lastReadAt", (int64_t)0);
        entry.progress = item.value("progress", 0.0);
        entry.chapter = item.value("chapter", 0);
        entry.page = item.value("page", 0);
        entry.pageCount = item.value("pageCount", 0);
        entry.coverPath = item.value("cover", std::string());
        entry.comic = item.value("comic", false);
        entry.hidden = item.value("hidden", false);
        this->entries.push_back(std::move(entry));
    }
}

void BookLibrary::saveLocked() {
    if (!this->dirty) return;
    nxkit::ensureDataDirectory();

    nlohmann::json root;
    root["books"] = nlohmann::json::array();
    for (const BookEntry& entry : this->entries) {
        nlohmann::json item;
        item["path"] = entry.path;
        item["title"] = entry.title;
        item["author"] = entry.author;
        item["format"] = entry.format;
        item["size"] = entry.size;
        item["addedAt"] = entry.addedAt;
        item["lastReadAt"] = entry.lastReadAt;
        item["progress"] = entry.progress;
        item["chapter"] = entry.chapter;
        item["page"] = entry.page;
        item["pageCount"] = entry.pageCount;
        item["cover"] = entry.coverPath;
        item["comic"] = entry.comic;
        item["hidden"] = entry.hidden;
        root["books"].push_back(std::move(item));
    }
    std::ofstream output(nxkit::dataPath("books.json"));
    if (!output.is_open()) return;
    output << root.dump();
    output.close();
    this->dirty = false;
    this->lastSaveAt = (int64_t)time(nullptr);
}

void BookLibrary::maybeSaveLocked() {
    const int64_t now = (int64_t)time(nullptr);
    if (now - this->lastSaveAt < 1) return;
    this->saveLocked();
}

std::vector<BookEntry> BookLibrary::snapshot() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->loaded) const_cast<BookLibrary*>(this)->loadLocked();
    return this->entries;
}

bool BookLibrary::find(const std::string& path, BookEntry* out) const {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->loaded) const_cast<BookLibrary*>(this)->loadLocked();
    for (const BookEntry& entry : this->entries) {
        if (entry.path != path) continue;
        if (out) *out = entry;
        return true;
    }
    return false;
}

void BookLibrary::rescan() {
    nxkit::ensureDirectory(booksDirectory());

    std::vector<std::string> files;
    collectBookFiles(booksDirectory(), 0, &files);

    // Finished downloads are books too: files pulled from a cloud drive should
    // show up on the shelf without being moved first.
    for (const DownloadTask& task : DownloadManager::instance().snapshot()) {
        if (task.kind != TransferKind::Download) continue;
        if (task.state != DownloadState::Done || task.path.empty()) continue;
        if (!isBookExtension(lowerExtension(task.path))) continue;
        files.push_back(task.path);
    }
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());

    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();

    std::map<std::string, BookEntry> previous;
    for (const BookEntry& entry : this->entries)
        previous.emplace(entry.path, entry);

    std::vector<BookEntry> next;
    std::set<std::string> seen;
    for (const std::string& path : files) {
        if (next.size() >= kMaxBooks) break;
        if (!seen.insert(path).second) continue;
        if (!isRegularFile(path)) continue;

        auto old = previous.find(path);
        BookEntry entry = old != previous.end() ? old->second : BookEntry();
        entry.path = path;

        const uint64_t size = fileSize(path);
        const int64_t mtime = fileMTime(path);
        const bool fresh = old == previous.end();
        const bool changed = fresh || entry.size != size;
        entry.size = size;
        if (entry.addedAt <= 0)
            entry.addedAt = mtime > 0 ? mtime : (int64_t)time(nullptr);
        if (entry.title.empty()) entry.title = titleFromPath(path);

        if (changed) {
            if (!refreshMetadata(path, &entry)) continue;
        } else if (entry.format.empty()) {
            entry.format = lowerExtension(path);
        } else if (coverIsOversized(entry.coverPath)) {
            // One-time migration from the old 300x450 cover cache.
            refreshMetadata(path, &entry);
        }
        next.push_back(std::move(entry));
    }

    // Books opened from the SD card file manager live outside the watched
    // folder; keep them as long as the file still exists.
    for (const BookEntry& entry : this->entries) {
        if (seen.count(entry.path) || entry.lastReadAt <= 0) continue;
        if (!isRegularFile(entry.path)) continue;
        next.push_back(entry);
        seen.insert(entry.path);
    }

    this->entries = std::move(next);
    this->dirty = true;
    this->revisionValue++;
    this->saveLocked();
}

BookEntry& BookLibrary::ensureEntryLocked(const std::string& path) {
    for (BookEntry& entry : this->entries)
        if (entry.path == path) return entry;

    BookEntry entry;
    entry.path = path;
    entry.title = titleFromPath(path);
    entry.format = lowerExtension(path);
    entry.comic = entry.format == "cbz" || entry.format == "cbr" ||
                  entry.format == "cb7";
    entry.size = fileSize(path);
    const int64_t mtime = fileMTime(path);
    entry.addedAt = mtime > 0 ? mtime : (int64_t)time(nullptr);
    this->entries.push_back(std::move(entry));
    this->dirty = true;
    return this->entries.back();
}

void BookLibrary::updateProgress(const std::string& path, double progress,
                                 int chapter, int page, int pageCount) {
    if (path.empty()) return;

    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    BookEntry& entry = this->ensureEntryLocked(path);
    if (progress < 0) progress = 0;
    if (progress > 1) progress = 1;
    entry.progress = progress;
    entry.chapter = chapter;
    entry.page = page;
    if (pageCount > 0) entry.pageCount = pageCount;
    entry.lastReadAt = (int64_t)time(nullptr);
    this->dirty = true;
    this->revisionValue++;
    this->maybeSaveLocked();
}

void BookLibrary::markOpened(const std::string& path) {
    if (path.empty()) return;

    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    BookEntry& entry = this->ensureEntryLocked(path);
    entry.lastReadAt = (int64_t)time(nullptr);
    this->dirty = true;
    this->revisionValue++;
    this->maybeSaveLocked();
}

void BookLibrary::resetProgress(const std::string& path) {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    BookEntry& entry = this->ensureEntryLocked(path);
    entry.progress = 0;
    entry.chapter = 0;
    entry.page = 0;
    entry.lastReadAt = (int64_t)time(nullptr);
    this->dirty = true;
    this->revisionValue++;
    this->saveLocked();
}

void BookLibrary::markFinished(const std::string& path) {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    BookEntry& entry = this->ensureEntryLocked(path);
    entry.progress = 1;
    if (entry.pageCount > 0) entry.page = entry.pageCount - 1;
    entry.lastReadAt = (int64_t)time(nullptr);
    this->dirty = true;
    this->revisionValue++;
    this->saveLocked();
}

void BookLibrary::hide(const std::string& path) {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    for (BookEntry& entry : this->entries) {
        if (entry.path != path) continue;
        entry.hidden = true;
        this->dirty = true;
        this->revisionValue++;
        this->saveLocked();
        return;
    }
}

void BookLibrary::forgetRecent(const std::string& path) {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    for (BookEntry& entry : this->entries) {
        if (entry.path != path) continue;
        entry.lastReadAt = 0;
        this->dirty = true;
        this->revisionValue++;
        this->saveLocked();
        return;
    }
}

void BookLibrary::clearRecent() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->loadLocked();
    bool changed = false;
    for (BookEntry& entry : this->entries) {
        if (entry.lastReadAt == 0) continue;
        entry.lastReadAt = 0;
        changed = true;
    }
    if (!changed) return;
    this->dirty = true;
    this->revisionValue++;
    this->saveLocked();
}

bool BookLibrary::hasRecent() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    for (const BookEntry& entry : this->entries)
        if (!entry.hidden && entry.lastReadAt > 0) return true;
    return false;
}

bool BookLibrary::empty() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    if (!this->loaded) const_cast<BookLibrary*>(this)->loadLocked();
    return this->entries.empty();
}

void BookLibrary::flush() {
    std::lock_guard<std::mutex> lock(this->mutex);
    this->saveLocked();
}

uint64_t BookLibrary::revision() const {
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->revisionValue;
}

}  // namespace cloud
