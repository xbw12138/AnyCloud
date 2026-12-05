//
// cloud: painted loading spinner (rotating arc + caption).
//

#pragma once

#include <borealis.hpp>

#include <string>

namespace cloud {

/// Rotating arc with a caption, drawn while a media item has no frame yet. It
/// is painted instead of built from widgets so it stays transparent: an opaque
/// loading card over the picture looked like a broken player.
class LoadingSpinner : public brls::View {
public:
    LoadingSpinner();

    void setCaption(std::string value) { this->caption = std::move(value); }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    std::string caption;
};

}  // namespace cloud
