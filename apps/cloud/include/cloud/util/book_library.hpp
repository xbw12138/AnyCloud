//
// cloud: local bookshelf index (books on the SD card + finished downloads).
//

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace cloud {

/// One book on the shelf. Progress is stored as a 0..1 ratio so text, PDF and
/// comic readers can all feed the same bar.
struct BookEntry {
    std::string path;
    std::string title;
    std::string author;
    /// Lowercase source extension: epub / txt / md / pdf / cbz / cbr / cb7.
    std::string format;
    uint64_t size = 0;
    /// File modification time: used as "added" date so a rescan does not make
    /// every book look new.
    int64_t addedAt = 0;
    int64_t lastReadAt = 0;
    double progress = 0;
    /// Resuming a text book: chapter index and page inside it.
    int chapter = 0;
    int page = 0;
    /// Total pages / images when known (comics and PDFs).
    int pageCount = 0;
    /// Cached cover picture; empty when the shelf must draw a generated one.
    std::string coverPath;
    bool comic = false;
    /// "Removed from shelf": the file stays on the card, it is only hidden.
    bool hidden = false;
};

/// Scans the books folder and the finished downloads, caches EPUB / CBZ covers
/// and remembers where each book was left. The JSON index lives in
/// <data dir>/books.json.
class BookLibrary {
public:
    static BookLibrary& instance();

    /// Folder the shelf watches: sdmc:/switch/AnyCloud/books on the console.
    static std::string booksDirectory();

    /// Copies the current index.
    std::vector<BookEntry> snapshot() const;

    /// Looks one book up by path.
    bool find(const std::string& path, BookEntry* out) const;

    /// Rebuilds the index from the SD card. Blocking: call it from a worker.
    void rescan();

    /// Records reading progress and marks the book as just read. Entries for
    /// files opened outside the shelf are created on demand.
    void updateProgress(const std::string& path, double progress, int chapter,
                        int page, int pageCount);

    /// Updates the timestamp without touching the position.
    void markOpened(const std::string& path);

    /// Resets the position (restart from the beginning) or marks it finished.
    void resetProgress(const std::string& path);
    void markFinished(const std::string& path);

    /// Hides the book from the shelf without deleting the file.
    void hide(const std::string& path);

    /// Drops the book from the "recent reading" timeline without touching the
    /// shelf entry or the saved position.
    void forgetRecent(const std::string& path);

    /// Drops every book from the "recent reading" timeline.
    void clearRecent();

    /// True when at least one book has a reading timestamp.
    bool hasRecent() const;

    /// True when the shelf is empty. Cheaper than snapshot().empty(): the
    /// shelf is the biggest of the three stores (library.json is ~120 KB), and
    /// the tab bar asks about it every second.
    bool empty() const;

    /// Writes pending progress changes to disk.
    void flush();

    /// Bumped on every change: the shelf polls this cheaply instead of
    /// rebuilding on each reader page turn.
    uint64_t revision() const;

private:
    BookLibrary() = default;

    void loadLocked();
    void saveLocked();
    void maybeSaveLocked();
    /// Creates a bare entry for a file that is not indexed yet.
    BookEntry& ensureEntryLocked(const std::string& path);

    mutable std::mutex mutex;
    std::vector<BookEntry> entries;
    bool loaded = false;
    bool dirty = false;
    int64_t lastSaveAt = 0;
    uint64_t revisionValue = 0;
};

}  // namespace cloud
