//
// cloud: custom card popups.
//

#include "cloud/ui/popup.hpp"

#include "cloud/ui/qr_view.hpp"
#include "cloud/util/error_log.hpp"
#include "cloud/util/iptv_source.hpp"
#include "cloud/util/sd_share.hpp"
#include "cloud/util/trace_log.hpp"

using namespace brls::literals;

namespace cloud {

namespace {

/// Readable text colour for a filled background, picked from its luminance so
/// the light and dark theme accents both stay legible.
NVGcolor onColor(NVGcolor background) {
    float luminance = 0.299f * background.r + 0.587f * background.g +
                      0.114f * background.b;
    return luminance > 0.50f ? nvgRGB(18, 20, 26) : nvgRGB(255, 255, 255);
}

const NVGcolor kDanger = nvgRGB(236, 96, 96);

/// Popup host that keeps the underlying page rendering, so the scrim reads as
/// a dimmed page rather than an opaque sheet.
class PopupActivity : public brls::Activity {
public:
    explicit PopupActivity(brls::View* content) : brls::Activity(content) {}

    bool isTranslucent() override { return true; }
};

}  // namespace

PillButton::PillButton(const std::string& text, bool danger,
                       std::function<void()> onClick)
    : danger(danger), onClick(std::move(onClick)) {
    this->setAxis(brls::Axis::ROW);
    this->setAlignItems(brls::AlignItems::CENTER);
    this->setJustifyContent(brls::JustifyContent::CENTER);
    this->setHeight(42);
    this->setPadding(0, 20, 0, 20);
    this->setCornerRadius(21);
    // The default highlight paints a translucent wash over the fill, which
    // makes the pill look washed out; the fill itself signals focus.
    this->setHideHighlight(true);
    this->setMarginRight(10);
    this->setFocusable(true);

    this->label = new brls::Label();
    this->label->setText(text);
    this->label->setFontSize(15);
    this->label->setHeight(20);
    this->addView(this->label);

    this->registerAction("hints/ok"_i18n, brls::BUTTON_A,
                         [this](brls::View*) {
                             if (this->onClick) this->onClick();
                             return true;
                         });
    this->registerClickAction([this](brls::View*) {
        if (this->onClick) this->onClick();
        return true;
    });
    this->refreshStyle();
}

void PillButton::onFocusGained() {
    brls::Box::onFocusGained();
    this->refreshStyle();
}

void PillButton::onFocusLost() {
    brls::Box::onFocusLost();
    this->refreshStyle();
}

void PillButton::dropTrailingMargin() { this->setMarginRight(0); }

void PillButton::refreshStyle() {
    brls::Theme theme = brls::Application::getTheme();
    if (this->isFocused()) {
        NVGcolor fill = this->danger ? kDanger : theme["brls/accent"];
        this->setBackgroundColor(fill);
        this->setBorderThickness(0);
        this->label->setTextColor(onColor(fill));
    } else {
        this->setBackgroundColor(theme["cloud/surface_alt"]);
        this->setBorderColor(theme["cloud/border"]);
        this->setBorderThickness(1);
        this->label->setTextColor(this->danger ? kDanger
                                               : theme["cloud/text"]);
    }
}

brls::Box* makePopupCard(float widthPercent) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* card = new brls::Box(brls::Axis::COLUMN);
    card->setWidthPercentage(widthPercent);
    card->setPadding(24, 26, 22, 26);
    card->setCornerRadius(20);
    card->setBackgroundColor(theme["cloud/surface"]);
    card->setBorderThickness(1);
    card->setBorderColor(theme["cloud/border"]);
    return card;
}

/// Dims the page and shows `card` in the middle. The popup lives in its own
/// activity so the page underneath keeps its state.
void presentPopup(brls::Box* card, brls::View* initialFocus) {
    TraceLog::instance().add("popup: opened");
    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setAlignItems(brls::AlignItems::CENTER);
    root->setJustifyContent(brls::JustifyContent::CENTER);
    root->setBackgroundColor(nvgRGBA(0, 0, 0, 120));
    root->addView(card);

    // Borealis does not pop activities on B by itself.
    root->registerAction("hints/back"_i18n, brls::BUTTON_B, [](brls::View*) {
        brls::Application::popActivity();
        return true;
    });

    brls::Application::pushActivity(new PopupActivity(root));
    // pushActivity() only focuses the content view, not a child.
    if (initialFocus) {
        brls::sync([initialFocus] {
            brls::Application::giveFocus(initialFocus);
        });
    }
}

void presentConfirm(const std::string& title, const std::string& message,
                    const std::string& confirmText, bool danger,
                    std::function<void()> onConfirm) {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* card = makePopupCard(46);

    brls::Label* titleLabel = new brls::Label();
    titleLabel->setText(title);
    titleLabel->setFontSize(19);
    titleLabel->setHeight(24);
    titleLabel->setTextColor(theme["cloud/text"]);
    card->addView(titleLabel);

    brls::Label* messageLabel = new brls::Label();
    messageLabel->setText(message);
    messageLabel->setFontSize(13);
    messageLabel->setMarginTop(10);
    messageLabel->setTextColor(theme["cloud/text_secondary"]);
    card->addView(messageLabel);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::FLEX_END);
    actions->setWidthPercentage(100);
    actions->setMarginTop(22);

    PillButton* cancel =
        new PillButton("cloud/files/action/cancel"_i18n, false, [] {
            brls::Application::popActivity();
        });
    actions->addView(cancel);

    PillButton* confirm =
        new PillButton(confirmText, danger, [onConfirm] {
            if (onConfirm) onConfirm();
            brls::Application::popActivity();
        });
    confirm->dropTrailingMargin();
    actions->addView(confirm);

    card->addView(actions);
    presentPopup(card, confirm);
}

void presentShareInfo(const std::string& url) {
    brls::Theme theme = brls::Application::getTheme();
    brls::Box* card = makePopupCard(46);
    card->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/settings/share_title"_i18n);
    title->setFontSize(19);
    title->setHeight(24);
    title->setTextColor(theme["cloud/text"]);
    card->addView(title);

    // The QR embeds the PIN so scanning lands straight in the share; the
    // address label keeps the plain url for manual entry.
    const std::string pin = SdShare::pin();
    std::string qrContent = url;
    if (!pin.empty()) qrContent += "/?pin=" + pin;

    QrView* qr = new QrView();
    qr->setWidth(220);
    qr->setHeight(220);
    qr->setMarginTop(16);
    qr->setContent(qrContent);
    card->addView(qr);

    brls::Label* address = new brls::Label();
    address->setText(url);
    address->setFontSize(17);
    address->setMarginTop(14);
    address->setTextColor(theme["cloud/text"]);
    address->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    card->addView(address);

    brls::Label* pinLabel = new brls::Label();
    pinLabel->setText(brls::getStr("cloud/settings/share_info_pin", pin));
    pinLabel->setFontSize(14);
    pinLabel->setMarginTop(8);
    pinLabel->setTextColor(theme["cloud/text_secondary"]);
    pinLabel->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    card->addView(pinLabel);

    brls::Label* note = new brls::Label();
    note->setText("cloud/settings/share_info_note"_i18n);
    note->setFontSize(13);
    note->setLineHeight(1.4f);
    note->setSingleLine(false);
    note->setWidthPercentage(100);
    note->setMarginTop(14);
    note->setTextColor(theme["cloud/text_secondary"]);
    card->addView(note);

    brls::Box* actions = new brls::Box(brls::Axis::ROW);
    actions->setAlignItems(brls::AlignItems::CENTER);
    actions->setJustifyContent(brls::JustifyContent::CENTER);
    actions->setWidthPercentage(100);
    actions->setMarginTop(20);

    PillButton* ok = new PillButton("cloud/settings/unpack_ok"_i18n, false,
                                    [] { brls::Application::popActivity(); });
    ok->dropTrailingMargin();
    actions->addView(ok);
    card->addView(actions);
    presentPopup(card, ok);

    // 手机扫完码人就在手机上了，Switch 这边没内容可看了 —— 源一变就把弹窗收
    // 起来。用 runLoopEvent 盯着（它每帧都发），而不是另起一个定时器。
    const std::string openedWith = iptvSource();
    const size_t stackSize = brls::Application::getActivitiesStack().size();
    auto done = std::make_shared<bool>(false);
    auto event = brls::Application::getRunLoopEvent();
    auto subscription = std::make_shared<brls::VoidEvent::Subscription>();
    *subscription = event->subscribe([event, subscription, openedWith, done,
                                      stackSize] {
        try {
            // 用户自己按 B 关掉了就别再动栈，否则会弹掉底下那一页。
            if (*done || stackSize !=
                              brls::Application::getActivitiesStack().size())
                return;
            if (iptvSource() == openedWith) return;
            *done = true;
            TraceLog::instance().add(
                "share: source changed, closing the QR popup");
            // 退订不能在 fire 的遍历里做：erase 会挪动它自己的链表，正在走的
            // 那个迭代器就失效了。挪到下一帧。
            brls::sync([event, subscription] {
                event->unsubscribe(*subscription);
            });
            brls::Application::popActivity();
        } catch (const std::exception& e) {
            // 这个回调每帧都跑，异常逃出去会一路冲到 mainLoop 顶层，把整个
            // app 带走。
            ErrorLog::instance().write(
                std::string("share: 二维码弹窗回调异常: ") + e.what());
        } catch (...) {
            ErrorLog::instance().write("share: 二维码弹窗回调异常: 未知异常");
        }
    });
}

}  // namespace cloud
