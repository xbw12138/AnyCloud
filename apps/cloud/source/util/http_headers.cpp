//
// cloud: provider header block helpers (players, viewers, downloads).
//

#include "cloud/util/http_headers.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

namespace cloud {

std::string headerValue(const std::string& headers, const std::string& name) {
    size_t start = 0;
    while (start <= headers.size()) {
        size_t end = headers.find('\n', start);
        std::string line = headers.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > name.size() &&
            line.compare(0, name.size(), name) == 0 &&
            line[name.size()] == ':') {
            size_t value = line.find_first_not_of(" \t", name.size() + 1);
            return value == std::string::npos ? "" : line.substr(value);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}

std::string headersWithout(const std::string& headers,
                           const std::string& name) {
    std::string out;
    size_t start = 0;
    while (start <= headers.size()) {
        size_t end = headers.find('\n', start);
        std::string line = headers.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        std::string trimmed = line;
        if (!trimmed.empty() && trimmed.back() == '\r') trimmed.pop_back();
        bool drop = trimmed.size() > name.size() &&
                    trimmed.compare(0, name.size(), name) == 0 &&
                    trimmed[name.size()] == ':';
        if (!drop) {
            if (!out.empty()) out += "\r\n";
            out += trimmed;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

/// mpv's `http-header-fields` is a comma separated list, so a comma inside a
/// mpv's `http-header-fields` is a comma separated list, so a comma inside a
/// value would split that header in two and ffmpeg would send a malformed
/// request line. The user agent is pulled out on its own (it always has
/// commas); the rest goes through here, which escapes the commas that are
/// inside a value.
///
/// Quoting the value instead (the obvious fix) is wrong: mpv splits on the raw
/// comma *before* it looks at quotes, so `Cookie: "a=b", "c=d"` still became
/// two headers and the CDN answered with a failure to open. Only a backslash
/// escape survives — that is what ffmpeg's own option parser does.
std::string escapeHeaderValues(const std::string& headers) {
    std::string out;
    out.reserve(headers.size() + 16);
    size_t start = 0;
    while (start <= headers.size()) {
        size_t end = headers.find('\n', start);
        std::string line = headers.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string name = line.substr(0, colon);
            size_t valueBegin = line.find_first_not_of(" \t", colon + 1);
            std::string value = valueBegin == std::string::npos
                                    ? std::string()
                                    : line.substr(valueBegin);
            if (!out.empty()) out += ',';
            out += name;
            out += ':';
            for (char c : value) {
                if (c == ',') out += '\\';
                out += c;
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

void startMpvStream(const std::string& url, const std::string& headers) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    mpv.stop();
    mpv.reset();
    // mpv reads hwdec only when its context is created, and this context lives
    // for the whole app run, so every stream start has to apply the method
    // again (reset() drops it along with the rest of the context).
    mpv.command_async("set", "hwdec", nxkit::kHwdecMethod);
    // 音频滤镜同理：mpv 只在解码器启动时读 audio-filter，每次起播都要重新下发。
    mpv.applyAudioFilter();
    // ffmpeg's concat demuxer rejects its own entries ("Unsafe file name")
    // unless safe mode is off, and the relay's segment urls are http links.
    mpv.command_async("set", "demuxer-lavf-o", "safe=0");
    // libavformat reconnect follows the url:
    //   http(s) — a netdisk link is a one-shot signed URL, and with reconnect
    //             off a half-dead TLS connection leaves ffmpeg waiting forever
    //             (mpv emits neither loaded nor error, so the spinner just
    //             keeps turning). Backoff is 0/1/3 s, which costs nothing on a
    //             healthy connection.
    //   smb     — the bridge already retries failed reads, and mpv's reopen
    //             from byte 0 is what crashed libavcodec on 4K files.
    const bool network = url.rfind("http://", 0) == 0 ||
                         url.rfind("https://", 0) == 0;
    mpv.command_async(
        "set", "stream-lavf-o",
        network ? "reconnect=1,reconnect_streamed=1,reconnect_delay_max=5"
                : "reconnect=0,reconnect_streamed=0");
    // 卡顿的那几次播放，perf 日志里 demuxer 缓存全是空的（0~5 秒），顺畅的
    // 那几次都是满的 —— 缓冲不够深时，一次网络抖动就把画面抽干。堆有 3GB 多，
    // 内存不是约束，所以把缓冲一路加深到能盖住整段抖动。
    //
    // HLS 的判定不能只看后缀：夸克声明的 fmp4_av 转码流是不带 .m3u8 的，按后
    // 缀判会落进 120MiB 的普通分支，而它本来就是分片取的流，该走 64MiB / 20s
    // 那一档。所以 query 里出现 m3u8 / mpub / fmp4 的也算。
    const bool hls = url.find(".m3u8") != std::string::npos ||
                     url.find(".m3u") != std::string::npos ||
                     url.find("m3u8") != std::string::npos ||
                     url.find("mpub") != std::string::npos ||
                     url.find("fmp4") != std::string::npos;
    if (hls) {
        mpv.command_async("set", "demuxer-max-bytes", "64MiB");
        mpv.command_async("set", "demuxer-max-back-bytes", "8MiB");
        mpv.command_async("set", "demuxer-readahead-secs", "20");
        mpv.command_async("set", "cache-secs", "40");
    } else {
        // 4K 从网盘/局域网取流要 3-6MB/s，10MiB 的前向缓冲只够一秒多；
        // 120MiB 能存下二十多秒，抖动进来时解码端根本感觉不到。
        // 预缓冲同样加深：喂得慢的片源（实测有 jellyfin 片源只有 300KB/s）
        // 靠缓冲垫住，代价只是起播多等一会儿。
        mpv.command_async("set", "demuxer-max-bytes", "120MiB");
        mpv.command_async("set", "demuxer-max-back-bytes", "8MiB");
        mpv.command_async("set", "demuxer-readahead-secs", "8");
        mpv.command_async("set", "cache-secs", "30");
    }
    // ffmpeg would send mpv's own (Lavf/mpv) User-Agent instead of the one the
    // provider signed the link with, which makes some CDNs answer 403.
    std::string userAgent = headerValue(headers, "User-Agent");
    std::string extraHeaders = headersWithout(headers, "User-Agent");
    if (!userAgent.empty()) mpv.command_async("set", "user-agent", userAgent);
    mpv.setHttpHeaders(extraHeaders.empty() ? ""
                                            : escapeHeaderValues(extraHeaders));
    mpv.setUrl(url);
#else
    (void)url;
    (void)headers;
#endif
}

}  // namespace cloud
