//
// cloud: live speech recognition for video subtitles (Vosk).
//

#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace cloud {

/// Decodes the audio track of the file mpv is playing and feeds it to Vosk,
/// reporting partial and final captions. The recognizer runs on its own
/// thread; the text callback fires from there, so callers marshalling to the
/// UI must post to the main thread themselves.
class LiveAsr {
public:
    static LiveAsr& instance();

    /// True when the small Chinese model is unpacked on the SD card.
    static bool modelReady();
    /// Directory of the unpacked model ("<data>/asr/model").
    static std::string modelDir();

    /// `final=false` carries the running hypothesis, `final=true` a completed
    /// utterance. An empty final line clears the caption.
    using TextCallback =
        std::function<void(const std::string& text, bool final)>;
    void setTextCallback(TextCallback callback);

    /// Human readable state for the player OSD: "loading", "no-audio",
    /// "error". An empty string means the tap is running normally.
    using StatusCallback = std::function<void(const std::string& status)>;
    void setStatusCallback(StatusCallback callback);

    /// Starts decoding `url` (SD path, direct link or HLS playlist) and feeding
    /// 16 kHz mono PCM to Vosk. `headers` are forwarded to ffmpeg.
    bool start(const std::string& url, const std::string& headers);
    void stop();
    bool running() const { return this->active.load(); }

    /// Rewrites the model's decoding config for 0 = fast, 1 = balanced,
    /// 2 = accurate. The cached model has to be unloaded afterwards for the
    /// new parameters to be read.
    static bool applyQuality(int mode);
    /// Frees the cached Vosk model; the next start() loads it again.
    static void unloadModel();
    /// How far ahead of the playback clock audio is fed. Smaller keeps the
    /// captions closer to the picture, larger gives the decoder more context.
    void setLookaheadMs(int milliseconds);

private:
    LiveAsr() = default;
    ~LiveAsr();
    LiveAsr(const LiveAsr&) = delete;
    LiveAsr& operator=(const LiveAsr&) = delete;

    void run(std::string url, std::string headers);
    void emit(const std::string& text, bool final);

    std::thread worker;
    std::atomic<bool> active{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<int> lookaheadMs{800};
    TextCallback onText;
    StatusCallback onStatus;
};

/// Downloads the Vosk small Chinese model (about 42 MB) and unpacks it into
/// modelDir(). Both callbacks fire from a background thread.
void downloadAsrModel(
    std::function<void(int percent, const std::string& status)> progress,
    std::function<void(bool ok, const std::string& error)> done);

}  // namespace cloud
