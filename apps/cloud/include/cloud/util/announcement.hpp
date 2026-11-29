//
// cloud: startup announcement fetched from the backend.
//

#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace cloud {

/// Latest announcement published for this app. `id` is 0 when there is none.
struct Announcement {
    uint64_t id = 0;
    std::string title;
    std::string body;
};

/// Fetches the latest published announcement. The callback runs on a worker
/// thread; `ok` is false on network / parse errors.
void fetchAnnouncement(
    std::function<void(bool ok, const Announcement& announcement,
                       const std::string& error)>
        callback);

}  // namespace cloud
