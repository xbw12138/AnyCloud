//
// cloud: account card + provider actions page.
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <memory>
#include <string>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

class StorageBar;
class ActionTile;
class AvatarView;
class TvEntryCard;

/// One recently watched channel, as the live TV card draws it.
struct TvRecentChannel {
    std::string name;
    std::string logo;
    std::string group;
};

/// Lets the user pick another drive. Shared by the account page and the badge
/// in the tab bar; does nothing when only one drive is available.
void showProviderPicker(std::function<void()> onChanged = {});

/// Rebuilds the live TV card of the profile page, if one is alive. The LAN
/// share saves the playlist source from a phone, on a worker thread, where
/// nothing tells the UI — without this the card keeps its old button label.
void refreshLiveTvCard();

/// Account overview: avatar, nickname, membership and storage usage inside a
/// single card, with refresh / sign-in actions underneath.
class ProfilePage : public brls::Box {
public:
    ProfilePage();
    ~ProfilePage() override;

    void willAppear(bool resetState = false) override;

    /// Drops cached account data and reloads it, e.g. after the drive was
    /// changed from the badge in the tab bar.
    void reload();

    /// Recreates the live TV card when what it shows changed. Public because
    /// refreshLiveTvCard() calls it from outside.
    void rebuildTvCard();

private:
    void build();
    void refreshAccount();
    void applyAccount();
    void loadAvatar(const std::string& url);

    void openLogin();
    void logout();
    void openProviderMenu();
    /// Asks for the IPTV playlist source (a URL or an sdmc: path). Used by the
    /// "watch TV" card when no source is set yet.
    void openTvSource();
    /// Three-way source picker: import an .m3u from the card, type an address,
    /// or show the LAN share address + QR.
    void openSourceMenu();
    /// Lists the saved accounts of the current drive, plus an "add" entry.
    void openAccountPicker();
    /// Saved name of the account the card is showing.
    std::string accountLabel() const;
    /// Opens the TV page, asking for the playlist source first when there is
    /// none yet.
    void openTvPage();
    /// A recent-channel tile was pressed: make it the last watched channel and
    /// go straight there.
    void openRecentChannel(const std::string& name, const std::string& logo);
    /// Re-points the left / right routes between the TV card and the right
    /// column. Called after the card is (re)built, because a rebuild frees the
    /// old card.
    void wireCardFocus();
    /// The watched channels stored in the config, newest first.
    std::vector<TvRecentChannel> watchedHistory() const;
    /// Draws the card from `recent`.
    void buildTvCard(const std::vector<TvRecentChannel>& recent);
    /// Fills the card with the playlist's first channels while the watched
    /// history is still short.
    void fetchSuggestedChannels();

    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    brls::Label* avatarLabel = nullptr;
    AvatarView* avatarView = nullptr;
    std::string avatarUrl;
    brls::Label* nicknameLabel = nullptr;
    brls::Label* memberLabel = nullptr;
    brls::Box* capacityBox = nullptr;
    brls::Label* capacityValue = nullptr;
    StorageBar* capacityBar = nullptr;

    /// 可滚内容：账号卡、动作行、设置行和入口卡都塞在这里面。这一页比屏幕高，
    /// 不滚的话看电视入口卡的底部会被切在屏幕外面。
    brls::Box* content = nullptr;

    ActionTile* refreshTile = nullptr;
    ActionTile* switchTile = nullptr;
    brls::Box* switchButton = nullptr;
    ActionTile* accountTile = nullptr;
    /// The live TV entry card and the row holding it, so it can be rebuilt.
    brls::Box* entryRow = nullptr;
    TvEntryCard* tvCard = nullptr;
    /// The three tiles of the right column, for their LEFT routes.
    std::vector<brls::View*> rightTiles;
    /// What the current card was built from; a mismatch means "rebuild".
    std::string cardFingerprint;
    /// True while the suggestion fetch is running, so a second rebuild does not
    /// start another one.
    bool suggesting = false;

    bool loggedIn = false;
    bool refreshing = false;
    /// Bumped per account request so late replies and the watchdog can be told
    /// apart from the current one.
    uint64_t accountRequest = 0;
    AccountInfo account;
    /// Last drive generation this card was rendered for. A login page pops
    /// back without re-triggering willAppear, so the card also watches the
    /// generation through the run loop.
    int driveGeneration = -1;
    brls::VoidEvent::Subscription driveSubscription;
};

}  // namespace cloud
