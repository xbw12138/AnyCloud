//
// cloud: small QR code view drawn straight into NanoVG.
//

#pragma once

#include <borealis.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace cloud {

/// Draws a QR code for the share url without going through an image file.
class QrView : public brls::View {
public:
    QrView() { this->setClipsToBounds(false); }

    /// Encodes `text`; returns false when it cannot be represented.
    bool setContent(const std::string& text);

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    int size = 0;
    std::vector<uint8_t> modules;
};

}  // namespace cloud
