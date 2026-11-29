//
// cloud: local crash / playback error log with one-click upload.
//

#pragma once

#include <cstdint>
#include <ctime>
#include <string>

namespace cloud {

/// Keeps a small error log on the SD card so a crash or a failed playback can
/// be reported without a PC. Only error lines and the app version are stored:
/// no account data, cookies, file names or playback history.
class ErrorLog {
public:
    static ErrorLog& instance();

    /// Called once at startup, after config.json is loaded. Marks the session
    /// as running so the next start can tell a crash from a clean exit.
    void beginSession(const std::string& version);
    /// Called on a normal shutdown: clears the "still running" marker.
    void endSession();

    /// Appends one timestamped error line. Empty lines are ignored and each
    /// line is clipped, so a misbehaving library cannot fill the card.
    void write(const std::string& message);

    /// Same as write(), after replacing http(s) URLs and local paths with
    /// placeholders. Use it for messages that come from libraries or remote
    /// servers, which may embed signed urls / file names.
    void writeScrubbed(const std::string& message);

    /// True when the previous session never reached endSession().
    bool lastSessionCrashed() const { return crashed; }

    /// Bytes currently used by the log file.
    uint64_t size() const;

    /// Builds the text that gets uploaded (version header + privacy notice +
    /// error lines). Shown to the user before they decide to upload it.
    std::string reportText(const std::string& version) const;

    /// Writes reportText() to a file and returns its path, empty when it could
    /// not be written.
    std::string buildReport(const std::string& version) const;

    /// Uploads the report to the AnyCloud backend. Blocks, run it on a worker.
    bool upload(const std::string& version, std::string& error) const;

    /// Stable, random per-install id. It is not derived from the console and
    /// contains nothing identifying.
    std::string deviceId() const;

private:
    ErrorLog() = default;

    bool crashed = false;
    /// Wall clock of beginSession(), reported as the session uptime.
    time_t sessionStart = 0;
};

}  // namespace cloud
