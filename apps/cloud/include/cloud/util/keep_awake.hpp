//
// cloud: reference-counted "keep the console awake" holds.
//

#pragma once

#include <string>

namespace cloud {

/// Takes a named keep-awake hold. The console stays awake (screen dimming and
/// the automatic sleep timer are suppressed) while at least one hold is active.
void keepAwake(const std::string& holder);

/// Releases the hold previously taken by `holder`. When the last hold goes
/// away the console may sleep again.
void releaseAwake(const std::string& holder);

}  // namespace cloud
