//
// cloud: QR code login page.
//

#pragma once

#include <borealis.hpp>

#include <memory>
#include <string>

namespace nxkit {
class QRLoginView;
}

namespace cloud {

class LoginPage : public brls::Activity {
public:
    /// `newAccount` marks a connection that was created for "add account":
    /// backing out without signing in removes it again, so the account list
    /// does not collect empty entries. `fallbackId` is the drive to go back to
    /// in that case; it is ignored for an existing account.
    explicit LoginPage(bool newAccount = false,
                       const std::string& fallbackId = std::string());
    ~LoginPage() override;

    brls::View* createContentView() override;

    /// Called by the polling task, public for that reason only.
    void checkQr();

private:
    void requestQr();
    void loadQrImage(const std::string& url, const std::string& appName);
    void startPolling();
    void stopPolling();

    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    nxkit::QRLoginView* qrView = nullptr;
    brls::RepeatingTask* pollTask = nullptr;
    std::string qrTokenValue;
    bool finished = false;

    bool newAccount = false;
    std::string fallbackId;
    /// Drive type / connection this page signs in, captured when the content
    /// view is built: the destructor needs them to drop an abandoned account.
    std::string kind;
    std::string connectionId;
};

}  // namespace cloud
