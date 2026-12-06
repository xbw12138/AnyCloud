//
// cloud: passive "now playing" overlay shown while music plays outside the
// player page.
//

#pragma once

#include <borealis.hpp>

#include <string>

namespace cloud {

/// Small pill in the lower right corner: animated bars, track title, artist and
/// the R3 hint. Draws nothing unless `MusicSession` reports background music.
class NowPlayingOverlay : public brls::View {
public:
    NowPlayingOverlay();

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    /// Text measurement is expensive, and draw() runs at 60 fps. The fitted
    /// title/artist only change with the track or the pill width.
    std::string cachedTitleSource;
    std::string cachedArtistSource;
    std::string cachedTitle;
    std::string cachedArtist;
    float cachedWidth = -1.0f;
};

/// Adds the overlay to `page` (lower right corner) and binds R3 there to jump
/// back into the audio player. Pages that are full-screen activities call this
/// so the pill is visible everywhere, not only in the tab shell.
/// `bottomMargin` lifts it above the status bar when one is shown.
void attachNowPlayingOverlay(brls::Box* page, float bottomMargin = 24);

}  // namespace cloud
