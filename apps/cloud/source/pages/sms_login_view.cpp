//
// cloud: 手机号 + 短信验证码登录表单（移动云盘 / 迅雷）。
//

#include "cloud/pages/sms_login_view.hpp"

#include "cloud/drive/drive_manager.hpp"
#include "cloud/util/error_log.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

std::string trimmed(const std::string& text) {
    size_t begin = 0;
    while (begin < text.size() &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
            text[begin] == '\n'))
        begin++;
    size_t end = text.size();
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' ||
            text[end - 1] == '\r' || text[end - 1] == '\n'))
        end--;
    return text.substr(begin, end - begin);
}

/// 一行表单：左边标题，右边当前值，A 进入键盘。
class SmsFieldRow : public brls::Box {
public:
    SmsFieldRow(const std::string& title, brls::Label* value,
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

        this->registerAction("cloud/sms/edit"_i18n, brls::BUTTON_A,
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

SmsLoginView::SmsLoginView() {
    brls::Theme theme = brls::Application::getTheme();

    this->setAxis(brls::Axis::COLUMN);
    this->setWidth(820);
    this->setAlignItems(brls::AlignItems::STRETCH);

    brls::Label* title = new brls::Label();
    title->setText("cloud/sms/title"_i18n);
    title->setFontSize(28);
    title->setMarginBottom(20);
    title->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->addView(title);

    this->addField(Phone, "cloud/sms/phone"_i18n, "cloud/sms/phone_value"_i18n);
    this->addField(Code, "cloud/sms/code"_i18n, "cloud/sms/code_value"_i18n);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/sms/hint"_i18n);
    hint->setFontSize(14);
    hint->setMarginTop(4);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->addView(hint);

    this->sendButton = new brls::Button();
    this->sendButton->setText("cloud/sms/send"_i18n);
    this->sendButton->setMarginTop(16);
    this->sendButton->setStyle(&brls::BUTTONSTYLE_PRIMARY);
    this->sendButton->registerClickAction([this](brls::View*) {
        this->sendCode();
        return true;
    });
    this->addView(this->sendButton);

    this->loginButton = new brls::Button();
    this->loginButton->setText("cloud/sms/login"_i18n);
    this->loginButton->setMarginTop(12);
    this->loginButton->setStyle(&brls::BUTTONSTYLE_PRIMARY);
    this->loginButton->registerClickAction([this](brls::View*) {
        this->login();
        return true;
    });
    this->addView(this->loginButton);

    this->status = new brls::Label();
    this->status->setFontSize(15);
    this->status->setMarginTop(14);
    this->status->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->status->setVisibility(brls::Visibility::GONE);
    this->addView(this->status);

    this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    this->refreshValues();
}

void SmsLoginView::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    if (this->firstRow) brls::Application::giveFocus(this->firstRow);
}

SmsLoginView::~SmsLoginView() { *this->alive = false; }

void SmsLoginView::addField(Field field, const std::string& title,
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

    this->addView(new SmsFieldRow(title, value, [this, field] {
        this->edit(field);
    }));

    if (!this->firstRow) this->firstRow = this->getChildren().back();
}

void SmsLoginView::refreshValues() {
    brls::Theme theme = brls::Application::getTheme();
    auto show = [&](Field field, const std::string& text,
                    const std::string& placeholder) {
        brls::Label* label = this->values[field];
        if (!label) return;
        label->setText(text.empty() ? placeholder : text);
        label->setTextColor(text.empty() ? theme["cloud/text_secondary"]
                                         : theme["cloud/text"]);
    };

    show(Phone, this->phone, "cloud/sms/phone_value"_i18n);
    show(Code, this->code.empty() ? "" : "••••••",
         "cloud/sms/code_value"_i18n);
}

void SmsLoginView::edit(Field field) {
    std::string title;
    std::string subheader;
    int maxLength = 16;

    if (field == Phone) {
        title = "cloud/sms/phone"_i18n;
        subheader = "cloud/sms/phone_value"_i18n;
    } else {
        title = "cloud/sms/code"_i18n;
        subheader = "cloud/sms/code_value"_i18n;
        maxLength = 8;
    }

    brls::Application::getImeManager()->openForText(
        [this, field](std::string text) {
            const std::string value = trimmed(text);
            if (field == Phone)
                this->phone = value;
            else
                this->code = value;
            this->refreshValues();
        },
        title, subheader, maxLength, field == Phone ? this->phone : this->code);
}

void SmsLoginView::setStatus(const std::string& text, bool error) {
    if (!this->status) return;
    brls::Theme theme = brls::Application::getTheme();
    // 错误文案可能本身就是 i18n 键；能解析出来就用解析后的中文。
    std::string shown = text;
    if (!text.empty() && text.rfind("cloud/", 0) == 0) shown = brls::getStr(text);
    this->status->setText(shown);
    this->status->setTextColor(error ? nvgRGB(226, 86, 86)
                                     : theme["cloud/text_secondary"]);
    this->status->setVisibility(text.empty() ? brls::Visibility::GONE
                                             : brls::Visibility::VISIBLE);
}

void SmsLoginView::setBusy(bool value) {
    this->busy = value;
    const brls::ButtonState state =
        value ? brls::ButtonState::DISABLED : brls::ButtonState::ENABLED;
    if (this->sendButton) this->sendButton->setState(state);
    if (this->loginButton) this->loginButton->setState(state);
}

void SmsLoginView::sendCode() {
    if (this->busy) return;
    auto provider = DriveManager::instance().current();
    if (!provider) return;
    if (this->phone.size() < 11) {
        this->setStatus("cloud/sms/phone_required"_i18n, true);
        return;
    }

    this->setBusy(true);
    this->setStatus("cloud/sms/sending"_i18n, false);
    provider->sendSmsCode(
        this->phone, [this, alive = this->alive](const std::string& error) {
            brls::sync([this, alive, error] {
                if (!*alive) return;
                this->setBusy(false);
                if (!error.empty()) {
                    ErrorLog::instance().write("sms: 发送验证码失败 " + error);
                    this->setStatus(error, true);
                    return;
                }
                this->setStatus("cloud/sms/sent"_i18n, false);
            });
        });
}

void SmsLoginView::login() {
    if (this->busy) return;
    auto provider = DriveManager::instance().current();
    if (!provider) return;
    if (this->phone.size() < 11 || this->code.empty()) {
        this->setStatus("cloud/sms/required"_i18n, true);
        return;
    }

    this->setBusy(true);
    this->setStatus("cloud/sms/logging"_i18n, false);
    provider->loginWithSmsCode(
        this->phone, this->code,
        [this, alive = this->alive, provider](const std::string& error) {
            brls::sync([this, alive, provider, error] {
                if (!*alive) return;
                this->setBusy(false);
                if (!error.empty()) {
                    ErrorLog::instance().write("sms: 登录失败 " + error);
                    this->setStatus(error, true);
                    return;
                }
                ErrorLog::instance().write("sms: 登录成功 provider=" +
                                           provider->id());
                DriveManager::instance().setCurrent(provider->id());
                brls::Application::notify("cloud/sms/success"_i18n);
                brls::Application::popActivity();
            });
        });
}

}  // namespace cloud
