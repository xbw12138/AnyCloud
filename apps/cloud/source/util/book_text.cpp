//
// cloud: plain text extraction for downloaded EPUB / TXT books.
//

#include "cloud/util/book_text.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "cloud/util/text_encoding.hpp"
#include "cloud/util/zip_reader.hpp"

namespace cloud {

const char* const kBookImagePrefix = "\x01IMG:";
const char* const kBookHeadingPrefix = "\x01H";

namespace {

/// Declared here because htmlToText (below) needs them; defined further down.
std::string attribute(const std::string& tag, const std::string& name);
std::string resolvePath(const std::string& baseDir, const std::string& href);

bool readAt(FILE* file, uint64_t offset, void* out, size_t size) {
    if (fseeko(file, (off_t)offset, SEEK_SET) != 0) return false;
    return fread(out, 1, size, file) == size;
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
    if (end > 0 && !readAt(file, 0, &(*out)[0], (size_t)end)) ok = false;
    fclose(file);
    return ok;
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

std::string trim(const std::string& text) {
    size_t start = 0;
    size_t end = text.size();
    auto isSpace = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (start < end && isSpace((unsigned char)text[start])) start++;
    while (end > start && isSpace((unsigned char)text[end - 1])) end--;
    return text.substr(start, end - start);
}

std::string lowerCopy(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)::tolower(c); });
    return out;
}

size_t findInsensitive(const std::string& haystack, const std::string& needle,
                       size_t from) {
    if (needle.empty() || from >= haystack.size()) return std::string::npos;
    std::string lowerHay = lowerCopy(haystack);
    std::string lowerNeedle = lowerCopy(needle);
    return lowerHay.find(lowerNeedle, from);
}

std::string decodeEntities(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] != '&') {
            out.push_back(text[i++]);
            continue;
        }
        size_t semi = text.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) {
            out.push_back(text[i++]);
            continue;
        }
        std::string body = text.substr(i + 1, semi - i - 1);
        bool handled = true;
        if (body == "amp") {
            out.push_back('&');
        } else if (body == "lt") {
            out.push_back('<');
        } else if (body == "gt") {
            out.push_back('>');
        } else if (body == "quot") {
            out.push_back('"');
        } else if (body == "apos") {
            out.push_back('\'');
        } else if (body == "nbsp") {
            out.push_back(' ');
        } else if (body == "mdash") {
            out += "\xE2\x80\x94";
        } else if (body == "ndash") {
            out += "\xE2\x80\x93";
        } else if (body == "hellip") {
            out += "\xE2\x80\xA6";
        } else if (body.size() > 1 && body[0] == '#') {
            uint32_t value = 0;
            bool valid = true;
            if (body[1] == 'x' || body[1] == 'X') {
                for (size_t k = 2; k < body.size(); k++) {
                    char c = body[k];
                    if (!isxdigit((unsigned char)c)) {
                        valid = false;
                        break;
                    }
                    value = value * 16 +
                            (uint32_t)(isdigit((unsigned char)c)
                                           ? c - '0'
                                           : (tolower((unsigned char)c) - 'a' + 10));
                }
            } else {
                for (size_t k = 1; k < body.size(); k++) {
                    char c = body[k];
                    if (!isdigit((unsigned char)c)) {
                        valid = false;
                        break;
                    }
                    value = value * 10 + (uint32_t)(c - '0');
                }
            }
            if (!valid || value == 0 || value > 0x10FFFF) {
                handled = false;
            } else {
                if (value < 0x80) {
                    out.push_back((char)value);
                } else if (value < 0x800) {
                    out.push_back((char)(0xC0 | (value >> 6)));
                    out.push_back((char)(0x80 | (value & 0x3F)));
                } else if (value < 0x10000) {
                    out.push_back((char)(0xE0 | (value >> 12)));
                    out.push_back((char)(0x80 | ((value >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (value & 0x3F)));
                } else {
                    out.push_back((char)(0xF0 | (value >> 18)));
                    out.push_back((char)(0x80 | ((value >> 12) & 0x3F)));
                    out.push_back((char)(0x80 | ((value >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (value & 0x3F)));
                }
            }
        } else {
            handled = false;
        }
        if (handled) {
            i = semi + 1;
        } else {
            out.push_back(text[i++]);
        }
    }
    return out;
}

std::string stripTags(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool inTag = false;
    for (char c : text) {
        if (c == '<') {
            inTag = true;
        } else if (c == '>') {
            inTag = false;
        } else if (!inTag) {
            out.push_back(c);
        }
    }
    return trim(decodeEntities(out));
}

/// Formats NanoVG can decode; anything else is left out of the text.
bool isImageName(const std::string& name) {
    std::string ext = lowerExtension(name);
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "gif" ||
           ext == "bmp";
}

/// Turns an XHTML document into reflowable plain text. Inline images become
/// marker lines carrying their path inside the archive, resolved against
/// `baseDir` (the directory the document lives in).
std::string htmlToText(const std::string& html, const std::string& baseDir) {
    size_t start = 0;
    size_t body = findInsensitive(html, "<body", 0);
    if (body != std::string::npos) {
        size_t end = html.find('>', body);
        if (end != std::string::npos) start = end + 1;
    } else {
        // No body element: drop the head so the <title> is not duplicated.
        size_t head = findInsensitive(html, "</head", 0);
        if (head != std::string::npos) {
            size_t end = html.find('>', head);
            if (end != std::string::npos) start = end + 1;
        }
    }

    static const char* kBlockTags[] = {
        "p",   "div", "br",  "hr", "h1", "h2",   "h3",   "h4",
        "h5",  "h6",  "li",  "tr", "ul", "ol",   "table", "section",
        "article", "blockquote", "pre", "dd", "dt"};

    auto isBlock = [&](const std::string& name) {
        std::string lower = lowerCopy(name);
        for (const char* tag : kBlockTags)
            if (lower == tag) return true;
        return false;
    };

    std::string raw;
    raw.reserve(html.size());
    size_t i = start;
    while (i < html.size()) {
        if (html[i] != '<') {
            size_t next = html.find('<', i);
            if (next == std::string::npos) next = html.size();
            std::string chunk = html.substr(i, next - i);
            // Source formatting (newlines between tags) must not create
            // paragraph breaks; only block level tags do.
            for (char& c : chunk)
                if (c == '\r' || c == '\n' || c == '\t') c = ' ';
            raw += decodeEntities(chunk);
            i = next;
            continue;
        }
        if (html.compare(i, 4, "<!--") == 0) {
            size_t end = html.find("-->", i + 4);
            i = end == std::string::npos ? html.size() : end + 3;
            continue;
        }
        size_t close = html.find('>', i + 1);
        if (close == std::string::npos) break;
        std::string tag = html.substr(i + 1, close - i - 1);
        i = close + 1;

        size_t nameStart = 0;
        bool closing = false;
        while (nameStart < tag.size() &&
               isspace((unsigned char)tag[nameStart]))
            nameStart++;
        if (nameStart < tag.size() && tag[nameStart] == '/') {
            closing = true;
            nameStart++;
        }
        size_t nameEnd = nameStart;
        while (nameEnd < tag.size() &&
               (isalnum((unsigned char)tag[nameEnd]) ||
                tag[nameEnd] == ':' || tag[nameEnd] == '-' ||
                tag[nameEnd] == '_'))
            nameEnd++;
        std::string name = tag.substr(nameStart, nameEnd - nameStart);
        std::string lower = lowerCopy(name);

        if (lower == "script" || lower == "style") {
            size_t end = findInsensitive(html, "</" + lower, i);
            if (end == std::string::npos) {
                i = html.size();
            } else {
                size_t gt = html.find('>', end);
                i = gt == std::string::npos ? html.size() : gt + 1;
            }
            continue;
        }
        if (lower == "img" || lower == "image") {
            // <img src> and the SVG wrapper <image xlink:href> both end up as
            // one picture marker line.
            std::string src = attribute(tag, "src");
            if (src.empty()) src = attribute(tag, "xlink:href");
            if (!src.empty() && src.compare(0, 5, "data:") != 0 &&
                src.find("://") == std::string::npos) {
                std::string entry = resolvePath(baseDir, src);
                if (isImageName(entry))
                    raw += std::string(kBookImagePrefix) + entry + '\n';
            }
            continue;
        }
        // h1-h6 keep their level: the reader draws headings larger and bold.
        if (lower.size() == 2 && lower[0] == 'h' && lower[1] >= '1' &&
            lower[1] <= '6') {
            raw.push_back('\n');
            if (!closing) {
                raw += kBookHeadingPrefix;
                raw.push_back(lower[1]);
                raw.push_back('\x01');
            }
            continue;
        }
        if (isBlock(lower)) raw.push_back('\n');
    }

    // Normalize whitespace line by line so the reader can re-wrap freely.
    std::string out;
    out.reserve(raw.size());
    std::string line;
    int blankLines = 0;
    auto flushLine = [&] {
        std::string cleaned;
        cleaned.reserve(line.size());
        bool lastSpace = false;
        for (unsigned char c : line) {
            if (c == ' ' || c == '\t') {
                if (!lastSpace && !cleaned.empty()) cleaned.push_back(' ');
                lastSpace = true;
            } else {
                cleaned.push_back((char)c);
                lastSpace = false;
            }
        }
        cleaned = trim(cleaned);
        if (cleaned.empty()) {
            blankLines++;
            if (blankLines == 1 && !out.empty()) out.push_back('\n');
            return;
        }
        blankLines = 0;
        out += cleaned;
        out.push_back('\n');
    };
    for (char c : raw) {
        if (c == '\r') continue;
        if (c == '\n') {
            flushLine();
            line.clear();
        } else {
            line.push_back(c);
        }
    }
    flushLine();
    return trim(out);
}

std::string extractTitle(const std::string& html) {
    // The first heading is the real chapter title; the HTML <title> is often
    // just the file name ("ch005.xhtml") in generated books.
    for (const char* tag : {"h1", "h2", "h3"}) {
        size_t begin = findInsensitive(html, std::string("<") + tag, 0);
        if (begin == std::string::npos) continue;
        size_t open = html.find('>', begin);
        size_t end = open == std::string::npos
                         ? std::string::npos
                         : findInsensitive(html, std::string("</") + tag,
                                           open);
        if (open == std::string::npos || end == std::string::npos) continue;
        std::string title = stripTags(html.substr(open + 1, end - open - 1));
        if (!title.empty()) return title;
    }

    size_t start = findInsensitive(html, "<title", 0);
    if (start != std::string::npos) {
        size_t open = html.find('>', start);
        size_t end = open == std::string::npos
                         ? std::string::npos
                         : findInsensitive(html, "</title", open);
        if (open != std::string::npos && end != std::string::npos) {
            std::string title =
                stripTags(html.substr(open + 1, end - open - 1));
            std::string lower = lowerCopy(title);
            if (lower.find(".xhtml") == std::string::npos &&
                lower.find(".html") == std::string::npos &&
                lower.find(".htm") == std::string::npos &&
                lower.find(".xml") == std::string::npos)
                return title;
        }
    }
    return std::string();
}

std::string attribute(const std::string& tag, const std::string& name) {
    std::string lower = lowerCopy(tag);
    std::string needle = lowerCopy(name);
    size_t pos = 0;
    while ((pos = lower.find(needle, pos)) != std::string::npos) {
        bool boundary =
            pos == 0 || isspace((unsigned char)lower[pos - 1]) ||
            lower[pos - 1] == '<';
        size_t after = pos + needle.size();
        while (after < lower.size() && isspace((unsigned char)lower[after]))
            after++;
        if (boundary && after < lower.size() && lower[after] == '=') {
            after++;
            while (after < lower.size() &&
                   isspace((unsigned char)lower[after]))
                after++;
            if (after < lower.size() &&
                (lower[after] == '"' || lower[after] == '\'')) {
                char quote = lower[after];
                size_t end = tag.find(quote, after + 1);
                if (end == std::string::npos) return std::string();
                return tag.substr(after + 1, end - after - 1);
            }
        }
        pos += needle.size();
    }
    return std::string();
}

std::string percentDecode(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%' && i + 2 < text.size() &&
            isxdigit((unsigned char)text[i + 1]) &&
            isxdigit((unsigned char)text[i + 2])) {
            auto hex = [](char c) {
                if (c >= '0' && c <= '9') return c - '0';
                return tolower((unsigned char)c) - 'a' + 10;
            };
            out.push_back((char)(hex(text[i + 1]) * 16 + hex(text[i + 2])));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string directoryOf(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

/// Resolves `href` against the directory of the OPF file, collapsing "." and
/// ".." segments.
std::string resolvePath(const std::string& baseDir, const std::string& href) {
    std::string decoded = percentDecode(href);
    size_t fragment = decoded.find_first_of("#?");
    if (fragment != std::string::npos) decoded.resize(fragment);
    std::string combined =
        (baseDir.empty() ? std::string() : baseDir + "/") + decoded;
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= combined.size()) {
        size_t end = combined.find('/', start);
        std::string part = combined.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    std::string out;
    for (const std::string& part : parts) {
        if (!out.empty()) out += '/';
        out += part;
    }
    return out;
}

struct ManifestItem {
    std::string href;
    std::string mediaType;
    std::string properties;
};

/// Whether a space separated attribute list (e.g. manifest properties) holds
/// `token`.
bool hasToken(const std::string& value, const std::string& token) {
    size_t pos = 0;
    while (pos < value.size()) {
        size_t end = value.find_first_of(" \t", pos);
        std::string part =
            value.substr(pos, end == std::string::npos ? std::string::npos
                                                       : end - pos);
        if (lowerCopy(part) == token) return true;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return false;
}

/// EPUB 2 books have no `properties="nav"`: their table of contents is just a
/// spine document called nav.xhtml / toc.xhtml, which would otherwise fill the
/// reader with heading-only pages.
bool isTocDocument(const std::string& href) {
    std::string stem = lowerCopy(href);
    size_t slash = stem.find_last_of('/');
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    return stem == "nav" || stem == "toc" || stem == "contents";
}

/// Locates and reads the OPF package document: `opf` receives the file text,
/// `opfPath` / `opfDir` its archive path and directory.
bool readPackage(ZipReader& archive, std::string* opfPath, std::string* opfDir,
                 std::string* error, std::string* opfText = nullptr) {
    std::string container;
    if (!archive.read("META-INF/container.xml", &container, error))
        return false;

    size_t rootfile = findInsensitive(container, "<rootfile", 0);
    // Skip the enclosing <rootfiles> element.
    while (rootfile != std::string::npos) {
        size_t after = rootfile + 9;
        if (after < container.size() &&
            (isspace((unsigned char)container[after]) ||
             container[after] == '>' || container[after] == '/'))
            break;
        rootfile = findInsensitive(container, "<rootfile", after);
    }
    if (rootfile == std::string::npos) {
        *error = "missing rootfile";
        return false;
    }
    size_t rootEnd = container.find('>', rootfile);
    *opfPath = attribute(container.substr(rootfile, rootEnd - rootfile + 1),
                         "full-path");
    if (opfPath->empty()) {
        *error = "missing package path";
        return false;
    }
    *opfPath = percentDecode(*opfPath);
    *opfDir = directoryOf(*opfPath);
    if (!opfText) return true;
    return archive.read(*opfPath, opfText, error);
}

BookContent loadEpub(const std::string& path) {
    BookContent content;

    ZipReader archive;
    if (!archive.open(path, &content.error)) return content;

    std::string opfPath;
    std::string opfDir;
    if (!readPackage(archive, &opfPath, &opfDir, &content.error))
        return content;

    std::string opf;
    if (!archive.read(opfPath, &opf, &content.error)) return content;


    // Book title.
    size_t titleStart = findInsensitive(opf, "<dc:title", 0);
    if (titleStart != std::string::npos) {
        size_t open = opf.find('>', titleStart);
        size_t end = open == std::string::npos
                         ? std::string::npos
                         : findInsensitive(opf, "</dc:title", open);
        if (open != std::string::npos && end != std::string::npos)
            content.title = stripTags(opf.substr(open + 1, end - open - 1));
    }

    // Manifest: id -> href / media type.
    std::vector<std::pair<std::string, ManifestItem>> manifest;
    size_t manifestPos = findInsensitive(opf, "<manifest", 0);
    size_t manifestEnd = manifestPos == std::string::npos
                             ? std::string::npos
                             : findInsensitive(opf, "</manifest", manifestPos);
    if (manifestPos != std::string::npos && manifestEnd != std::string::npos) {
        size_t pos = manifestPos;
        while (true) {
            size_t item = findInsensitive(opf, "<item", pos);
            if (item == std::string::npos || item >= manifestEnd) break;
            size_t itemEnd = opf.find('>', item);
            if (itemEnd == std::string::npos || itemEnd > manifestEnd) break;
            std::string tag = opf.substr(item, itemEnd - item + 1);
            std::string id = attribute(tag, "id");
            std::string href = attribute(tag, "href");
            std::string mediaType = attribute(tag, "media-type");
            std::string properties = attribute(tag, "properties");
            if (!id.empty() && !href.empty())
                manifest.push_back(
                    {id, ManifestItem{percentDecode(href), mediaType,
                                      properties}});
            pos = itemEnd + 1;
        }
    }

    // Spine: reading order.
    std::vector<std::string> hrefs;
    size_t spinePos = findInsensitive(opf, "<spine", 0);
    size_t spineEnd = spinePos == std::string::npos
                          ? std::string::npos
                          : findInsensitive(opf, "</spine", spinePos);
    if (spinePos != std::string::npos && spineEnd != std::string::npos) {
        size_t pos = spinePos;
        while (true) {
            size_t item = findInsensitive(opf, "<itemref", pos);
            if (item == std::string::npos || item >= spineEnd) break;
            size_t itemEnd = opf.find('>', item);
            if (itemEnd == std::string::npos || itemEnd > spineEnd) break;
            std::string tag = opf.substr(item, itemEnd - item + 1);
            std::string idref = attribute(tag, "idref");
            for (const auto& entry : manifest) {
                if (entry.first != idref) continue;
                const std::string& mediaType = entry.second.mediaType;
                bool textual = mediaType.empty() ||
                               mediaType == "application/xhtml+xml" ||
                               mediaType == "text/html" ||
                               mediaType == "text/xml";
                // The navigation document is a table of contents, not reading
                // material: paginating it would fill the reader with dozens of
                // heading-only pages before the first real chapter.
                if (textual && !hasToken(entry.second.properties, "nav") &&
                    !isTocDocument(entry.second.href))
                    hrefs.push_back(entry.second.href);
                break;
            }
            pos = itemEnd + 1;
        }
    }
    if (hrefs.empty()) {
        // Broken spine: fall back to every XHTML entry in the manifest.
        for (const auto& entry : manifest) {
            const std::string& mediaType = entry.second.mediaType;
            if ((mediaType == "application/xhtml+xml" ||
                 mediaType == "text/html") &&
                !hasToken(entry.second.properties, "nav") &&
                !isTocDocument(entry.second.href))
                hrefs.push_back(entry.second.href);
        }
    }
    if (hrefs.empty()) {
        content.error = "no readable content";
        return content;
    }

    for (const std::string& href : hrefs) {
        std::string entryPath = resolvePath(opfDir, href);
        std::string error;
        std::string bytes;
        if (!archive.read(entryPath, &bytes, &error)) continue;
        std::string html = subtitleToUtf8(bytes);
        std::string text = htmlToText(html, directoryOf(entryPath));
        if (text.empty()) continue;
        BookChapter chapter;
        chapter.title = extractTitle(html);
        chapter.text = std::move(text);
        content.chapters.push_back(std::move(chapter));
    }
    if (content.chapters.empty()) {
        content.error = "no readable content";
        return content;
    }
    if (content.title.empty()) {
        std::string base = path;
        size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) base = base.substr(slash + 1);
        size_t dot = base.find_last_of('.');
        if (dot != std::string::npos) base = base.substr(0, dot);
        content.title = base;
    }
    content.ok = true;
    return content;
}

/// Splits a long plain text into chapter sized chunks so that pagination stays
/// responsive and page numbers stay meaningful.
std::vector<BookChapter> splitText(const std::string& text) {
    const size_t kChunk = 8000;
    std::vector<BookChapter> chapters;
    if (text.size() <= kChunk * 2) {
        chapters.push_back(BookChapter{std::string(), text});
        return chapters;
    }
    size_t start = 0;
    while (start < text.size()) {
        size_t end = std::min(text.size(), start + kChunk);
        if (end < text.size()) {
            size_t newline = text.find_last_of('\n', end);
            if (newline != std::string::npos && newline > start)
                end = newline + 1;
            else
                while (end < text.size() &&
                       ((unsigned char)text[end] & 0xC0) == 0x80)
                    end++;
        }
        std::string chunk = text.substr(start, end - start);
        if (!trim(chunk).empty()) chapters.push_back({std::string(), chunk});
        start = end;
    }
    return chapters;
}

BookContent loadText(const std::string& path) {
    BookContent content;
    std::string bytes;
    if (!readWholeFile(path, &bytes)) {
        content.error = "cannot open file";
        return content;
    }
    std::string text = subtitleToUtf8(bytes);
    // Keep paragraph structure but drop trailing whitespace on every line.
    std::string normalized;
    normalized.reserve(text.size());
    std::string line;
    auto flush = [&] {
        normalized += trim(line);
        normalized.push_back('\n');
        line.clear();
    };
    for (char c : text) {
        if (c == '\r') continue;
        if (c == '\n')
            flush();
        else
            line.push_back(c);
    }
    if (!line.empty()) flush();

    std::string trimmed = trim(normalized);
    if (trimmed.empty()) {
        content.error = "no readable content";
        return content;
    }
    content.chapters = splitText(trimmed);
    content.ok = !content.chapters.empty();
    if (!content.ok) content.error = "no readable content";

    std::string base = path;
    size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    content.title = base;
    return content;
}

}  // namespace

BookContent loadBookFile(const std::string& path) {
    if (lowerExtension(path) == "epub") return loadEpub(path);
    return loadText(path);
}

bool loadBookImage(const std::string& bookPath, const std::string& entry,
                   std::string* bytes) {
    return loadBookEntry(bookPath, entry, bytes);
}

bool loadBookEntry(const std::string& bookPath, const std::string& entry,
                   std::string* bytes) {
    ZipReader archive;
    std::string error;
    if (!archive.open(bookPath, &error)) return false;
    return archive.read(entry, bytes, &error) && !bytes->empty();
}

bool loadBookMeta(const std::string& path, BookMeta* meta) {
    if (!meta) return false;

    ZipReader archive;
    std::string error;
    if (!archive.open(path, &error)) return false;

    std::string opf;
    if (!readPackage(archive, &meta->packagePath, &meta->packageDir, &error,
                     &opf))
        return false;

    auto readElement = [&opf](const char* name, std::string* out) {
        const std::string openTag = std::string("<") + name;
        size_t start = findInsensitive(opf, openTag, 0);
        if (start == std::string::npos) return;
        size_t open = opf.find('>', start);
        size_t end = open == std::string::npos
                         ? std::string::npos
                         : findInsensitive(opf, std::string("</") + name, open);
        if (open == std::string::npos || end == std::string::npos) return;
        *out = stripTags(opf.substr(open + 1, end - open - 1));
    };
    readElement("dc:title", &meta->title);
    readElement("dc:creator", &meta->author);

    // Manifest id -> href / media type / properties, so the cover reference
    // can be resolved either by id (EPUB 2 <meta name="cover">) or by the
    // EPUB 3 `cover-image` property.
    struct Item {
        std::string id;
        std::string href;
        std::string mediaType;
        std::string properties;
    };
    std::vector<Item> items;
    size_t manifestPos = findInsensitive(opf, "<manifest", 0);
    size_t manifestEnd = manifestPos == std::string::npos
                             ? std::string::npos
                             : findInsensitive(opf, "</manifest", manifestPos);
    if (manifestPos != std::string::npos && manifestEnd != std::string::npos) {
        size_t pos = manifestPos;
        while (true) {
            size_t item = findInsensitive(opf, "<item", pos);
            if (item == std::string::npos || item >= manifestEnd) break;
            size_t itemEnd = opf.find('>', item);
            if (itemEnd == std::string::npos || itemEnd > manifestEnd) break;
            std::string tag = opf.substr(item, itemEnd - item + 1);
            Item entry;
            entry.id = attribute(tag, "id");
            entry.href = percentDecode(attribute(tag, "href"));
            entry.mediaType = attribute(tag, "media-type");
            entry.properties = attribute(tag, "properties");
            if (!entry.id.empty() && !entry.href.empty())
                items.push_back(std::move(entry));
            pos = itemEnd + 1;
        }
    }

    std::string coverId;
    size_t pos = 0;
    while (true) {
        size_t metaPos = findInsensitive(opf, "<meta", pos);
        if (metaPos == std::string::npos) break;
        size_t metaEnd = opf.find('>', metaPos);
        if (metaEnd == std::string::npos) break;
        std::string tag = opf.substr(metaPos, metaEnd - metaPos + 1);
        if (lowerCopy(attribute(tag, "name")) == "cover") {
            coverId = attribute(tag, "content");
            if (!coverId.empty()) break;
        }
        pos = metaEnd + 1;
    }

    for (const Item& item : items) {
        const bool byId = !coverId.empty() && item.id == coverId;
        const bool byProperty = hasToken(item.properties, "cover-image");
        const bool byName =
            item.mediaType.compare(0, 6, "image/") == 0 &&
            lowerCopy(item.id + " " + item.href).find("cover") !=
                std::string::npos;
        if (!(byId || byProperty || byName)) continue;
        if (item.mediaType.compare(0, 6, "image/") != 0) continue;
        meta->coverEntry = resolvePath(meta->packageDir, item.href);
        break;
    }
    return true;
}

bool parseBookHeading(const std::string& line, int* level,
                      std::string* text) {
    const size_t prefixLen = std::strlen(kBookHeadingPrefix);
    if (line.size() < prefixLen + 2 ||
        line.compare(0, prefixLen, kBookHeadingPrefix) != 0)
        return false;
    const char digit = line[prefixLen];
    if (digit < '1' || digit > '9' || line[prefixLen + 1] != '\x01')
        return false;
    if (level) *level = digit - '0';
    if (text) *text = line.substr(prefixLen + 2);
    return true;
}

}  // namespace cloud
