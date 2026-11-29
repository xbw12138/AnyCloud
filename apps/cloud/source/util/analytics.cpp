//
// cloud: lightweight usage reporting (PV / UV).
//

#include "cloud/util/analytics.hpp"

#include <cpr/async.h>

#include "cloud/util/error_log.hpp"
#include "nxkit/http_client.hpp"

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

namespace cloud {

namespace {
constexpr const char* kBaseUrl = "https://ecfun.cc";
constexpr const char* kVisitPath = "/api/v1/analytics/visit";
}  // namespace

void reportUsage(const std::string& event, const std::string& page) {
    // deviceId() reads / writes config.json, so call it on the caller thread
    // (UI) and only hand the finished payload to the worker.
    const std::string device = ErrorLog::instance().deviceId();
    nlohmann::json body = {
        {"device", device},
        {"app", "cloud"},
        {"event", event},
        {"page", page},
        {"version", NXKIT_APP_VERSION},
    };

    cpr::async([body] {
        nxkit::HttpClient client;
        client.setBaseUrl(kBaseUrl);
        client.setTimeout(8000);
        // Failure is not actionable for the user; the next launch simply
        // reports again.
        client.postJson(kVisitPath, {}, body);
    });
}

}  // namespace cloud
