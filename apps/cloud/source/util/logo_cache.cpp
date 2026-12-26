//
// cloud: station logos (the playlist's tvg-logo) fetched once, kept on disk.
//

#include "cloud/util/logo_cache.hpp"

#include <cstdio>

#include <borealis.hpp>
#include <cpr/async.h>

#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

namespace cloud {

std::string logoCachePath(const std::string& url) {
    const std::string dir = nxkit::dataPath("logo_cache/");
    nxkit::ensureDirectory(dir);
    return dir + std::to_string(std::hash<std::string>{}(url)) + ".img";
}

std::string readCachedLogo(const std::string& url) {
    std::string bytes;
    FILE* file = fopen(logoCachePath(url).c_str(), "rb");
    if (!file) return bytes;
    char buffer[8192];
    size_t read = 0;
    while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0)
        bytes.append(buffer, read);
    fclose(file);
    return bytes;
}

void fetchLogo(const std::string& url,
               std::function<void(const std::string&)> done) {
    if (url.empty()) {
        done("");
        return;
    }
    cpr::async([url, done] {
        std::string bytes = readCachedLogo(url);
        if (bytes.empty()) {
            nxkit::HttpClient client;
            client.setTimeout(8000);
            // A logo is at most a few tens of KB of png; 256 KB is plenty.
            client.setMaxBodyBytes(256 * 1024);
            const nxkit::HttpResult result = client.get(url);
            if (result.ok && !result.body.empty()) {
                bytes = result.body;
                FILE* file = fopen(logoCachePath(url).c_str(), "wb");
                if (file) {
                    fwrite(bytes.data(), 1, bytes.size(), file);
                    fclose(file);
                }
            }
        }
        brls::sync([done, bytes] { done(bytes); });
    });
}

}  // namespace cloud