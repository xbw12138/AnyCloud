//
// cloud: footer status bar (system BottomBar with a fixed hint list).
//

#include "cloud/ui/status_bar.hpp"

#include <borealis/views/bottom_bar.hpp>
#include <borealis/views/hint.hpp>

using namespace brls::literals;

namespace cloud {

namespace {

brls::Hints* findHints(brls::View* view) {
    if (!view) return nullptr;
    if (auto* hints = dynamic_cast<brls::Hints*>(view)) return hints;
    if (auto* box = dynamic_cast<brls::Box*>(view)) {
        for (auto* child : box->getChildren()) {
            if (auto* hints = findHints(child)) return hints;
        }
    }
    return nullptr;
}

/// A stock Hint with a no-op action; only the labels/shortcut are used.
brls::Hint* makeHint(brls::ControllerButton button, const std::string& text) {
    brls::Action action;
    action.button = button;
    action.identifier = ACTION_NONE;
    action.hintText = text;
    action.available = true;
    action.hidden = false;
    action.allowRepeating = false;
    action.sound = brls::Sound::SOUND_NONE;
    action.actionListener = [](brls::View*) { return true; };

    brls::Hint* hint = new brls::Hint(action, false);
    // Hint::Hint dims itself when inputs are blocked, which is the case while
    // the shell activity is being pushed. Restore the normal text colour.
    brls::Theme theme = brls::Application::getTheme();
    if (auto* icon = dynamic_cast<brls::Label*>(hint->getView("icon")))
        icon->setTextColor(theme["brls/text"]);
    if (auto* label = dynamic_cast<brls::Label*>(hint->getView("hint")))
        label->setTextColor(theme["brls/text"]);
    return hint;
}

}  // namespace

StatusBarView::StatusBarView() {
    this->setAxis(brls::Axis::COLUMN);

    brls::BottomBar* bar = new brls::BottomBar();
    this->addView(bar);
    this->hints = findHints(bar);

    // BottomBar's own Hints subscribes first and refills from the focus chain;
    // this subscription runs afterwards and puts the two fixed hints back.
    this->hintsSubscription =
        brls::Application::getGlobalHintsUpdateEvent()->subscribe(
            [this] { this->rebuildHints(); });
    this->rebuildHints();
}

StatusBarView::~StatusBarView() {
    brls::Application::getGlobalHintsUpdateEvent()->unsubscribe(
        this->hintsSubscription);
}

void StatusBarView::rebuildHints() {
    if (!this->hints) return;
    this->hints->clearViews();
    this->hints->addView(makeHint(brls::BUTTON_B, "hints/back"_i18n));
    this->hints->addView(makeHint(brls::BUTTON_A, "hints/ok"_i18n));
}

}  // namespace cloud
