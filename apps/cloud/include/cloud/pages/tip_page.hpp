//
// cloud: 打赏页 —— 两张收款码（微信 / 支付宝）加一句要饭的话。
//

#pragma once

#include <borealis.hpp>

namespace cloud {

/// 「我的」页的打赏格点进来就是这一页。Switch 上付不了钱，所以把收款码做成了
/// 页面：左边微信赞赏、右边支付宝，各配一句要饭的话。
class TipPage : public brls::Activity {
public:
    brls::View* createContentView() override;

private:
    /// 一张收款码卡片：码在上，要饭的话在下。
    brls::Box* makeTipCard(const char* image, const std::string& title,
                           const std::string& hint);
};

}  // namespace cloud