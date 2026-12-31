//
// cloud: 后台下载的授权码页。
//

#pragma once

#include <borealis.hpp>

#include <functional>
#include <memory>
#include <string>

namespace cloud {

/// 后台下载的授权入口。不弹键盘就收码：这一页上有抖音二维码（加群领码），下面
/// 才是一行输入框 —— 没有码的人得先看得见码从哪儿来。
///
/// onDone 在验证回话之后调：true = 授权通过并已写卡安装，false = 没通过（原因
/// 已经 toast 过）。调用方据此刷新设置页那一行的状态。
class ProCodePage : public brls::Activity {
public:
    explicit ProCodePage(std::function<void(bool)> onDone)
        : onDone(std::move(onDone)) {}

    brls::View* createContentView() override;

private:
    /// 打开键盘收码；回话后验证、写卡、刷新状态。
    void editCode(brls::Label* valueLabel);

    std::function<void(bool)> onDone;
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
};

}  // namespace cloud