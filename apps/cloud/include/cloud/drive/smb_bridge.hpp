//
// cloud: local http bridge that exposes SMB files to mpv and the image/pdf
// viewers, which only speak http.
//

#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/smb_session.hpp"

namespace cloud {

/// Serves saved SMB shares on 127.0.0.1 so every player/viewer that talks http
/// (mpv, libcurl based downloader, image and document viewers) can read the
/// file with plain Range requests. The stream url carries the connection id,
/// so several shares can be served side by side.
class SmbBridge {
public:
    static SmbBridge& instance();

    /// Replaces the credentials used by incoming requests of one share.
    void setConfig(const std::string& connectionId, const SmbConfig& config);
    SmbConfig config(const std::string& connectionId) const;
    void removeConfig(const std::string& connectionId);

    /// Playable url for a path inside the share. Empty when the server could
    /// not be started.
    std::string urlFor(const std::string& connectionId,
                       const std::string& path);

    /// Starts the listener if needed and returns its base url (empty when it
    /// could not be started). Cheap after the first call, so the share form
    /// can run it once and keep media opens free of any wait.
    std::string start();

    /// Stops the listener and unblocks every client. Must run while the
    /// platform is still alive: leaving accept()/recv() blocked makes libnx's
    /// socketExit hang, which is the black screen seen after quitting.
    void stop();
    /// True once stop() was called; long transfers should bail out.
    bool stopping() const { return this->stopFlag.load(); }

private:
    SmbBridge() = default;
    ~SmbBridge() = default;

    /// Accepts clients and hands them to the workers. Runs on its own thread.
    void run();
    /// Serves queued sockets one at a time. Runs on its own thread.
    void work();

    static void* listenEntry(void* arg);
    static void* workEntry(void* arg);

    void trackClient(int fd);
    void untrackClient(int fd);

    mutable std::mutex mutex;
    std::condition_variable ready;
    std::map<std::string, SmbConfig> credentials;
    std::string base;
    bool starting = false;
    bool finished = false;
    /// Port the listener bound last, used in the restart log.
    int listenPort = 0;
    /// Set by the listener thread while accept() is running. A port probe is
    /// unreliable here: the bind check reports a live listener as free on this
    /// stack, which restarted it on every media open.
    std::atomic<bool> listenerAlive{false};

    std::atomic<bool> stopFlag{false};
    std::mutex clientsMutex;
    /// Accepted sockets that are not closed yet, so stop() can shut them down.
    std::vector<int> clients;

    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::vector<int> pending;
};

}  // namespace cloud
