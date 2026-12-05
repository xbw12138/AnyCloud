//
// cloud: painted loading spinner (rotating arc + caption).
//

#include "cloud/ui/loading_spinner.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace cloud {

LoadingSpinner::LoadingSpinner() {
    this->setFocusable(false);
    this->setWidth(84);
    this->setHeight(84);
}

void LoadingSpinner::draw(NVGcontext* vg, float x, float y, float width,
                          float height, brls::Style style,
                          brls::FrameContext* ctx) {
    if (width <= 0 || height <= 0) return;
    nvgFontFaceId(vg, brls::Application::getDefaultFont());
    const float radius = std::min(width, height) * 0.34f;
    const float cx = x + width * 0.5f;
    const float cy = y + height * 0.5f;
    const double now =
        std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const float start = (float)(fmod(now, 1.2) / 1.2 * 2.0 * M_PI);

    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, radius);
    nvgStrokeWidth(vg, 4.0f);
    nvgStrokeColor(vg, nvgRGBA(255, 255, 255, 40));
    nvgStroke(vg);

    nvgBeginPath(vg);
    nvgArc(vg, cx, cy, radius, start, start + (float)(M_PI * 1.35), NVG_CW);
    nvgLineCap(vg, NVG_ROUND);
    nvgStrokeWidth(vg, 4.0f);
    nvgStrokeColor(vg, nvgRGBA(255, 255, 255, 240));
    nvgStroke(vg);

    if (!this->caption.empty()) {
        nvgFontSize(vg, 15.0f);
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 205));
        nvgText(vg, cx, cy + radius + 12.0f, this->caption.c_str(), nullptr);
    }
}

}  // namespace cloud
