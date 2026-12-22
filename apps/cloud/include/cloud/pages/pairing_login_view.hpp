//
// cloud: 手机网页配对登录页（城通网盘）。
//

#pragma once

#include <memory>
#include <string>

#include <borealis.hpp>

namespace nxkit {
class QRLoginView;
}

namespace cloud {

/// 城通既没有扫码，也没有能在主机上填的登录表单：主机在局域网里起一个小
/// 网页，手机扫码或输入地址打开，用手机号 + 短信验证码登录，主机在后台
/// 换成 session 并结束等待。
class PairingLoginView : public brls::Box {
public:
    PairingLoginView();
    ~PairingLoginView() override;

    void willAppear(bool resetState = false) override;

private:
    void startPairing();
    void setStatus(const std::string& text, bool error);

    nxkit::QRLoginView* qrView = nullptr;
    brls::Label* urlLabel = nullptr;
    brls::Label* status = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

}  // namespace cloud
