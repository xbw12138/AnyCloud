//
// cloud: in-app "Live TV" page (channels of the configured IPTV playlist).
//

#pragma once

#include <borealis.hpp>

#include <memory>
#include <string>
#include <vector>

#include "cloud/util/iptv_source.hpp"

namespace cloud {

/// Lists the channels of the m3u playlist the user set in Settings. The list is
/// fetched on a worker thread when the page opens and rebuilt on the UI thread;
/// picking a channel hands one of its streams to PlayerPage.
class TvPage : public brls::Activity {
public:
    brls::View* createContentView() override;
    ~TvPage() override;

private:
    /// Starts the fetch; `forceRefresh` bypasses the in-memory playlist.
    void load(bool forceRefresh);
    /// Fills the list from `snapshot`; runs on the UI thread.
    void rebuild(const IptvSnapshot& snapshot);
    /// Plays one stream of a channel through a minimal provider; `lines` holds
    /// the channel's mirrors so the player can fall back when one is dead.
    void play(const std::string& name, const std::string& url,
              const std::vector<std::string>& lines, size_t index);
    /// One line plays at once, several lines open a picker.
    void openChannel(const IptvChannel& channel);
    /// Mirror picker; `speeds` holds the measured KB/s of each mirror and the
    /// sheet opens on the fastest one.
    void showLineSheet(const std::string& name,
                       const std::vector<std::string>& urls,
                       const std::vector<double>& speeds);

    /// Cleared when the page is destroyed, so a late reply from the worker
    /// thread does not touch freed labels.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    brls::Label* subtitleLabel = nullptr;
    brls::Label* statusLabel = nullptr;
    brls::Box* listBox = nullptr;
    brls::ScrollingFrame* scrollFrame = nullptr;
    /// True while a fetch is running, so a second press on "refresh" waits.
    bool loading = false;
};

}  // namespace cloud
