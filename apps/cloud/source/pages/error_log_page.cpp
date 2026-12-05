//
// cloud: error log viewer with explicit upload confirmation.
//

#include "cloud/pages/error_log_page.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include <borealis/core/thread.hpp>
#include <cpr/async.h>

#include "cloud/ui/now_playing_overlay.hpp"
#include "cloud/util/error_log.hpp"

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

/// Draws the report with a cached NanoVG row layout: the log can reach tens of
/// kilobytes, which is too heavy for a borealis Label to re-shape per frame.
class ReportView : public brls::View {
public:
    explicit ReportView(std::string text) : text(std::move(text)) {
        this->setFocusable(true);
        this->setHideHighlight(true);
        this->registerAction(
            "", brls::BUTTON_NAV_DOWN,
            [this](brls::View*) {
                this->scrollBy(80);
                return true;
            },
            true, true);
        this->registerAction(
            "", brls::BUTTON_NAV_UP,
            [this](brls::View*) {
                this->scrollBy(-80);
                return true;
            },
            true, true);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;

        brls::Theme theme = brls::Application::getTheme();
        nvgFontFaceId(vg, brls::Application::getDefaultFont());
        this->layout(vg, width);
        this->viewportHeight = height;
        this->scroll = std::min(std::max(0.0f, this->scroll), this->maxScroll());

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, width, height, 16);
        nvgFillColor(vg, this->a(theme["cloud/surface"]));
        nvgFill(vg);

        nvgSave(vg);
        nvgIntersectScissor(vg, x, y, width, height);
        nvgFontSize(vg, 13);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_BASELINE);
        nvgFillColor(vg, this->a(theme["cloud/text"]));
        for (const auto& row : this->rows) {
            float baseline = y - this->scroll + row.baseline;
            if (baseline < y) continue;
            if (baseline > y + height) break;
            nvgText(vg, x + kPad, baseline, row.text.c_str(), nullptr);
        }
        nvgRestore(vg);
    }

private:
    static constexpr float kPad = 18;

    float maxScroll() const {
        return std::max(0.0f, this->contentHeight - this->viewportHeight);
    }

    void scrollBy(float delta) {
        this->scroll =
            std::min(std::max(0.0f, this->scroll + delta), this->maxScroll());
        this->invalidate();
    }

    void layout(NVGcontext* vg, float width) {
        if (this->layoutWidth == width) return;
        this->layoutWidth = width;
        this->rows.clear();

        const float innerWidth = std::max(1.0f, width - kPad * 2);
        float cursor = 20;
        size_t pos = 0;
        while (pos <= this->text.size()) {
            size_t nl = this->text.find('\n', pos);
            std::string line = this->text.substr(
                pos, nl == std::string::npos ? std::string::npos : nl - pos);
            while (!line.empty() && line.back() == '\r') line.pop_back();

            if (line.empty()) {
                cursor += 8;
            } else {
                nvgFontSize(vg, 13);
                const char* start = line.c_str();
                const char* end = start + line.size();
                while (start < end && this->rows.size() < 20000) {
                    NVGtextRow row;
                    if (nvgTextBreakLines(vg, start, end, innerWidth, &row, 1) <=
                        0)
                        break;
                    Row item;
                    item.text.assign(row.start, row.end);
                    item.baseline = cursor + 13;
                    this->rows.push_back(std::move(item));
                    cursor += 19;
                    if (row.next <= start) break;
                    start = row.next;
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        this->contentHeight = cursor + 20;
    }

    struct Row {
        std::string text;
        float baseline = 0;
    };

    std::string text;
    std::vector<Row> rows;
    float scroll = 0;
    float contentHeight = 0;
    float viewportHeight = 0;
    float layoutWidth = -1;
};

}  // namespace

brls::View* ErrorLogPage::createContentView() {
    brls::Theme theme = brls::Application::getTheme();

    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->setGrow(1);
    root->setPadding(26, 40, 20, 40);
    root->setBackgroundColor(theme["cloud/bg"]);

    brls::Box* header = new brls::Box(brls::Axis::ROW);
    header->setAlignItems(brls::AlignItems::CENTER);

    brls::Label* title = new brls::Label();
    title->setText("cloud/errorlog/title"_i18n);
    title->setFontSize(28);
    title->setTextColor(theme["cloud/text"]);
    title->setHeight(36);
    header->addView(title);

    brls::Label* hint = new brls::Label();
    hint->setText("cloud/errorlog/hint"_i18n);
    hint->setFontSize(14);
    hint->setTextColor(theme["cloud/text_secondary"]);
    hint->setHeight(20);
    hint->setMarginLeft(20);
    hint->setGrow(1);
    hint->setHorizontalAlign(brls::HorizontalAlign::RIGHT);
    header->addView(hint);

    root->addView(header);

    brls::Label* privacy = new brls::Label();
    privacy->setText("cloud/errorlog/privacy"_i18n);
    privacy->setFontSize(13);
    privacy->setLineHeight(1.35f);
    privacy->setSingleLine(false);
    privacy->setWidthPercentage(100);
    privacy->setMarginTop(10);
    privacy->setTextColor(theme["cloud/text_secondary"]);
    root->addView(privacy);

    // The report itself: exactly the bytes that would be uploaded.
    ReportView* report = new ReportView(
        ErrorLog::instance().reportText(NXKIT_APP_VERSION));
    report->setGrow(1);
    report->setMarginTop(12);
    root->addView(report);

    // The report keeps the focus for scrolling; A asks for confirmation and
    // only then uploads, B leaves.
    report->registerAction("cloud/errorlog/confirm_title"_i18n, brls::BUTTON_A,
                           [this](brls::View*) {
                               this->showUploadConfirm();
                               return true;
                           });

    this->status = new brls::Label();
    this->status->setFontSize(14);
    this->status->setTextColor(theme["cloud/text_secondary"]);
    this->status->setHeight(20);
    this->status->setMarginTop(12);
    this->status->setText(ErrorLog::instance().lastSessionCrashed()
                              ? "cloud/errorlog/crash_hint"_i18n
                              : "");
    root->addView(this->status);

    root->registerAction("hints/back"_i18n, brls::BUTTON_B,
                         [](brls::View*) {
                             brls::Application::popActivity();
                             return true;
                         });

    brls::sync([report] { brls::Application::giveFocus(report); });
    attachNowPlayingOverlay(root);
    return root;
}

void ErrorLogPage::showUploadConfirm() {
    if (this->uploading) return;
    brls::Dialog* dialog =
        new brls::Dialog("cloud/errorlog/confirm"_i18n);
    dialog->addButton("cloud/files/action/cancel"_i18n, []() {});
    dialog->addButton("cloud/errorlog/upload"_i18n, [this] { this->upload(); });
    dialog->open();
}

void ErrorLogPage::setStatus(const std::string& text) {
    if (this->status) this->status->setText(text);
}

void ErrorLogPage::upload() {
    if (this->uploading) return;
    this->uploading = true;
    this->setStatus("cloud/errorlog/uploading"_i18n);
    cpr::async([this, alive = this->alive] {
        std::string error;
        const bool ok = ErrorLog::instance().upload(NXKIT_APP_VERSION, error);
        brls::sync([this, alive, ok, error] {
            if (!*alive) return;
            this->uploading = false;
            this->setStatus(ok ? "cloud/errorlog/ok"_i18n
                               : (error.empty()
                                      ? std::string("cloud/errorlog/failed"_i18n)
                                      : error));
        });
    });
}

}  // namespace cloud
