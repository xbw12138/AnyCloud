//
// cloud: LAN http share of the SD card + "push to Switch" playback endpoint.
//

#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace cloud {

/// Serves the SD card over http on the local network so a phone or PC can
/// browse, stream (Range) and download files. The same listener accepts
/// POST /push, which opens a remote video / audio url in the player.
///
/// Off by default; enabled from Settings. An optional 4 digit PIN and a
/// private-address check keep strangers out of a shared network.
class SdShare {
public:
    static SdShare& instance();

    /// Starts the listener if needed. Returns false and fills `error` when no
    /// port could be bound.
    bool start(std::string& error);
    void stop();
    bool running() const;

    /// "http://192.168.1.20:18080", empty before start().
    std::string url() const;
    /// Best guess of the console's LAN address ("" when offline).
    static std::string localAddress();

    /// 4 digit PIN stored in config; empty means no PIN.
    static std::string pin();
    static void setPin(const std::string& pin);

private:
    SdShare() = default;
    ~SdShare() = default;

    static void* acceptEntry(void* arg);
    static void* workEntry(void* arg);

    mutable std::mutex mutex;
    int listenFd = -1;
    int listenPort = 0;
    bool workersStarted = false;
    /// Accepted sockets, shut down on stop() so no worker stays blocked in
    /// recv() while the app is exiting.
    std::vector<int> clients;

    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::vector<int> pending;
    bool stopping = false;
};

}  // namespace cloud
