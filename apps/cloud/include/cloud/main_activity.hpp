//
// cloud: main activity with the file browser and profile tabs.
//

#pragma once

#include <borealis.hpp>

namespace cloud {

class MainActivity : public brls::Activity {
public:
    ~MainActivity() override;
    brls::View* createContentView() override;
    /// Breadcrumb: this is the first callback when the app comes back from the
    /// background. "Tapping the icon and waiting" needs a start point in the
    /// log or there is no way to tell app time from system time.
    void onResume() override;

    /// Drops the foreground keep-awake hold while suspended (see the .cpp) and
    /// leaves a breadcrumb, so a stuck suspend/resume window is visible.
    void onPause() override;

    /// Subscribes a rate-limited heartbeat to the main loop, so a frozen
    /// screen can be told apart from a stopped loop. See the .cpp.
    void startLoopHeartbeat();
};

/// Switches the top tab bar to the download manager tab. Used right after a
/// download is queued so the new task is immediately visible.
void focusDownloadsTab();

/// Re-reads the active drive and updates the badge at the right end of the tab
/// bar.
void refreshProviderBadge();

/// Shows a transient bottom-centred toast over the shell. Replaces
/// brls::Application::notify(), which is a stub in this borealis fork.
void showAppToast(const std::string& text);

}  // namespace cloud
