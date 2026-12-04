//
// cloud: names of the bookkeeping files an in-flight download leaves behind.
//

#pragma once

#include <string>

namespace cloud {

/// Downloads write "<name>.part" plus "<name>.part.json" next to the target
/// and rename them when finished. They are internal state, not user files, so
/// the local listings hide them.
inline bool isPartialDownloadName(const std::string& name) {
    static const char* const kSuffixes[] = {".part.json.tmp", ".part.json",
                                            ".part"};
    for (const char* suffix : kSuffixes) {
        const size_t length = std::string(suffix).size();
        if (name.size() > length &&
            name.compare(name.size() - length, length, suffix) == 0)
            return true;
    }
    return false;
}

}  // namespace cloud
