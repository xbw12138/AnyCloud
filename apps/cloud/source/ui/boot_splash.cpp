//
// cloud: Switch-style boot animation, shown over the tab shell once.
//

#include "cloud/ui/boot_splash.hpp"

#include <algorithm>
#include <cmath>

namespace cloud {

namespace {

// Timeline of the 1.8s intro, as fractions of the whole animation.
constexpr float kSlideEnd = 0.40f;
constexpr float kTextStart = 0.34f;
constexpr float kTextEnd = 0.66f;
constexpr float kFadeStart = 0.84f;

float clamp01(float value) {
    return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
}

float easeOutCubic(float t) {
    t = clamp01(t);
    const float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

NVGcolor withAlpha(NVGcolor color, float alpha) {
    return nvgRGBAf(color.r, color.g, color.b, color.a * clamp01(alpha));
}

/// One Joy-Con: a tall rounded pill with a minus / plus near the top and the
/// stick below it.
void drawJoycon(NVGcontext* vg, float cx, float cy, float w, float h,
                NVGcolor color, bool plus, float alpha) {
    const NVGcolor white = nvgRGB(255, 255, 255);

    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w * 0.5f, cy - h * 0.5f, w, h, w * 0.5f);
    nvgFillColor(vg, withAlpha(color, alpha));
    nvgFill(vg);

    // A faint inner rim keeps the pill from looking flat.
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w * 0.5f, cy - h * 0.5f, w, h, w * 0.5f);
    nvgStrokeWidth(vg, 2.0f);
    nvgStrokeColor(vg, withAlpha(white, alpha * 0.20f));
    nvgStroke(vg);

    const float barW = w * 0.34f;
    const float barT = std::max(4.0f, h * 0.020f);
    const float barY = cy - h * 0.33f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - barW * 0.5f, barY - barT * 0.5f, barW, barT,
                   barT * 0.5f);
    nvgFillColor(vg, withAlpha(white, alpha * 0.92f));
    nvgFill(vg);
    if (plus) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - barT * 0.5f, barY - barW * 0.5f, barT, barW,
                       barT * 0.5f);
        nvgFillColor(vg, withAlpha(white, alpha * 0.92f));
        nvgFill(vg);
    }

    const float stickR = w * 0.24f;
    const float stickY = cy + h * 0.24f;
    nvgBeginPath(vg);
    nvgCircle(vg, cx, stickY, stickR);
    nvgFillColor(vg, withAlpha(nvgRGB(24, 26, 31), alpha * 0.60f));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, stickY, stickR);
    nvgStrokeWidth(vg, std::max(2.0f, w * 0.035f));
    nvgStrokeColor(vg, withAlpha(white, alpha * 0.78f));
    nvgStroke(vg);
}

}  // namespace

BootSplashView::BootSplashView(brls::Box* shell, std::function<void()> onFinished)
    : shell(shell), onFinished(std::move(onFinished)) {
    // Focusable only so the intro can take the focus itself: borealis draws
    // the focused view's highlight on top of everything, which would leave a
    // selection ring over the intro. The highlight is hidden, so taking the
    // focus just suppresses the shell's ring.
    this->setFocusable(true);
    this->setHideHighlight(true);
    this->setPositionType(brls::PositionType::ABSOLUTE);
    this->setPositionTop(0);
    this->setPositionLeft(0);
    this->setWidthPercentage(100);
    this->setHeightPercentage(100);

    this->progress.reset(0.0f);
    this->progress.addStep(1.0f, 1800, brls::EasingFunction::linear);
    this->progress.setTickCallback([this] {
        // Ticks run before the frame is drawn, so the very first rendered
        // frame already has the shell's highlight suppressed.
        if (!this->tookFocus) {
            this->tookFocus = true;
            brls::Application::giveFocus(this);
        }
        this->invalidate();
    });
    this->progress.setEndCallback([this](bool finished) {
        if (!finished) return;
        this->releaseInputs();
        // Focus the shell again *before* this view is freed. Root's
        // "last focused child" still points at this intro, so clear it first:
        // otherwise getDefaultFocus() would resolve right back to a view that
        // is about to be deleted, leaving a dangling current focus that
        // crashes on the next D-pad press.
        if (this->shell) {
            this->shell->setLastFocusedView(nullptr);
            this->setFocusable(false);
            brls::Application::giveFocus(this->shell);
        }
        // Deferred dialogs (announcement, update) wait for this moment: pushed
        // during the intro they would lose the focus to the shell below.
        if (this->onFinished) {
            auto finishedCallback = std::move(this->onFinished);
            this->onFinished = nullptr;
            finishedCallback();
        }
        // Ticking erases itself before running the end callback, so freeing
        // the overlay here is safe.
        brls::Box* parent = dynamic_cast<brls::Box*>(this->getParent());
        if (parent) parent->removeView(this);
    });

    // The shell under the overlay must not react to a stray button press
    // while the intro is playing.
    brls::Application::blockInputs();
    this->inputBlocked = true;
    this->progress.start();
}

BootSplashView::~BootSplashView() { this->releaseInputs(); }

void BootSplashView::releaseInputs() {
    if (!this->inputBlocked) return;
    this->inputBlocked = false;
    brls::Application::unblockInputs();
}

void BootSplashView::draw(NVGcontext* vg, float x, float y, float width,
                          float height, brls::Style style,
                          brls::FrameContext* ctx) {
    if (width <= 0 || height <= 0) return;

    brls::Theme theme = brls::Application::getTheme();
    const float p = this->progress.getValue();
    const float slide = easeOutCubic(p / kSlideEnd);
    const float text = clamp01((p - kTextStart) / (kTextEnd - kTextStart));
    const float fade =
        p < kFadeStart ? 1.0f : 1.0f - clamp01((p - kFadeStart) / (1.0f - kFadeStart));

    const float cx = x + width * 0.5f;
    const float cy = y + height * 0.5f;

    // Opaque canvas, so nothing of the UI behind shows during the intro.
    nvgBeginPath(vg);
    nvgRect(vg, x, y, width, height);
    nvgFillColor(vg, withAlpha(theme["cloud/bg"], fade));
    nvgFill(vg);

    const float pillH = height * 0.30f;
    const float pillW = pillH * 0.34f;
    const float gap = pillW * 0.24f;
    const float offset = (1.0f - slide) * width * 0.55f;
    const float pillCy = cy - height * 0.05f;

    // Soft accent bloom behind the pills.
    NVGcolor accent = theme["brls/accent"];
    NVGpaint glow = nvgRadialGradient(
        vg, cx, pillCy, pillW * 0.4f, pillH * 1.1f,
        withAlpha(nvgRGBAf(accent.r, accent.g, accent.b, 0.22f), fade),
        withAlpha(nvgRGBAf(accent.r, accent.g, accent.b, 0.0f), fade));
    nvgBeginPath(vg);
    nvgRect(vg, cx - pillH, pillCy - pillH, pillH * 2.0f, pillH * 2.0f);
    nvgFillPaint(vg, glow);
    nvgFill(vg);

    const float leftCx = cx - gap * 0.5f - pillW * 0.5f - offset;
    const float rightCx = cx + gap * 0.5f + pillW * 0.5f + offset;
    drawJoycon(vg, leftCx, pillCy, pillW, pillH, nvgRGB(0, 195, 227), false,
               fade);
    drawJoycon(vg, rightCx, pillCy, pillW, pillH, nvgRGB(255, 60, 40), true,
               fade);

    if (text <= 0.0f) return;

    nvgFontFaceId(vg, brls::Application::getDefaultFont());
    nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    nvgFontSize(vg, height * 0.052f);
    nvgFillColor(vg, withAlpha(theme["cloud/text"], fade * text));
    nvgText(vg, cx, pillCy + pillH * 0.5f + height * 0.085f, "AnyCloud",
            nullptr);

    nvgFontSize(vg, height * 0.020f);
    nvgFillColor(vg, withAlpha(theme["cloud/text_secondary"], fade * text));
    nvgText(vg, cx, pillCy + pillH * 0.5f + height * 0.135f,
            brls::getStr("cloud/profile/about_tagline").c_str(), nullptr);
}

}  // namespace cloud
