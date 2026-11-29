//
// cloud: Switch-style boot animation, shown over the tab shell once.
//

#pragma once

#include <borealis.hpp>

#include <functional>

namespace cloud {

/// Full-screen intro that removes itself when done: two Joy-Con shaped pills
/// slide in from the sides, the wordmark fades in below them and the whole
/// overlay fades out to reveal the UI.
///
/// It is a plain overlay instead of an Activity on purpose: replacing the
/// activity that runApp() pushed would leave the tab shell behind in the
/// stack.
class BootSplashView : public brls::View {
public:
    /// `shell` is the activity content box; focus is handed back to it when
    /// the intro ends. `onFinished` runs right before the overlay is freed, so
    /// dialogs (announcement / update) can be shown after the intro instead of
    /// on top of it.
    explicit BootSplashView(brls::Box* shell,
                            std::function<void()> onFinished = {});
    ~BootSplashView() override;

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    void releaseInputs();

    brls::Animatable progress{0.0f};
    brls::Box* shell = nullptr;
    std::function<void()> onFinished;
    bool inputBlocked = false;
    bool tookFocus = false;
};

}  // namespace cloud
