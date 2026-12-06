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
