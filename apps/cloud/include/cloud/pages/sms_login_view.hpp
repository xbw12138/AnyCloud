//
// cloud: 手机号 + 短信验证码登录表单（移动云盘 / 迅雷）。
//

#pragma once

#include <memory>
#include <string>

#include <borealis.hpp>

namespace cloud {

/// 没有扫码入口的网盘用这张表单代替二维码：先发验证码，再拿验证码换凭证。
class SmsLoginView : public brls::Box {
public:
    SmsLoginView();
    ~SmsLoginView() override;

    void willAppear(bool resetState = false) override;

private:
    enum Field { Phone = 0, Code, FieldCount };

    void addField(Field field, const std::string& title,
                  const std::string& placeholder);
    void edit(Field field);
    void refreshValues();
    void sendCode();
    void login();
    void setStatus(const std::string& text, bool error);
    void setBusy(bool value);

    brls::Label* values[FieldCount] = {nullptr};
    brls::View* firstRow = nullptr;
    brls::Label* status = nullptr;
    brls::Button* sendButton = nullptr;
    brls::Button* loginButton = nullptr;
    std::string phone;
    std::string code;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    bool busy = false;
};

}  // namespace cloud
