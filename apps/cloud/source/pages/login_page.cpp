//
// cloud: QR code login page.
//

#include "cloud/pages/login_page.hpp"

#include <borealis/core/task.hpp>
#include <cpr/async.h>

#include <cstdio>

#include "cloud/drive/connection_store.hpp"
#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/smb_drive.hpp"
#include "cloud/pages/smb_login_view.hpp"
#include "cloud/pages/sms_login_view.hpp"
#include "cloud/pages/webdav_login_view.hpp"
#include "cloud/pages/jellyfin_login_view.hpp"
#include "cloud/pages/pairing_login_view.hpp"
#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/error_log.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/ui/qr_login_view.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

const int kPollPeriodMs = 1500;

/// Mobile app the QR code has to be scanned with. The provider display names
/// carry "网盘", while the apps are simply 夸克 / 百度网盘 / 阿里云盘 / 115.
std::string qrAppName(const std::shared_ptr<DriveProvider>& provider) {
    if (!provider) return std::string();
    const std::string kind = provider->kind();
    if (kind == "quark") return "夸克";
    if (kind == "115") return "115";
    return provider->name();
}

// Temporary on-device diagnostics, same file the QR view logs to.
void logDebug(const char* line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line);
    fclose(file);
}

class QrPollTask : public brls::RepeatingTask {
public:
    explicit QrPollTask(LoginPage* page)
        : brls::RepeatingTask(kPollPeriodMs), page(page) {}

    void run() override { this->page->checkQr(); }

private:
    LoginPage* page;
};

}  // namespace

LoginPage::LoginPage(bool newAccount, const std::string& fallbackId)
    : newAccount(newAccount), fallbackId(fallbackId) {}

brls::View* LoginPage::createContentView() {
    // SMB / WebDAV / 飞牛 / Jellyfin have no QR code: their forms play the role
    // of the scan step.
    auto provider = DriveManager::instance().current();
    if (provider) {
        this->kind = provider->kind();
        this->connectionId = provider->connectionId();
    }
    // 飞牛私有云的文件浏览就是 WebDAV，表单也复用，只有标题与提示不同。
    const bool webDavFamily = provider &&
                              (provider->kind() == "webdav" ||
                               provider->kind() == "fnos");
    if (provider && (provider->kind() == "smb" || webDavFamily ||
                     provider->kind() == "jellyfin")) {
        brls::Box* page = new brls::Box(brls::Axis::COLUMN);
        page->setGrow(1);
        page->setAlignItems(brls::AlignItems::CENTER);
        page->setJustifyContent(brls::JustifyContent::CENTER);
        if (provider->kind() == "fnos") {
            page->addView(new WebDavLoginView(
                "cloud/fnos/title"_i18n, "cloud/fnos/hint"_i18n,
                "cloud/fnos/connect"_i18n, "cloud/fnos/user_value"_i18n));
        } else if (provider->kind() == "webdav") {
            page->addView(new WebDavLoginView());
        } else if (provider->kind() == "jellyfin") {
            page->addView(new JellyfinLoginView());
        } else {
            // Edit the share the user is currently on.
            std::string connectionId;
            if (auto smb = std::dynamic_pointer_cast<SmbDrive>(provider))
                connectionId = smb->connectionId();
            page->addView(new SmbLoginView(connectionId));
        }
        attachNowPlayingOverlay(page);
        return page;
    }

    // 没有扫码入口的网盘（移动云盘 / 迅雷）用手机号 + 验证码表单。
    if (provider && provider->supportsSmsLogin()) {
        brls::Box* page = new brls::Box(brls::Axis::COLUMN);
        page->setGrow(1);
        page->setAlignItems(brls::AlignItems::CENTER);
        page->setJustifyContent(brls::JustifyContent::CENTER);
        page->addView(new SmsLoginView());
        attachNowPlayingOverlay(page);
        return page;
    }

    // 城通网盘连表单里的登录接口都要求浏览器算出来的校验值，只能在手机上
    // 开一个配对网页登录，凭据由主机自己换回来。
    if (provider && provider->supportsPairing()) {
        brls::Box* page = new brls::Box(brls::Axis::COLUMN);
        page->setGrow(1);
        page->addView(new PairingLoginView());
        attachNowPlayingOverlay(page);
        return page;
    }

    brls::Box* box = new brls::Box(brls::Axis::COLUMN);
    box->setGrow(1);
    box->setAlignItems(brls::AlignItems::CENTER);
    box->setJustifyContent(brls::JustifyContent::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/login/title"_i18n);
    title->setFontSize(28);
    title->setMarginBottom(24);
    box->addView(title);

    this->qrView = new nxkit::QRLoginView();
    // The scan view is the only thing on the page, and the refresh button is
    // hidden while a fresh code is on screen; without a focusable view here the
    // focus stays on the page underneath.
    this->qrView->setFocusable(true);
    this->qrView->setOnRefresh([this] { this->requestQr(); });
    box->addView(this->qrView);

    // Borealis does not pop activities on B by itself.
    box->registerAction("hints/back"_i18n, brls::BUTTON_B,
                        [](brls::View*) {
                            brls::Application::popActivity();
                            return true;
                        });

    this->requestQr();
    // pushActivity() only focuses the content view itself, not a focusable
    // child, so move the focus into the page once it is laid out.
    brls::sync([view = this->qrView] { brls::Application::giveFocus(view); });
    attachNowPlayingOverlay(box);
    return box;
}

LoginPage::~LoginPage() {
    *this->alive = false;
    this->stopPolling();

    // An account created for "add account" only stays when the sign-in went
    // through; backing out of the form leaves no empty entry behind.
    if (!this->newAccount) return;
    auto& manager = DriveManager::instance();
    auto provider = manager.current();
    if (!provider || provider->kind() != this->kind ||
        provider->connectionId() != this->connectionId)
        return;
    if (provider->isLoggedIn()) return;

    ConnectionStore::instance().remove(this->connectionId);
    manager.reloadConnections();
    if (!this->fallbackId.empty()) manager.setCurrent(this->fallbackId);
}

void LoginPage::requestQr() {
    this->finished = false;
    this->stopPolling();
    this->qrView->setRefreshVisible(false);
    this->qrView->showLoading("cloud/login/requesting"_i18n);

    auto provider = DriveManager::instance().current();
    const std::string appName = qrAppName(provider);
    provider->qrToken([this, alive = this->alive, provider, appName](
                          const std::string& content, const std::string& token,
                          const std::string& error) {
        brls::sync([this, alive, provider, appName, content, token, error] {
            if (!*alive) return;
            if (!error.empty() || content.empty()) {
                ErrorLog::instance().write(
                    "login: 二维码请求失败 provider=" + provider->id());
                this->qrView->setStatus(error.empty() ? "cloud/login/failed"_i18n : error);
                this->qrView->setRefreshVisible(true);
                return;
            }
            this->qrTokenValue = token;
            if (provider->qrContentIsImage()) {
                this->loadQrImage(content, appName);
            } else {
                this->qrView->setQrContent(content);
                this->qrView->setStatus(brls::getStr(
                    "cloud/login/scan_app", appName));
            }
            this->startPolling();
        });
    });
}

void LoginPage::loadQrImage(const std::string& url,
                            const std::string& appName) {
    cpr::async([this, alive = this->alive, url, appName] {
        nxkit::HttpClient client;
        client.setTimeout(15000);
        nxkit::HttpResult result = client.get(url);
        brls::sync([this, alive, appName, body = result.body,
                    ok = result.ok] {
            if (!*alive) return;
            if (!ok || body.empty()) {
                this->qrView->setStatus("cloud/login/failed"_i18n);
                this->qrView->setRefreshVisible(true);
                return;
            }
            this->qrView->setQrImage(body);
            this->qrView->setStatus(
                brls::getStr("cloud/login/scan_app", appName));
        });
    });
}

void LoginPage::startPolling() {
    this->stopPolling();
    this->pollTask = new QrPollTask(this);
    this->pollTask->start();
}

void LoginPage::stopPolling() {
    if (!this->pollTask) return;
    this->pollTask->stop();
    delete this->pollTask;
    this->pollTask = nullptr;
}

void LoginPage::checkQr() {
    if (this->finished || this->qrTokenValue.empty()) return;

    auto provider = DriveManager::instance().current();
    const std::string appName = qrAppName(provider);
    provider->qrPoll(
        this->qrTokenValue,
        [this, alive = this->alive, appName](QrStatus status,
                                             const std::string& error) {
            brls::sync([this, alive, appName, status, error] {
                if (!*alive) return;
                {
                    char line[160];
                    snprintf(line, sizeof(line), "qr: poll status=%d err=%s",
                             (int)status, error.c_str());
                    logDebug(line);
                }
                // Transient network errors are retried on the next tick.
                if (!error.empty()) return;

                switch (status) {
                    case QrStatus::Waiting:
                        this->qrView->setStatus("cloud/login/waiting"_i18n);
                        break;
                    case QrStatus::Scanned:
                        this->qrView->setStatus(brls::getStr(
                            "cloud/login/scanned_app", appName));
                        break;
                    case QrStatus::Expired:
                        this->stopPolling();
                        this->qrView->setStatus("cloud/login/expired"_i18n);
                        this->qrView->setRefreshVisible(true);
                        break;
                    case QrStatus::Success:
                        logDebug("qr: success");
                        {
                            auto active = DriveManager::instance().current();
                            ErrorLog::instance().write(
                                "login: 成功 provider=" +
                                (active ? active->id()
                                        : std::string("none")));
                        }
                        this->finished = true;
                        this->stopPolling();
                        this->qrTokenValue.clear();
                        brls::Application::notify("cloud/login/success"_i18n);
                        logDebug("qr: popping");
                        brls::Application::popActivity();
                        break;
                }
            });
        });
}

}  // namespace cloud
