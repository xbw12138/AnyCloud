//
// cloud: 手机网页配对登录页（城通网盘）。
//

#include "cloud/pages/pairing_login_view.hpp"

#include "cloud/drive/drive_manager.hpp"
#include "cloud/util/error_log.hpp"
#include "nxkit/ui/qr_login_view.hpp"

using namespace brls::literals;

namespace cloud {

PairingLoginView::PairingLoginView() {
    brls::Theme theme = brls::Application::getTheme();

    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/pairing/title"_i18n);
    title->setFontSize(28);
    title->setMarginBottom(16);
    this->addView(title);

    this->qrView = new nxkit::QRLoginView();
    // 这里的二维码只是把地址编进去，不需要刷新按钮。
    this->qrView->setRefreshVisible(false);
    this->qrView->setFocusable(true);
    this->qrView->showLoading("cloud/pairing/starting"_i18n);
    this->addView(this->qrView);

    this->urlLabel = new brls::Label();
    this->urlLabel->setFontSize(24);
    this->urlLabel->setMarginTop(14);
    this->urlLabel->setTextColor(theme["cloud/text"]);
    this->urlLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->urlLabel->setText("");
    this->addView(this->urlLabel);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/pairing/hint"_i18n);
    hint->setFontSize(15);
    hint->setMarginTop(10);
    hint->setWidth(760);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->addView(hint);

    this->status = new brls::Label();
    this->status->setFontSize(16);
    this->status->setMarginTop(16);
    this->status->setWidth(760);
    this->status->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    this->status->setTextColor(theme["cloud/text_secondary"]);
    this->status->setText("");
    this->addView(this->status);

    this->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    this->startPairing();
}

PairingLoginView::~PairingLoginView() {
    *this->alive = false;
    auto provider = DriveManager::instance().current();
    if (provider) provider->stopPairing();
}

void PairingLoginView::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    if (this->qrView) brls::Application::giveFocus(this->qrView);
}

void PairingLoginView::setStatus(const std::string& text, bool error) {
    if (!this->status) return;
    brls::Theme theme = brls::Application::getTheme();
    // 错误文案可能本身就是 i18n 键；能解析出来就用解析后的中文。
    std::string shown = text;
    if (!text.empty() && text.rfind("cloud/", 0) == 0) shown = brls::getStr(text);
    this->status->setText(shown);
    this->status->setTextColor(error ? nvgRGB(226, 86, 86)
                                     : theme["cloud/text_secondary"]);
}

void PairingLoginView::startPairing() {
    auto provider = DriveManager::instance().current();
    if (!provider) {
        this->setStatus("cloud/pairing/failed"_i18n, true);
        return;
    }

    this->setStatus("cloud/pairing/waiting"_i18n, false);
    provider->startPairing([this, alive = this->alive, provider](
                               const std::string& error) {
        brls::sync([this, alive, provider, error] {
            if (!*alive) return;
            if (!error.empty()) {
                ErrorLog::instance().write("pairing: 配对失败 " + error);
                this->setStatus(error, true);
                return;
            }
            ErrorLog::instance().write("pairing: 配对成功 provider=" +
                                       provider->id());
            DriveManager::instance().setCurrent(provider->id());
            brls::Application::notify("cloud/pairing/success"_i18n);
            brls::Application::popActivity();
        });
    });

    const std::string url = provider->pairingUrl();
    if (url.empty()) {
        // 具体原因由 startPairing() 的错误回调补上（网络 / 端口 / 线程）。
        this->setStatus("cloud/pairing/failed"_i18n, true);
        return;
    }
    this->qrView->setQrContent(url);
    this->qrView->setStatus("cloud/pairing/scan"_i18n);
    this->urlLabel->setText(url);
    this->setStatus("cloud/pairing/waiting"_i18n, false);
}

}  // namespace cloud
