//
// cloud: lightweight usage reporting (PV / UV).
//

#pragma once

#include <string>

namespace cloud {

/// Fire-and-forget usage event. "open" is sent once per launch, "page" when the
/// user switches tabs (page = recent / files / downloads / profile). The
/// request runs in the background and failures are ignored.
void reportUsage(const std::string& event, const std::string& page = "");

}  // namespace cloud
