//
// cloud: comic book (CBZ / CBR) page listing and loading.
//

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace cloud {

class ZipReader;

/// An opened comic: either a zip archive read in place, or an archive that was
/// unpacked to the cache directory (rar / 7z) so pages can be read as files.
struct ComicBook {
    bool ok = false;
    std::string error;
    std::string path;
    std::string title;
    /// Entries inside the zip, or absolute page paths after extraction.
    std::vector<std::string> pages;
    bool extracted = false;
    /// Serializes page reads: the reader may request a new page while the
    /// previous one is still loading.
    std::mutex mutex;
    std::shared_ptr<ZipReader> zip;
};

/// Extensions the comic reader opens directly (`cbz`, `cbr`, `cb7`).
bool isComicFile(const std::string& path);

/// True when the extension is a zip container the bookshelf may inspect for
/// comic pages.
bool isComicArchive(const std::string& path);

/// Natural order used for page names: "2.jpg" must come before "10.jpg".
bool comicNameLess(const std::string& a, const std::string& b);

/// Opens `path` and builds the page list. Blocking (extraction for rar / 7z);
/// run it from a worker thread.
std::shared_ptr<ComicBook> openComic(const std::string& path);

/// Loads one page's encoded bytes. Returns false when the page is missing or
/// cannot be decoded by the container.
bool readComicPage(ComicBook& book, size_t index, std::string* bytes);

/// Title shown in the reader: the file name without its extension.
std::string comicTitleOf(const std::string& path);

}  // namespace cloud
