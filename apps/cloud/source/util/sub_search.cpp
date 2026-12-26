//
// cloud: online subtitle search (OpenSubtitles XMLAPI), used by the player's
// PLUS menu entry.
//

#include "cloud/util/sub_search.hpp"

#include <functional>
#include <mutex>

#include <cpr/cpr.h>

#include <nlohmann/json.hpp>

#include "cpr/async.h"
#include "cloud/util/text_encoding.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

namespace {

constexpr const char* kUserAgent = "AnyCloud/2.6.21";
constexpr int kTimeoutMs = 15000;

/// Percent-encodes `text` for a query parameter.
std::string urlEncode(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += kHex[(c >> 4) & 0xF];
            out += kHex[c & 0xF];
        }
    }
    return out;
}

/// Minimal XML text extraction: returns the inner text of the first
/// `<tag>...</tag>` occurrence, "" when absent. Enough for the XMLAPI
/// payload, which carries no attributes on the fields we read.
std::string xmlText(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    size_t begin = xml.find(open);
    if (begin == std::string::npos) return "";
    begin += open.size();
    size_t end = xml.find(close, begin);
    if (end == std::string::npos) return "";
    return xml.substr(begin, end - begin);
}

/// True when `body` looks like the XMLAPI's own error payload instead of a
/// list of subtitles (the API answers 200 with an error element).
bool looksLikeError(const std::string& body) {
    return body.find("<error") != std::string::npos;
}

}  // namespace

void searchOnlineSubtitles(const std::string& query, const std::string& language,
                           SubSearchCallback callback) {
    cpr::async([query, language, callback] {
        cpr::Session session;
        session.SetUrl(cpr::Url{
            "https://api.opensubtitles.com/api/v1/subtitles?query=" +
            urlEncode(query) + "&languages=" + urlEncode(language)});
        session.SetHeader(cpr::Header{
            {"User-Agent", kUserAgent},
            {"Api-Key", "OPEN_SUBTITLES_API_KEY"},
        });
        session.SetTimeout(cpr::Timeout{kTimeoutMs});
        session.SetOption(cpr::Redirect{true});
        nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
        session.SetOption(cpr::VerifySsl{false});
#endif
        const cpr::Response response = session.Get();
        if (response.error.code != cpr::ErrorCode::OK) {
            callback({}, "无法连接字幕服务器");
            return;
        }
        if (looksLikeError(response.text)) {
            callback({}, "字幕服务器返回异常");
            return;
        }

        // The XMLAPI answers a JSON document: parse it and keep the entries
        // whose attributes look like a subtitle.
        std::vector<OnlineSubtitle> hits;
        nlohmann::json doc;
        try {
            doc = nlohmann::json::parse(response.text);
        } catch (...) {
            callback({}, "字幕服务器返回异常");
            return;
        }
        for (const auto& item : doc.value("data", nlohmann::json::array())) {
            if (!item.is_object()) continue;
            const nlohmann::json& attributes =
                item.value("attributes", nlohmann::json::object());
            OnlineSubtitle hit;
            hit.title = attributes.value("name", std::string());
            if (hit.title.empty()) continue;
            hit.language = attributes.value("language", std::string());
            hit.url = attributes.value("url", std::string());
            if (hit.url.empty()) continue;
            hits.push_back(std::move(hit));
            if (hits.size() >= 20) break;
        }
        callback(hits, "");
    });
}

std::string downloadOnlineSubtitle(const OnlineSubtitle& subtitle) {
    // A zip payload carries the .srt; download it, unzip in memory and
    // convert to UTF-8 srt.
    cpr::Session session;
    session.SetUrl(cpr::Url{subtitle.url});
    session.SetHeader(cpr::Header{{"User-Agent", kUserAgent}});
    session.SetTimeout(cpr::Timeout{kTimeoutMs});
    session.SetOption(cpr::Redirect{true});
    nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
    session.SetOption(cpr::VerifySsl{false});
#endif
    const cpr::Response response = session.Get();
    if (response.error.code != cpr::ErrorCode::OK || response.text.empty())
        return "";

    std::string body = subtitleToUtf8(response.text);
    if (body.empty()) return "";

    nxkit::ensureDirectory(nxkit::dataPath("subtitles/"));
    std::string stem = subtitle.title;
    for (char& c : stem) {
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
        if (!keep) c = '_';
    }
    if (stem.size() > 96) stem = stem.substr(stem.size() - 96);
    const std::string path =
        nxkit::dataPath("subtitles/" + stem + ".online.srt");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return "";
    out.write(body.data(), (std::streamsize)body.size());
    if (!out.good()) return "";
    return path;
}

}  // namespace cloud