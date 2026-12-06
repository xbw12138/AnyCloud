#pragma once

#include <borealis.hpp>

#include <cstdint>
#include <string>

namespace cloud {

/// Decoder snapshot published by the player; the HUD draws a second line while
/// a video is being decoded.
struct PlayerPerfStats {
    std::string codec;          // "h264", "hevc", "flac", ...
    std::string hwdec;          // "SW" or the active mpv hwdec
    int width = 0;
    int height = 0;
    double fps = 0.0;
    int64_t droppedFrames = 0;
    double cacheSeconds = 0.0;
    /// Audio streams have no resolution/fps; the second line shows the output
    /// format instead (codec, sample rate, channel count).
    bool audio = false;
    int sampleRate = 0;
    int channels = 0;
};

void setPlayerPerfStats(const PlayerPerfStats& stats);
void clearPlayerPerfStats();

/// Whether the performance HUD is currently enabled.
bool perfOverlayEnabled();

/// Updates the live flag; the setting itself is persisted by the caller.
void setPerfOverlayEnabled(bool enabled);

/// Adds the HUD to a page root. It never takes focus and draws nothing while
/// disabled, so leaving it attached costs nothing. The readout floats in a
/// single line at the very top edge of the app, above whatever header the page
/// has; `top` / `right` only allow fine tuning.
void attachPerfOverlay(brls::Box* root, float top = 2.0f,
                       float right = 24.0f);

}  // namespace cloud
