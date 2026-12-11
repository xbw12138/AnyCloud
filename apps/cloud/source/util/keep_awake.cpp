//
// cloud: reference-counted keep-awake holds. Playback and transfers both need
// the console to stay awake, and one finishing must not release the other's
// hold, so each holder is counted separately.
//

#include "cloud/util/keep_awake.hpp"

#include <borealis/core/application.hpp>
#include <borealis/core/thread.hpp>

#include <map>
#include <mutex>

namespace cloud {
namespace {

std::mutex g_mutex;
std::map<std::string, int> g_holds;

}  // namespace

void keepAwake(const std::string& holder) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_holds[holder] += 1;
    }
    brls::sync([] {
        brls::Application::getPlatform()->disableScreenDimming(
            true, "keep awake", "cloud");
    });
}

void releaseAwake(const std::string& holder) {
    bool active;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_holds.find(holder);
        if (it != g_holds.end() && --it->second <= 0) g_holds.erase(it);
        active = !g_holds.empty();
    }
    brls::sync([active] {
        brls::Application::getPlatform()->disableScreenDimming(
            active, "keep awake", "cloud");
    });
}

}  // namespace cloud
