//
// cloud: Jellyfin / Emby address form shown instead of the QR code login page.
//

#include "cloud/pages/jellyfin_login_view.hpp"

#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/drive_provider.hpp"
#include "cloud/util/error_log.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trimmed(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() && isSpace(text[begin])) begin++;
    size_t end = text.size();
    while (end > begin && isSpace(text[end - 1])) end--;
    return text.substr(begin, end - begin);
}

/// One editable form row: title on the left, current value on the right.
class FieldRow : public brls::Box {
public:
    FieldRow(const std::string& title, brls::Label* value,
             std::function<void()> onEdit)
        : onEdit(std::move(onEdit)) {
        brls::Theme theme = brls::Application::getTheme();

        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(64);
        this->setPadding(0, 22, 0, 22);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(0);
        this->setMarginBottom(12);
        this->setFocusable(true);

        brls::Label* name = new brls::Label();
        name->setText(title);
        name->setFontSize(18);
        name->setWidth(180);
        name->setTextColor(theme["cloud/text_secondary"]);
        this->addView(name);
        this->addView(value);

        this->registerAction("cloud/jellyfin/edit"_i18n, brls::BUTTON_A,
                             [this](brls::View*) {
                                 if (this->onEdit) this->onEdit();
                                 return true;
                             });
        this->refreshStyle();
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
        const bool focused = this->isFocused();
        this->setBackgroundColor(focused ? theme["cloud/surface_alt"]
                                         : theme["cloud/surface"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    std::function<void()> onEdit;
};

}  // namespace

JellyfinLoginView::JellyfinLoginView() {
    brls::Theme theme = brls::Application::getTheme();

    this->setAxis(brls::Axis::COLUMN);
    this->setWidth(820);
    this->setAlignItems(brls::AlignItems::STRETCH);

    brls::Label* title = new brls::Label();
    title->setText("cloud/jellyfin/title"_i18n);
    title->setFontSize(28);
    title->setMarginBottom(20);
    title->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->addView(title);

    // Reuse the stored account when the form is opened again. The active
    // connection is the one the form edits, so it wins over the first one.
    auto provider = std::dynamic_pointer_cast<JellyfinDrive>(
        DriveManager::instance().current());
    if (!provider)
        provider = std::dynamic_pointer_cast<JellyfinDrive>(
            DriveManager::instance().find("jellyfin"));
    if (provider) this->form = provider->config();

    this->addField(Url, "cloud/jellyfin/url"_i18n,
                   "cloud/jellyfin/url_value"_i18n);
    this->addField(User, "cloud/jellyfin/user"_i18n,
                   "cloud/jellyfin/user_value"_i18n);
    this->addField(Password, "cloud/jellyfin/password"_i18n,
                   "cloud/jellyfin/password_value"_i18n);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/jellyfin/hint"_i18n);
    hint->setFontSize(14);
    hint->setMarginTop(4);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->addView(hint);

    this->connectButton = new brls::Button();
    this->connectButton->setText("cloud/jellyfin/connect"_i18n);
    this->connectButton->setMarginTop(16);
    this->connectButton->setStyle(&brls::BUTTONSTYLE_PRIMARY);
    this->connectButton->registerClickAction([this](brls::View*) {
        this->connect();
        return true;
    });
    this->addView(this->connectButton);

    this->status = new brls::Label();
    this->status->setFontSize(15);
    this->status->setMarginTop(14);
    this->status->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->status->setVisibility(brls::Visibility::GONE);
    this->addView(this->status);

    // X connects from anywhere in the form, matching the hint.
    this->registerAction("cloud/jellyfin/connect"_i18n, brls::BUTTON_X,
                         [this](brls::View*) {
                             this->connect();
                             return true;
                         });
    this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    this->refreshValues();
}

void JellyfinLoginView::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    if (this->firstRow) brls::Application::giveFocus(this->firstRow);
}

JellyfinLoginView::~JellyfinLoginView() { *this->alive = false; }

void JellyfinLoginView::addField(Field field, const std::string& title,
                                 const std::string& placeholder) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Label* value = new brls::Label();
    value->setFontSize(18);
    value->setGrow(1);
    value->setHeight(24);
    value->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    value->setTextColor(theme["cloud/text"]);
    value->setText(placeholder);
    this->values[field] = value;

    this->addView(new FieldRow(title, value, [this, field] {
        this->edit(field);
    }));

    if (!this->firstRow) this->firstRow = this->getChildren().back();
}

void JellyfinLoginView::refreshValues() {
    brls::Theme theme = brls::Application::getTheme();
    auto show = [&](Field field, const std::string& text,
                    const std::string& placeholder) {
        brls::Label* label = this->values[field];
        if (!label) return;
        label->setText(text.empty() ? placeholder : text);
        label->setTextColor(text.empty() ? theme["cloud/text_secondary"]
                                         : theme["cloud/text"]);
    };

    show(Url, this->form.url, "cloud/jellyfin/url_value"_i18n);
    show(User, this->form.user, "cloud/jellyfin/user_value"_i18n);
    show(Password, this->form.password.empty() ? "" : "••••••",
         "cloud/jellyfin/password_value"_i18n);
}

void JellyfinLoginView::edit(Field field) {
    std::string title;
    std::string subheader;
    std::string initial;
    int maxLength = 128;

    switch (field) {
        case Url:
            title = "cloud/jellyfin/url"_i18n;
            subheader = "cloud/jellyfin/url_value"_i18n;
            // The keyboard is narrow; "http://host:8096" plus a path is long.
            maxLength = 200;
            initial = this->form.url;
            break;
        case User:
            title = "cloud/jellyfin/user"_i18n;
            subheader = "cloud/jellyfin/user_value"_i18n;
            initial = this->form.user;
            break;
        case Password:
            title = "cloud/jellyfin/password"_i18n;
            // Hand the stored password back so it never has to be retyped.
            initial = this->form.password;
            break;
        default:
            return;
    }

    brls::Application::getImeManager()->openForText(
        [this, field](std::string text) {
            const std::string value = trimmed(text);
            switch (field) {
                case Url:
                    this->form.url = value;
                    break;
                case User:
                    this->form.user = value;
                    break;
                case Password:
                    // An empty reply is a cancelled keyboard, keep the old one.
                    if (!value.empty()) this->form.password = text;
                    break;
                default:
                    break;
            }
            this->refreshValues();
        },
        title, subheader, maxLength, initial);
}

void JellyfinLoginView::setStatus(const std::string& text, bool error) {
    if (!this->status) return;
    this->status->setText(text);
    this->status->setTextColor(error ? nvgRGB(226, 86, 86)
                                     : brls::Application::getTheme()
                                           ["cloud/text_secondary"]);
    this->status->setVisibility(text.empty() ? brls::Visibility::GONE
                                             : brls::Visibility::VISIBLE);
}

void JellyfinLoginView::connect() {
    if (this->busy) return;

    JellyfinConfig config = this->form;
    config.url = jellyfinNormalizeUrl(config.url);
    config.user = trimmed(config.user);
    if (config.url.empty() || config.user.empty()) {
        this->setStatus("cloud/jellyfin/required"_i18n, true);
        return;
    }

    auto provider = std::dynamic_pointer_cast<JellyfinDrive>(
        DriveManager::instance().current());
    if (!provider)
        provider = std::dynamic_pointer_cast<JellyfinDrive>(
            DriveManager::instance().find("jellyfin"));
    if (!provider) {
        this->setStatus("cloud/jellyfin/failed"_i18n, true);
        return;
    }

    this->busy = true;
    this->setStatus("cloud/jellyfin/connecting"_i18n, false);
    if (this->connectButton)
        this->connectButton->setState(brls::ButtonState::DISABLED);

    provider->login(
        config,
        [this, alive = this->alive, provider](bool ok,
                                              const JellyfinConfig& result,
                                              const std::string& error) {
            brls::sync([this, alive, provider, ok, result, error] {
                if (!*alive) return;
                this->busy = false;
                if (this->connectButton)
                    this->connectButton->setState(brls::ButtonState::ENABLED);
                if (!ok) {
                    // Log the reason only: the message may carry the address.
                    ErrorLog::instance().write("jellyfin: 登录失败 " + error);
                    if (isAuthError(error) || error.find("401") != std::string::npos)
                        this->setStatus("cloud/jellyfin/auth_failed"_i18n, true);
                    else
                        this->setStatus(error.empty()
                                            ? std::string(
                                                  "cloud/jellyfin/failed"_i18n)
                                            : error,
                                        true);
                    return;
                }
                ErrorLog::instance().write("jellyfin: 登录成功");
                provider->applyConfig(result);
                // Pages built while the drive was signed out reload when the
                // manager generation changes.
                DriveManager::instance().setCurrent(provider->id());
                brls::Application::notify("cloud/jellyfin/success"_i18n);
                brls::Application::popActivity();
            });
        });
}

}  // namespace cloud
