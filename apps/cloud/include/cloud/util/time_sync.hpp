//
// cloud: internet clock sync.
//

#pragma once

#include <cstdint>
#include <functional>

namespace cloud {

/// Reads the current UTC time from the HTTP "date" header of a time source and
/// applies it to the console clock, so certificate checks and "recent" dates
/// stop depending on a clock the user never set.
///
/// `callback(applied, epochSeconds)` runs on a worker thread; `applied` is
/// false when the network failed or the console refused the update.
void syncInternetTime(std::function<void(bool applied, int64_t epoch)> callback);

}  // namespace cloud
