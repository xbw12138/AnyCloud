//
// cloud: WebDAV address form shown instead of the QR code login page.
//

#pragma once

#include <memory>
#include <string>

#include <borealis.hpp>

#include "cloud/drive/webdav_session.hpp"

namespace cloud {

/// Enter the collection url and optional account of a WebDAV server. A
/// successful PROPFIND is the equivalent of a successful QR login: the account
/// is saved and the page closes.
///
/// 飞牛私有云复用这张表（它文件浏览就是 WebDAV），只是标题与提示得换成自己的
/// —— 否则点「飞牛私有云」开出来的表单写着「WebDAV」，端口也不提。
class WebDavLoginView : public brls::Box {
public:
    explicit WebDavLoginView(
        const std::string& titleI18n = "cloud/webdav/title",
        const std::string& hintI18n = "cloud/webdav/hint",
        const std::string& connectI18n = "cloud/webdav/connect",
        const std::string& userI18n = "cloud/webdav/user_value");
    ~WebDavLoginView() override;

    void willAppear(bool resetState = false) override;

private:
    enum Field { Url = 0, User, Password, FieldCount };

    void addField(Field field, const std::string& title,
                  const std::string& placeholder);
    void edit(Field field);
    void connect();
    void refreshValues();
    void setStatus(const std::string& text, bool error);

    WebDavConfig form;
    /// 标题 / 提示 / 按钮文案的 i18n 键。飞牛入口传自己那一套，见构造函数。
    std::string titleKey;
    std::string hintKey;
    std::string connectKey;
    std::string userKey;
    brls::Label* values[FieldCount] = {nullptr};
    brls::View* firstRow = nullptr;
    brls::Label* status = nullptr;
    brls::Button* connectButton = nullptr;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    bool busy = false;
};

}  // namespace cloud
