//
// cloud: footer status bar (system BottomBar with a fixed hint list).
//

#pragma once

#include <borealis.hpp>

namespace brls {
class Hints;
}

namespace cloud {

/// The console footer, built on borealis' own BottomBar so the battery, Wi-Fi,
/// clock, fonts and paddings are exactly the system ones. Its hint list is
/// normally filled from every action registered on the focused view (which is
/// what made the footer unreadable); here it is replaced with a fixed
/// "B back / A confirm" pair after each refresh.
class StatusBarView : public brls::Box {
public:
    StatusBarView();
    ~StatusBarView() override;

private:
    void rebuildHints();

    brls::Hints* hints = nullptr;
    brls::VoidEvent::Subscription hintsSubscription;
};

}  // namespace cloud
