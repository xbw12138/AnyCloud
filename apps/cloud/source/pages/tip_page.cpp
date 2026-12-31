//
// cloud: 打赏页 —— 两张收款码（微信 / 支付宝）加一句要饭的话。
//

#include "cloud/pages/tip_page.hpp"

using namespace brls::literals;

namespace cloud {

brls::Box* TipPage::makeTipCard(const char* image, const std::string& title,
                                const std::string& hint) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* card = new brls::Box(brls::Axis::COLUMN);
    card->setGrow(1);
    card->setAlignItems(brls::AlignItems::CENTER);
    card->setPadding(16, 18, 16, 18);
    card->setCornerRadius(20);
    card->setBackgroundColor(theme["cloud/surface"]);
    card->setFocusable(true);

    brls::Label* nameLabel = new brls::Label();
    nameLabel->setText(title);
    nameLabel->setFontSize(17);
    nameLabel->setHeight(22);
    nameLabel->setTextColor(theme["cloud/text"]);
    card->addView(nameLabel);

    brls::Image* qr = new brls::Image();
    qr->setImageFromFile(image);
    // 两张码的长宽比不一样（1259×1714 与 1260×1890），brls::Image 默认 FIT：
    // 给同一个框，各自按自己的比例居中缩放，不会拉变形。
    qr->setDimensions(268, 366);
    qr->setMarginTop(10);
    card->addView(qr);

    brls::Label* hintLabel = new brls::Label();
    hintLabel->setText(hint);
    hintLabel->setFontSize(13);
    hintLabel->setLineHeight(1.45f);
    hintLabel->setTextColor(theme["cloud/text_secondary"]);
    hintLabel->setWidthPercentage(100);
    hintLabel->setSingleLine(false);
    hintLabel->setMarginTop(10);
    card->addView(hintLabel);

    return card;
}

brls::View* TipPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(26, 60, 20, 60);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Label* title = new brls::Label();
    title->setText("cloud/profile/tip"_i18n);
    title->setFontSize(28);
    title->setTextColor(theme["cloud/text"]);
    title->setHeight(36);
    root->addView(title);

    brls::Label* intro = new brls::Label();
    intro->setText("cloud/profile/tip_intro"_i18n);
    intro->setFontSize(14);
    intro->setTextColor(theme["cloud/text_secondary"]);
    intro->setHeight(20);
    intro->setMarginTop(6);
    root->addView(intro);

    brls::Box* row = new brls::Box(brls::Axis::ROW);
    row->setMarginTop(14);

    brls::Box* wechat = this->makeTipCard(
        "romfs:/pictures/wechat_tip.png",
        "cloud/profile/tip_wechat"_i18n, "cloud/profile/tip_wechat_hint"_i18n);
    wechat->setMarginRight(14);
    row->addView(wechat);

    brls::Box* alipay = this->makeTipCard(
        "romfs:/pictures/alipay_qr.jpg",
        "cloud/profile/tip_alipay"_i18n, "cloud/profile/tip_alipay_hint"_i18n);
    row->addView(alipay);

    root->addView(row);

    brls::Label* footer = new brls::Label();
    footer->setText("cloud/profile/tip_footer"_i18n);
    footer->setFontSize(13);
    footer->setTextColor(theme["cloud/text_secondary"]);
    footer->setHeight(18);
    footer->setMarginTop(12);
    footer->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    root->addView(footer);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    brls::sync([wechat] { brls::Application::giveFocus(wechat); });
    return root;
}

}  // namespace cloud