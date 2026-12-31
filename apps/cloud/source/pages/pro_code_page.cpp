//
// cloud: 后台下载的授权码页（抖音二维码 + 输入框）。
//

#include "cloud/pages/pro_code_page.hpp"

#include <memory>

#include "cloud/util/pro_util.hpp"
#include "nxkit/config.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// 结果用弹窗而不是 toast：这一页盖在设置页上面，设置页那条提示在底下看不见；而
/// 「授权码不存在」「要重启才生效」这些话都是一闪就不能再看第二遍的。
void proNotice(const std::string& text) {
    brls::Dialog* dialog = new brls::Dialog(text);
    dialog->addButton("cloud/profile/ok"_i18n, [] {});
    dialog->open();
}

}  // namespace

brls::View* ProCodePage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(30, 60, 24, 60);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/pro_title"_i18n);
    title->setFontSize(28);
    title->setTextColor(theme["cloud/text"]);
    title->setHeight(36);
    root->addView(title);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/settings/pro_code_page_hint"_i18n);
    hint->setFontSize(14);
    hint->setLineHeight(1.5f);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setWidthPercentage(100);
    hint->setSingleLine(false);
    hint->setMarginTop(8);
    root->addView(hint);

    // --- 二维码 -------------------------------------------------------------
    // 加群领码的入口。放在卡片里、白底托着，跟「关于」页那张抖音卡片同一套版
    // 式 —— 用户在两处看到的应该是同一个东西。
    brls::Box* qrCard = new brls::Box(brls::Axis::ROW);
    qrCard->setMarginTop(18);
    qrCard->setPadding(18, 22, 18, 22);
    qrCard->setCornerRadius(20);
    qrCard->setAlignItems(brls::AlignItems::CENTER);
    qrCard->setBackgroundColor(theme["cloud/surface"]);

    brls::Box* qrFrame = new brls::Box(brls::Axis::COLUMN);
    qrFrame->setDimensions(150, 150);
    qrFrame->setCornerRadius(18);
    qrFrame->setBackgroundColor(nvgRGB(255, 255, 255));
    qrFrame->setAlignItems(brls::AlignItems::CENTER);
    qrFrame->setJustifyContent(brls::JustifyContent::CENTER);
    qrFrame->setMarginRight(24);

    brls::Image* qr = new brls::Image();
    qr->setImageFromFile("romfs:/pictures/douyin_qr.png");
    qr->setDimensions(142, 142);
    qrFrame->addView(qr);
    qrCard->addView(qrFrame);

    brls::Box* qrText = new brls::Box(brls::Axis::COLUMN);
    qrText->setGrow(1);
    qrText->setJustifyContent(brls::JustifyContent::CENTER);

    brls::Label* platform = new brls::Label();
    platform->setText("cloud/profile/about_follow_platform"_i18n);
    platform->setFontSize(12);
    platform->setTextColor(theme["brls/accent"]);
    platform->setHeight(16);
    qrText->addView(platform);

    brls::Label* author = new brls::Label();
    author->setText("cloud/profile/about_follow_name"_i18n);
    author->setFontSize(20);
    author->setTextColor(theme["cloud/text"]);
    author->setHeight(26);
    author->setMarginTop(4);
    qrText->addView(author);

    brls::Label* how = new brls::Label();
    how->setText("cloud/settings/pro_code_scan"_i18n);
    how->setFontSize(13);
    how->setLineHeight(1.5f);
    how->setTextColor(theme["cloud/text_secondary"]);
    how->setWidthPercentage(100);
    how->setSingleLine(false);
    how->setMarginTop(10);
    qrText->addView(how);
    qrCard->addView(qrText);

    root->addView(qrCard);

    // --- 输入框 -------------------------------------------------------------
    brls::Box* codeCard = new brls::Box(brls::Axis::ROW);
    codeCard->setMarginTop(16);
    codeCard->setPadding(16, 22, 16, 22);
    codeCard->setCornerRadius(20);
    codeCard->setAlignItems(brls::AlignItems::CENTER);
    codeCard->setBackgroundColor(theme["cloud/surface"]);
    codeCard->setFocusable(true);

    brls::Label* codeTitle = new brls::Label();
    codeTitle->setText("cloud/settings/pro_code_title"_i18n);
    codeTitle->setFontSize(17);
    codeTitle->setTextColor(theme["cloud/text"]);
    codeTitle->setGrow(1);
    codeTitle->setShrink(0);
    codeCard->addView(codeTitle);

    const std::string stored =
        nxkit::Config::instance().getString("pro.code", std::string());
    brls::Label* codeValue = new brls::Label();
    codeValue->setFontSize(18);
    codeValue->setHeight(24);
    codeValue->setMarginLeft(16);
    codeValue->setShrink(0);
    codeValue->setSingleLine(true);
    // 已经授权过的设备把码显示在行上：用户能对着后台核对自己当初领的是哪个。
    codeValue->setText(stored.empty() ? "cloud/settings/pro_code_placeholder"_i18n
                                      : stored);
    codeValue->setTextColor(stored.empty() ? theme["cloud/text_secondary"]
                                           : theme["cloud/text"]);
    codeCard->addView(codeValue);

    brls::Label* chevron = new brls::Label();
    chevron->setText("›");
    chevron->setFontSize(20);
    chevron->setTextColor(theme["cloud/text_secondary"]);
    chevron->setHeight(22);
    chevron->setMarginLeft(12);
    codeCard->addView(chevron);

    auto* self = this;
    codeCard->registerAction("hints/ok"_i18n, brls::BUTTON_A,
                             [self, codeValue](brls::View*) {
                                 self->editCode(codeValue);
                                 return true;
                             },
                             true);
    root->addView(codeCard);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    brls::sync([codeCard] { brls::Application::giveFocus(codeCard); });
    return root;
}

void ProCodePage::editCode(brls::Label* valueLabel) {
    auto alive = this->alive;
    brls::Application::getImeManager()->openForText(
        [this, alive, valueLabel](std::string typed) {
            if (!*alive) return;
            size_t begin = typed.find_first_not_of(" \t");
            size_t end = typed.find_last_not_of(" \t");
            if (begin == std::string::npos) {
                proNotice("cloud/settings/pro_code_empty"_i18n);
                return;
            }
            validateProCode(typed.substr(begin, end - begin + 1),
                            [this, alive, valueLabel](bool ok,
                                                       const std::string& error) {
                                brls::sync([this, alive, valueLabel, ok,
                                            error] {
                                    if (!*alive) return;
                                    if (!ok) {
                                        proNotice(error.empty()
                                                      ? "cloud/settings/pro_code_failed"_i18n
                                                      : error);
                                        return;
                                    }
                                    // 授权通过的反馈由 activatePro() 那几张卡来说
                                    // （装失败 / 要 Tesla / 要重启）。这一页留在上
                                    // 面，用户按 B 就退回设置页看那一行的状态。
                                    valueLabel->setText(proCodeStored());
                                    valueLabel->setTextColor(
                                        brls::Application::getTheme()["cloud/text"]);
                                    if (this->onDone) this->onDone(true);
                                    activatePro();
                                });
                            });
        },
        brls::getStr("cloud/settings/pro_code_hint"), "", 32);
}

}  // namespace cloud