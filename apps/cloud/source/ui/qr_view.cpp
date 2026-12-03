//
// cloud: small QR code view drawn straight into NanoVG.
//

#include "cloud/ui/qr_view.hpp"

#include <qrcodegen.hpp>

#include <algorithm>
#include <exception>

namespace cloud {

bool QrView::setContent(const std::string& text) {
    this->modules.clear();
    this->size = 0;
    if (text.empty()) {
        this->invalidate();
        return false;
    }
    try {
        const qrcodegen::QrCode qr =
            qrcodegen::QrCode::encodeText(text.c_str(),
                                          qrcodegen::QrCode::Ecc::MEDIUM);
        this->size = qr.getSize();
        this->modules.resize((size_t)this->size * this->size);
        for (int y = 0; y < this->size; y++)
            for (int x = 0; x < this->size; x++)
                this->modules[(size_t)y * this->size + x] =
                    qr.getModule(x, y) ? 1 : 0;
    } catch (const std::exception&) {
        this->size = 0;
        this->modules.clear();
        this->invalidate();
        return false;
    }
    this->invalidate();
    return true;
}

void QrView::draw(NVGcontext* vg, float x, float y, float width, float height,
                  brls::Style style, brls::FrameContext* ctx) {
    (void)style;
    (void)ctx;
    if (this->size <= 0 || width <= 0 || height <= 0) return;

    const float side = std::min(width, height);
    const float ox = x + (width - side) / 2.0f;
    const float oy = y + (height - side) / 2.0f;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, ox, oy, side, side, 14.0f);
    nvgFillColor(vg, nvgRGB(255, 255, 255));
    nvgFill(vg);

    const int quiet = 2;
    const float cell = side / (float)(this->size + quiet * 2);
    nvgBeginPath(vg);
    for (int row = 0; row < this->size; row++) {
        for (int col = 0; col < this->size; col++) {
            if (!this->modules[(size_t)row * this->size + col]) continue;
            nvgRect(vg, ox + (quiet + col) * cell, oy + (quiet + row) * cell,
                    cell + 0.5f, cell + 0.5f);
        }
    }
    nvgFillColor(vg, nvgRGB(16, 18, 22));
    nvgFill(vg);
}

}  // namespace cloud
