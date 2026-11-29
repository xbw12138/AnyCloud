//
// cloud: startup announcement fetched from the backend.
//

#include "cloud/util/announcement.hpp"

#include <cpr/async.h>

#include "nxkit/http_client.hpp"

namespace cloud {

namespace {
constexpr const char* kBaseUrl = "https://ecfun.cc";
constexpr const char* kAnnouncementPath = "/api/v1/announcement";
}  // namespace

void fetchAnnouncement(
    std::function<void(bool ok, const Announcement& announcement,
                       const std::string& error)>
        callback) {
    cpr::async([callback = std::move(callback)] {
        nxkit::HttpClient client;
        client.setBaseUrl(kBaseUrl);
        client.setTimeout(8000);

        nxkit::HttpResult result =
            client.get(kAnnouncementPath, {{"app", "cloud"}});
        Announcement announcement;
        std::string error;
        bool ok = result.ok;
        if (!ok) {
            error = result.error.empty() ? std::to_string(result.status)
                                         : result.error;
        } else {
            nlohmann::json json = result.json();
            if (json.is_object() && json.contains("announcement") &&
                json["announcement"].is_object()) {
                const auto& item = json["announcement"];
                announcement.id = item.value("id", (uint64_t)0);
                announcement.title = item.value("title", std::string());
                announcement.body = item.value("body", std::string());
            }
        }
        callback(ok, announcement, error);
    });
}

}  // namespace cloud
