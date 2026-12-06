//
// cloud: thin reading progress line shared by the shelf and the comic reader.
//

#pragma once

#include <algorithm>

#include <borealis.hpp>

namespace cloud {

class ProgressLine : public brls::View {
public:
    void setProgress(float value) {
        const float next = std::min(1.0f, std::max(0.0f, value));
        if (next == this->progress) return;
        this->progress = next;
        this->invalidate();
    }

    float getProgress() const { return this->progress; }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();
        const float radius = height * 0.5f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, radius);
        nvgFillColor(vg, this->a(theme["cloud/border"]));
        nvgFill(vg);

        if (this->progress <= 0) return;
        // Keep the rounded cap well formed for tiny values.
        const float fillWidth = std::max(height, width * this->progress);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, fillWidth, height, radius);
        nvgFillColor(vg, this->a(theme["brls/accent"]));
        nvgFill(vg);
    }

private:
    float progress = 0;
};

}  // namespace cloud
