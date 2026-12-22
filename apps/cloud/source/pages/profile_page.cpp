//
// cloud: account card + provider actions page.
//

#include "cloud/pages/profile_page.hpp"

#include <algorithm>
#include <vector>

#include <borealis/core/touch/tap_gesture.hpp>
#include <cpr/async.h>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/main_activity.hpp"
#include "cloud/pages/info_page.hpp"
#include "cloud/pages/login_page.hpp"
#include "cloud/pages/settings_page.hpp"
#include "cloud/pages/smb_login_view.hpp"
#include "nxkit/http_client.hpp"

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

std::string formatBytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sizeof(buf), "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else {
        snprintf(buf, sizeof(buf), "%.0f MB",
                 (double)bytes / (1024.0 * 1024.0));
    }
    return buf;
}

/// First UTF-8 character of `text`, used as the avatar initial.
std::string firstCharacter(const std::string& text) {
    if (text.empty()) return "?";
    size_t end = 1;
    while (end < text.size() && (text[end] & 0xC0) == 0x80) end++;
    return text.substr(0, end);
}

/// Pushes the share form as a standalone page: used to add a first share when
/// the drive does not exist yet, or to add another one from the account list.
void openSmbForm(const std::string& connectionId = "") {
    brls::Box* page = new brls::Box(brls::Axis::COLUMN);
    page->setGrow(1);
    page->setAlignItems(brls::AlignItems::CENTER);
    page->setJustifyContent(brls::JustifyContent::CENTER);
    page->addView(new SmbLoginView(connectionId));
    brls::Application::pushActivity(new brls::Activity(page));
}

}  // namespace

/// Storage usage bar: faint rounded track with an accent fill.
class StorageBar : public brls::View {
public:
    void setProgress(float value) {
        float next = std::min(1.0f, std::max(0.0f, value));
        if (next == this->progress) return;
        this->progress = next;
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();
        float radius = height / 2.0f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, radius);
        nvgFillColor(vg, this->a(theme["cloud/border"]));
        nvgFill(vg);

        if (this->progress <= 0) return;

        // Keep the fill at least as wide as it is tall so the rounded cap
        // stays well formed for tiny usage values.
        float fillWidth = std::max(height, width * this->progress);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, fillWidth, height, radius);
        nvgFillColor(vg, this->a(theme["brls/accent"]));
        nvgFill(vg);
    }

private:
    float progress = 0;
};

/// Circular remote avatar. Draws nothing until the image bytes arrive, so the
/// accent circle and initial behind it remain visible as a fallback.
class AvatarView : public brls::View {
public:
    void setImageData(const std::string& bytes) {
        this->bytes = bytes;
        this->failed = false;
        this->stale = true;
        this->invalidate();
    }

    void clear() {
        if (this->bytes.empty() && this->texture == 0) return;
        this->bytes.clear();
        this->stale = false;
        this->failed = false;
        this->texture = 0;
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0 || this->bytes.empty()) return;

        if (this->stale) {
            this->stale = false;
            this->texture =
                nvgCreateImageMem(vg, 0,
                                  reinterpret_cast<unsigned char*>(
                                      &this->bytes[0]),
                                  (int)this->bytes.size());
            if (this->texture <= 0) {
                this->failed = true;
                return;
            }
            nvgImageSize(vg, this->texture, &this->imageWidth,
                         &this->imageHeight);
        }
        if (this->failed || this->texture <= 0 || this->imageWidth <= 0 ||
            this->imageHeight <= 0)
            return;

        float cx = x + width * 0.5f;
        float cy = y + height * 0.5f;
        float radius = std::min(width, height) * 0.5f;

        // Aspect-fill the square image inside the circle.
        float scale = std::max((radius * 2.0f) / this->imageWidth,
                               (radius * 2.0f) / this->imageHeight);
        float drawWidth = this->imageWidth * scale;
        float drawHeight = this->imageHeight * scale;

        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, radius);
        nvgFillPaint(vg, nvgImagePattern(vg, cx - drawWidth / 2.0f,
                                        cy - drawHeight / 2.0f, drawWidth,
                                        drawHeight, 0.0f, this->texture, 1.0f));
        nvgFill(vg);
    }

private:
    std::string bytes;
    int texture = 0;
    int imageWidth = 0;
    int imageHeight = 0;
    bool stale = false;
    bool failed = false;
};

/// Two opposite arrows (a "swap" glyph) drawn with NanoVG: no icon font
/// involved, so it always renders.
class SwapArrowsView : public brls::View {
public:
    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();

        const float midY = y + height * 0.5f;
        const float gap = height * 0.22f;
        const float inset = width * 0.10f;
        const float left = x + inset;
        const float right = x + width - inset;
        const float head = 3.6f;

        nvgStrokeColor(vg, this->a(theme["cloud/text_secondary"]));
        nvgStrokeWidth(vg, 2.0f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);

        // Top line with the arrow head on the right: →
        nvgBeginPath(vg);
        nvgMoveTo(vg, left, midY - gap);
        nvgLineTo(vg, right, midY - gap);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, right - head, midY - gap - head);
        nvgLineTo(vg, right, midY - gap);
        nvgLineTo(vg, right - head, midY - gap + head);
        nvgStroke(vg);

        // Bottom line with the arrow head on the left: ←
        nvgBeginPath(vg);
        nvgMoveTo(vg, left, midY + gap);
        nvgLineTo(vg, right, midY + gap);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, left + head, midY + gap - head);
        nvgLineTo(vg, left, midY + gap);
        nvgLineTo(vg, left + head, midY + gap + head);
        nvgStroke(vg);
    }
};

/// Flat action row: label on the left, chevron on the right.
class ActionTile : public brls::Box {
public:
    ActionTile(const std::string& title, std::function<void()> callback,
               const std::string& detail = "")
        : callback(std::move(callback)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(detail.empty() ? 64 : 72);
        this->setPadding(0, 24, 0, 24);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setFocusable(true);

        brls::Box* texts = new brls::Box(brls::Axis::COLUMN);
        texts->setGrow(1);
        texts->setAlignItems(brls::AlignItems::FLEX_START);
        texts->setJustifyContent(brls::JustifyContent::CENTER);

        this->title = new brls::Label();
        this->title->setText(title);
        this->title->setFontSize(18);
        this->title->setTextColor(theme["cloud/text"]);
        this->title->setHeight(24);
        texts->addView(this->title);

        // Optional second line: says what the row actually contains, so a
        // bundled entry ("settings") does not need a separate screen to be
        // discovered.
        if (!detail.empty()) {
            brls::Label* hint = new brls::Label();
            hint->setText(detail);
            hint->setFontSize(13);
            hint->setTextColor(theme["cloud/text_secondary"]);
            hint->setHeight(18);
            hint->setMarginTop(2);
            texts->addView(hint);
        }

        this->addView(texts);

        this->chevron = new brls::Label();
        this->chevron->setText("›");
        this->chevron->setFontSize(22);
        this->chevron->setTextColor(theme["cloud/text_secondary"]);
        this->chevron->setHeight(24);
        this->chevron->setMarginLeft(16);
        this->addView(this->chevron);

        this->registerAction("cloud/profile/open"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->callback) this->callback();
                                 return true;
                             });
        // Controller actions and touch are dispatched separately, so the row
        // needs a tap recognizer before a finger tap can fire the same action.
        this->addGestureRecognizer(new brls::TapGestureRecognizer(this));
        this->refreshStyle();
    }

    void setTitle(const std::string& text) {
        if (!this->title) return;
        this->title->setText(text);
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

private:
    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    brls::Label* title = nullptr;
    brls::Label* chevron = nullptr;
    std::function<void()> callback;
};

ProfilePage::ProfilePage() {
    brls::Theme theme = brls::Application::getTheme();
    this->setAxis(brls::Axis::COLUMN);
    this->setPadding(24, 48, 24, 48);
    this->setBackgroundColor(theme["cloud/bg"]);
    this->build();
    this->driveGeneration = DriveManager::instance().generation();
    // Popping a login page back onto this tab does not fire willAppear, so the
    // card also follows the drive generation and reloads as soon as a login
    // flips the account state.
    this->driveSubscription = brls::Application::getRunLoopEvent()->subscribe(
        [this, alive = this->alive] {
            if (!*alive) return;
            auto& manager = DriveManager::instance();
            if (manager.generation() == this->driveGeneration) return;
            this->driveGeneration = manager.generation();
            this->reload();
        });
    this->refreshAccount();
}

ProfilePage::~ProfilePage() {
    *this->alive = false;
    brls::Application::getRunLoopEvent()->unsubscribe(this->driveSubscription);
}

void ProfilePage::build() {
    brls::Theme theme = brls::Application::getTheme();

    // --- Account card -------------------------------------------------------
    // The active drive is shown by the badge in the tab bar, so the card can
    // start right at the top of the page.
    brls::Box* card = new brls::Box(brls::Axis::COLUMN);
    card->setPadding(28, 30, 26, 30);
    card->setCornerRadius(24);
    card->setBackgroundColor(theme["cloud/surface"]);

    brls::Box* headerRow = new brls::Box(brls::Axis::ROW);
    headerRow->setAlignItems(brls::AlignItems::CENTER);

    brls::Box* avatar = new brls::Box(brls::Axis::COLUMN);
    avatar->setDimensions(76, 76);
    avatar->setCornerRadius(38);
    avatar->setAlignItems(brls::AlignItems::CENTER);
    avatar->setJustifyContent(brls::JustifyContent::CENTER);
    avatar->setBackgroundColor(theme["brls/accent"]);
    avatar->setMarginRight(24);

    this->avatarLabel = new brls::Label();
    this->avatarLabel->setFontSize(30);
    this->avatarLabel->setTextColor(nvgRGB(255, 255, 255));
    this->avatarLabel->setHeight(36);
    this->avatarLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    avatar->addView(this->avatarLabel);

    // Remote avatar drawn on top of the accent circle / initial fallback.
    this->avatarView = new AvatarView();
    this->avatarView->setPositionType(brls::PositionType::ABSOLUTE);
    this->avatarView->setPositionTop(0);
    this->avatarView->setPositionLeft(0);
    this->avatarView->setDimensions(76, 76);
    avatar->addView(this->avatarView);
    headerRow->addView(avatar);

    brls::Box* nameColumn = new brls::Box(brls::Axis::COLUMN);
    nameColumn->setGrow(1);

    this->nicknameLabel = new brls::Label();
    this->nicknameLabel->setFontSize(28);
    this->nicknameLabel->setTextColor(theme["cloud/text"]);
    this->nicknameLabel->setHeight(34);
    this->nicknameLabel->setSingleLine(true);
    nameColumn->addView(this->nicknameLabel);

    this->memberLabel = new brls::Label();
    this->memberLabel->setFontSize(14);
    this->memberLabel->setTextColor(theme["cloud/text_secondary"]);
    this->memberLabel->setHeight(18);
    this->memberLabel->setMarginTop(4);
    this->memberLabel->setSingleLine(true);
    nameColumn->addView(this->memberLabel);

    headerRow->addView(nameColumn);

    // Drive switcher: icon in the top-right corner of the account card.
    this->switchButton = new brls::Box(brls::Axis::ROW);
    this->switchButton->setAlignItems(brls::AlignItems::CENTER);
    this->switchButton->setJustifyContent(brls::JustifyContent::CENTER);
    this->switchButton->setDimensions(40, 40);
    this->switchButton->setMarginLeft(12);
    this->switchButton->setCornerRadius(20);
    this->switchButton->setHighlightCornerRadius(20);
    this->switchButton->setBackgroundColor(theme["cloud/surface_alt"]);
    this->switchButton->setFocusable(true);

    SwapArrowsView* arrows = new SwapArrowsView();
    arrows->setDimensions(22, 18);
    this->switchButton->addView(arrows);

    this->switchButton->registerAction(
        "cloud/profile/switch"_i18n, brls::BUTTON_A, [this](brls::View*) {
            this->openProviderMenu();
            return true;
        });
    this->switchButton->registerClickAction([this](brls::View*) {
        this->openProviderMenu();
        return true;
    });
    this->switchButton->addGestureRecognizer(
        new brls::TapGestureRecognizer(this->switchButton));
    headerRow->addView(this->switchButton);

    card->addView(headerRow);

    // Storage usage block, hidden while signed out or before capacity loads.
    this->capacityBox = new brls::Box(brls::Axis::COLUMN);
    this->capacityBox->setMarginTop(26);

    brls::Box* capacityRow = new brls::Box(brls::Axis::ROW);
    capacityRow->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* capacityTitle = new brls::Label();
    capacityTitle->setText("cloud/profile/capacity"_i18n);
    capacityTitle->setFontSize(14);
    capacityTitle->setTextColor(theme["cloud/text_secondary"]);
    capacityTitle->setHeight(18);
    capacityTitle->setGrow(1);
    capacityRow->addView(capacityTitle);

    this->capacityValue = new brls::Label();
    this->capacityValue->setFontSize(14);
    this->capacityValue->setTextColor(theme["cloud/text_secondary"]);
    this->capacityValue->setHeight(18);
    capacityRow->addView(this->capacityValue);
    this->capacityBox->addView(capacityRow);

    this->capacityBar = new StorageBar();
    this->capacityBar->setHeight(8);
    this->capacityBar->setMarginTop(12);
    this->capacityBar->setWidthPercentage(100);
    this->capacityBox->addView(this->capacityBar);

    card->addView(this->capacityBox);
    this->addView(card);

    // --- Actions ------------------------------------------------------------
    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setMarginTop(20);

    this->refreshTile =
        new ActionTile("cloud/profile/refresh"_i18n, [this] { this->refreshAccount(); });
    this->refreshTile->setWidth(0);
    this->refreshTile->setGrow(1);
    // The gap rides on the refresh tile instead of a spacer view: while signed
    // out the refresh tile is hidden, and a spacer would leave the login button
    // visibly inset from the right edge.
    this->refreshTile->setMarginRight(16);
    actions->addView(this->refreshTile);

    this->switchTile =
        new ActionTile("cloud/profile/switch_account"_i18n,
                       [this] { this->openAccountPicker(); });
    this->switchTile->setWidth(0);
    this->switchTile->setGrow(1);
    this->switchTile->setMarginRight(16);
    actions->addView(this->switchTile);

    this->accountTile =
        new ActionTile("cloud/profile/logout"_i18n, [this] {
            if (this->loggedIn)
                this->logout();
            else
                this->openLogin();
        });
    this->accountTile->setWidth(0);
    this->accountTile->setGrow(1);
    actions->addView(this->accountTile);

    this->addView(actions);

    // --- Settings -----------------------------------------------------------
    // Cache cleaning, update check and the home-menu shortcut moved into the
    // settings page, together with the playback options.
    brls::Box* settingsRow = new brls::Box(brls::Axis::ROW);
    settingsRow->setMarginTop(16);

    ActionTile* settingsTile = new ActionTile(
        "cloud/profile/settings"_i18n,
        [] { brls::Application::pushActivity(new SettingsPage()); },
        "cloud/profile/settings_detail"_i18n);
    settingsTile->setWidth(0);
    settingsTile->setGrow(1);
    settingsRow->addView(settingsTile);
    this->addView(settingsRow);

    // --- Info row -----------------------------------------------------------
    brls::Box* info = new brls::Box(brls::Axis::ROW);
    info->setMarginTop(16);

    ActionTile* featuresTile =
        new ActionTile("cloud/profile/features"_i18n, [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::Features));
        });
    featuresTile->setWidth(0);
    featuresTile->setGrow(1);
    info->addView(featuresTile);

    brls::Box* infoGap = new brls::Box();
    infoGap->setWidth(16);
    infoGap->setHeight(1);
    info->addView(infoGap);

    ActionTile* controlsTile =
        new ActionTile("cloud/profile/controls"_i18n, [] {
            brls::Application::pushActivity(
                new InfoPage(InfoPage::Section::Controls));
        });
    controlsTile->setWidth(0);
    controlsTile->setGrow(1);
    info->addView(controlsTile);

    brls::Box* infoGap2 = new brls::Box();
    infoGap2->setWidth(16);
    infoGap2->setHeight(1);
    info->addView(infoGap2);

    ActionTile* aboutTile = new ActionTile("cloud/profile/about"_i18n, [] {
        brls::Application::pushActivity(
            new InfoPage(InfoPage::Section::About));
    });
    aboutTile->setWidth(0);
    aboutTile->setGrow(1);
    info->addView(aboutTile);

    this->addView(info);

    // --- Footer -------------------------------------------------------------
    brls::Box* footerSpacer = new brls::Box();
    footerSpacer->setGrow(1);
    footerSpacer->setHeight(1);
    this->addView(footerSpacer);

    brls::Label* footer = new brls::Label();
    footer->setFontSize(13);
    footer->setTextColor(theme["cloud/text_secondary"]);
    footer->setHeight(18);
    footer->setText("cloud/profile/version"_i18n + " " NXKIT_APP_VERSION);
    this->addView(footer);
}

void ProfilePage::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    this->refreshAccount();
}

void ProfilePage::refreshAccount() {
    auto provider = DriveManager::instance().current();
    if (!provider) return;

    this->loggedIn = provider->isLoggedIn();
    this->applyAccount();

    if (!this->loggedIn) return;

    // Ignore taps while a request is already in flight.
    if (this->refreshing) return;
    this->refreshing = true;
    const uint64_t request = ++this->accountRequest;
    this->refreshTile->setTitle("cloud/profile/refreshing"_i18n);

    // A provider whose request never completes must not leave the card stuck on
    // "refreshing" forever: a stalled request has no reply to reset it.
    brls::delay(25000, [this, alive = this->alive, request] {
        if (!*alive || this->accountRequest != request) return;
        this->refreshing = false;
        this->refreshTile->setTitle("cloud/profile/refresh"_i18n);
    });

    provider->accountInfo(
        [this, alive = this->alive, request](const AccountInfo& info,
                                             const std::string& error) {
            brls::sync([this, alive, request, info, error] {
                if (!*alive || this->accountRequest != request) return;
                this->refreshing = false;
                this->refreshTile->setTitle("cloud/profile/refresh"_i18n);
                if (error.empty()) {
                    this->account = info;
                } else if (isAuthError(error)) {
                    // The saved cookie/token is no longer accepted: drop back
                    // to the signed-out card and point at the login action.
                    this->loggedIn = false;
                    this->account = AccountInfo();
                    brls::Application::notify(
                        "cloud/login/session_expired"_i18n);
                } else {
                    brls::Application::notify(error);
                }
                this->applyAccount();
            });
        });
}

void ProfilePage::applyAccount() {
    auto& manager = DriveManager::instance();
    auto provider = manager.current();
    if (!provider) return;

    brls::Theme theme = brls::Application::getTheme();

    bool multipleProviders = manager.providers().size() > 1;
    this->switchButton->setVisibility(multipleProviders
                                          ? brls::Visibility::VISIBLE
                                          : brls::Visibility::GONE);
    const bool isSmb = provider->kind() == "smb";

    if (!this->loggedIn) {
        this->avatarLabel->setText("?");
        this->loadAvatar(std::string());
        this->nicknameLabel->setText("cloud/profile/guest"_i18n);
        this->nicknameLabel->setTextColor(theme["cloud/text_secondary"]);
        // The saved account keeps the login button tied to a concrete entry,
        // which matters once a type holds several accounts.
        this->memberLabel->setText(brls::getStr("cloud/profile/current_account",
                                                this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
        this->capacityBox->setVisibility(brls::Visibility::GONE);
        this->refreshTile->setVisibility(brls::Visibility::GONE);
        this->accountTile->setTitle(provider->kind() == "smb"
                                        ? "cloud/smb/configure"_i18n
                                    : provider->kind() == "webdav"
                                        ? "cloud/webdav/configure"_i18n
                                    : provider->kind() == "jellyfin"
                                        ? "cloud/jellyfin/configure"_i18n
                                        : "cloud/profile/login"_i18n);
        return;
    }

    std::string nickname = this->account.nickname.empty()
                               ? "cloud/profile/unknown"_i18n
                               : this->account.nickname;
    this->avatarLabel->setText(firstCharacter(nickname));
    this->loadAvatar(this->account.avatarUrl);
    this->nicknameLabel->setText(nickname);
    this->nicknameLabel->setTextColor(theme["cloud/text"]);

    // Name the saved account after its nickname, so a switch list with several
    // accounts of one service stays readable. Only the default name is
    // replaced: a numbered or user named entry keeps what it has.
    if (!isSmb && !this->account.nickname.empty()) {
        const Connection saved =
            ConnectionStore::instance().find(provider->connectionId());
        if (saved.valid() && saved.name == provider->name())
            ConnectionStore::instance().rename(saved.id,
                                               this->account.nickname);
    }

    if (isSmb) {
        // Shares are accounts: the subtitle names the saved account the
        // sign-in / sign-out button acts on.
        this->memberLabel->setText(
            brls::getStr("cloud/profile/current_account", this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else if (!this->account.memberType.empty()) {
        this->memberLabel->setText(this->account.memberType);
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else if (this->accountLabel() != nickname) {
        // Several accounts of one service: name the active one, unless it is
        // already the nickname above.
        this->memberLabel->setText(
            brls::getStr("cloud/profile/current_account", this->accountLabel()));
        this->memberLabel->setVisibility(brls::Visibility::VISIBLE);
    } else {
        this->memberLabel->setVisibility(brls::Visibility::GONE);
    }

    if (this->account.totalCapacity > 0) {
        double used = (double)this->account.usedCapacity;
        double total = (double)this->account.totalCapacity;
        this->capacityValue->setText(formatBytes(this->account.usedCapacity) +
                                     " / " + formatBytes(this->account.totalCapacity));
        this->capacityBar->setProgress((float)(used / total));
        this->capacityBox->setVisibility(brls::Visibility::VISIBLE);
    } else {
        this->capacityBox->setVisibility(brls::Visibility::GONE);
    }

    // Refreshing only re-reads quota / profile data, which shares do not have.
    this->refreshTile->setVisibility(isSmb ? brls::Visibility::GONE
                                           : brls::Visibility::VISIBLE);
    this->accountTile->setTitle("cloud/profile/logout"_i18n);
}

std::string ProfilePage::accountLabel() const {
    auto provider = DriveManager::instance().current();
    if (!provider) return std::string();
    const Connection saved =
        ConnectionStore::instance().find(provider->connectionId());
    return saved.valid() ? saved.name : provider->name();
}

void ProfilePage::loadAvatar(const std::string& rawUrl) {
    std::string url = rawUrl;
    if (url.rfind("//", 0) == 0) url = "https:" + url;
    if (url == this->avatarUrl) return;
    this->avatarUrl = url;
    if (this->avatarView) this->avatarView->clear();
    if (url.empty()) return;

    cpr::async([this, alive = this->alive, url] {
        nxkit::HttpClient client;
        client.setTimeout(15000);
        nxkit::HttpResult result = client.get(url);
        brls::sync([this, alive, url, ok = result.ok,
                    body = result.body] {
            if (!*alive || url != this->avatarUrl) return;
            if (!ok || body.empty() || !this->avatarView) return;
            this->avatarView->setImageData(body);
        });
    });
}

void ProfilePage::openLogin() {
    brls::Application::pushActivity(new LoginPage());
}

void ProfilePage::logout() {
    auto provider = DriveManager::instance().current();
    if (!provider) return;

    // The SMB share / WebDAV / Jellyfin account has no QR step: signing out
    // means configuring the connection again, so it must not talk about
    // scanning a code.
    std::string confirm = provider->kind() == "smb"
                              ? "cloud/smb/logout_confirm"_i18n
                          : provider->kind() == "webdav"
                              ? "cloud/webdav/logout_confirm"_i18n
                          : provider->kind() == "jellyfin"
                              ? "cloud/jellyfin/logout_confirm"_i18n
                              : "cloud/profile/logout_confirm"_i18n;
    brls::Dialog* dialog = new brls::Dialog(confirm);
    dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
    dialog->addButton("cloud/profile/logout"_i18n, [this]() {
        auto current = DriveManager::instance().current();
        if (!current) return;
        current->logout();
        this->loggedIn = false;
        this->refreshing = false;
        this->account = AccountInfo();
        this->applyAccount();
        brls::Application::notify("cloud/profile/logged_out"_i18n);
    });
    dialog->setCancelable(true);
    dialog->open();
}

void showProviderPicker(std::function<void()> onChanged) {
    auto& manager = DriveManager::instance();
    if (manager.providers().size() <= 1) return;

    // One entry per drive type: saved SMB shares are accounts of "smb" and are
    // picked from the account list instead of cluttering this menu.
    static const char* kinds[] = {"quark", "aliyun",  "115",    "baidu", "189",
                                  "139",   "xunlei",  "ctfile", "smb",   "webdav",
                                  "jellyfin"};
    std::vector<std::string> names;
    std::vector<std::shared_ptr<DriveProvider>> targets;
    auto current = manager.current();
    int selected = 0;

    for (const char* kind : kinds) {
        auto provider = manager.findKind(kind);
        if (!provider && std::string(kind) != "smb") continue;
        // The SMB entry keeps its type name even when the share itself has a
        // custom connection name.
        names.push_back(std::string(kind) == "smb" ? "网络邻居(smb)"
                                                   : provider->name());
        targets.push_back(provider);
        if (current && current->kind() == kind)
            selected = (int)names.size() - 1;
    }

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/profile/provider"_i18n, names,
        [targets, onChanged](int choice) {
            if (choice < 0 || choice >= (int)targets.size()) return;
            auto target = targets[choice];
            if (!target) return;
            auto& mgr = DriveManager::instance();
            if (mgr.current() && mgr.current()->id() == target->id()) return;
            mgr.setCurrent(target->id());
            refreshProviderBadge();
            if (onChanged) onChanged();
        },
        selected,
        [targets](int choice) {
            // Pushing from the selection callback would replace the dropdown
            // activity instead of popping it, so the form opens here.
            if (choice < 0 || choice >= (int)targets.size()) return;
            if (targets[choice]) return;
            openSmbForm();
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void ProfilePage::openAccountPicker() {
    auto& manager = DriveManager::instance();
    auto current = manager.current();
    if (!current) return;

    const std::string kind = current->kind();
    const std::string currentId = current->connectionId();

    std::vector<std::string> names;
    // Connection id per row; the "add account" row below has none.
    std::vector<std::string> ids;
    int selected = 0;

    const std::string notLoggedIn = "cloud/profile/not_logged_in"_i18n;
    for (const auto& connection : ConnectionStore::instance().byProvider(kind)) {
        auto provider = manager.find(kind + ":" + connection.id);
        // The sign-in state is part of the row, so switching to a signed-out
        // account is not a surprise.
        const bool signedIn = provider && provider->isLoggedIn();

        std::string label = connection.name;
        if (kind == "smb") {
            // A browse connection stores no share: label it with the server
            // instead of the share name it was created from.
            const SmbConfig saved =
                ConnectionStore::instance().smbConfig(connection.id);
            if (saved.share.empty() && !saved.server.empty())
                label = saved.server;
        } else if (connection.id == currentId && this->loggedIn &&
                   !this->account.nickname.empty()) {
            label = this->account.nickname;
        }
        if (!signedIn) label += notLoggedIn;

        names.push_back(label);
        ids.push_back(connection.id);
        if (connection.id == currentId) selected = (int)names.size() - 1;
    }
    names.push_back("cloud/profile/add_account"_i18n);

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/profile/switch_account"_i18n, names,
        [ids, kind](int choice) {
            if (choice < 0 || choice >= (int)ids.size()) return;
            auto& mgr = DriveManager::instance();
            const std::string target = kind + ":" + ids[choice];
            if (mgr.current() && mgr.current()->id() == target) return;
            mgr.setCurrent(target);
            refreshProviderBadge();
        },
        selected,
        [this, alive = this->alive, current, ids, kind](int choice) {
            if (!*alive) return;
            if (choice != (int)ids.size()) return;
            // A share brings its own form; the other drives get a fresh account
            // so signing in never overwrites the one already saved.
            if (kind == "smb") {
                openSmbForm();
                return;
            }
            auto& mgr = DriveManager::instance();
            const std::string previousId =
                current ? current->id() : std::string();
            const Connection created = ConnectionStore::instance().add(
                kind, current ? current->name() : kind);
            mgr.reloadConnections();
            mgr.setCurrent(kind + ":" + created.id);
            refreshProviderBadge();
            brls::Application::pushActivity(new LoginPage(true, previousId));
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void ProfilePage::openProviderMenu() {
    showProviderPicker([this, alive = this->alive] {
        if (!*alive) return;
        this->account = AccountInfo();
        this->refreshAccount();
    });
}

void ProfilePage::reload() {
    this->account = AccountInfo();
    this->refreshing = false;
    this->refreshAccount();
}

}  // namespace cloud
