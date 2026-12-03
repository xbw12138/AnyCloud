//
// cloud: settings page (decoding options, hint bar, boot animation, licenses).
//

#pragma once

#include <borealis.hpp>

#include <memory>

namespace cloud {

/// Full-screen settings page. It only holds the options that are not tied to
/// a single playback session; volume / speed / aspect still live in the
/// player's X menu.
class SettingsPage : public brls::Activity {
public:
    SettingsPage() = default;
    ~SettingsPage() override;

    brls::View* createContentView() override;

private:
    /// Cleared when the page is destroyed, so late update-check replies do not
    /// touch a freed row.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    /// True while a background update check is running, so a second press on
    /// the row does not start another one.
    bool checkingUpdate = false;
};

}  // namespace cloud
