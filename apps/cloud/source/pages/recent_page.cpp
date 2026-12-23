//
// cloud: combined "recent" page with video / album / shelf sub tabs.
//

#include "cloud/pages/recent_page.hpp"

#include <functional>
#include <string>

#include "cloud/drive/listening_store.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/pages/bookshelf_page.hpp"
#include "cloud/pages/file_list_page.hpp"
#include "cloud/ui/continue_watching.hpp"
#include "cloud/util/analytics.hpp"
#include "cloud/util/book_library.hpp"

using namespace brls::literals;

namespace cloud {

bool RecentPage::hasContent(Section section) {
    switch (section) {
        case Section::Videos:
            for (const RecentItem& item : RecentStore::instance().items())
                if (item.file.mediaKind() == MediaKind::Video) return true;
            return false;
        case Section::Albums:
            return !ListeningStore::instance().albums().empty();
        case Section::Books:
            return !BookLibrary::instance().snapshot().empty();
    }
    return false;
}

/// One pill of the secondary tab bar. Like the main tabs it switches on focus,
/// so LEFT / RIGHT alone is enough to move between videos, albums and books.
class RecentPage::SubTabPill : public brls::Box {
public:
    SubTabPill(std::string text, std::function<void()> onFocus)
        : onFocus(std::move(onFocus)) {
        this->setAxis(brls::Axis::ROW);
        this->setAlignItems(brls::AlignItems::CENTER);
        this->setHeight(32);
        this->setPadding(0, 18, 0, 18);
        this->setCornerRadius(16);
        this->setHighlightCornerRadius(16);
        this->setMarginRight(8);
        this->setFocusable(true);
        this->setHideHighlight(true);

        this->label = new brls::Label();
        this->label->setText(text);
        this->label->setFontSize(14);
        this->addView(this->label);
        this->refreshStyle();
    }

    void setActive(bool value) {
        this->active = value;
        this->refreshStyle();
    }

    void onFocusGained() override {
        brls::Box::onFocusGained();
        this->refreshStyle();
        if (this->onFocus) this->onFocus();
    }

    void onFocusLost() override {
        brls::Box::onFocusLost();
        this->refreshStyle();
    }

private:
    void refreshStyle() {
        brls::Theme theme = brls::Application::getTheme();
        const bool focused = this->isFocused();
        this->setBackgroundColor(
            (focused || this->active) ? theme["cloud/surface_alt"]
                                      : nvgRGBA(0, 0, 0, 0));
        this->label->setTextColor(this->active
                                      ? theme["brls/accent"]
                                      : (focused ? theme["cloud/text"]
                                                 : theme["cloud/text_secondary"]));
        this->setBorderColor(theme["brls/accent"]);
        this->setBorderThickness(focused ? 2.0f : 0.0f);
    }

    brls::Label* label = nullptr;
    std::function<void()> onFocus;
    bool active = false;
};

RecentPage::RecentPage() {
    brls::Theme theme = brls::Application::getTheme();
    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    this->setBackgroundColor(theme["cloud/bg"]);

    this->buildTabs();

    // 视频分类顶部先给一条「继续观看」：这是「最近」页最有用的入口，进去一趟
    // 再从播放器回来时它会随进度更新。
    this->continueRow = new ContinueWatchingRow();
    this->addView(this->continueRow);

    this->host = new brls::Box(brls::Axis::COLUMN);
    this->host->setGrow(1);
    this->addView(this->host);

    this->ready = true;
    this->refreshSubtabs();
}

RecentPage::~RecentPage() {
    for (brls::View* page : this->pages) {
        if (!page) continue;
        if (this->host && page->getParent() == this->host)
            this->host->removeView(page, false);
        delete page;
    }
}

void RecentPage::buildTabs() {
    this->tabBar = new brls::Box(brls::Axis::ROW);
    this->tabBar->setAlignItems(brls::AlignItems::CENTER);
    this->tabBar->setPadding(6, 48, 10, 48);
    this->addView(this->tabBar);

    struct Definition {
        std::string label;
        Section section;
    };
    const Definition definitions[] = {
        {"cloud/tab/videos"_i18n, Section::Videos},
        {"cloud/tab/albums"_i18n, Section::Albums},
        {"cloud/tab/books"_i18n, Section::Books},
    };
    for (const Definition& definition : definitions) {
        SubTabPill* pill = new SubTabPill(
            definition.label,
            [this, section = definition.section] { this->select(section, false); });
        this->pills[(int)definition.section] = pill;
        this->tabBar->addView(pill);
    }
}

brls::View* RecentPage::ensurePage(Section section) {
    brls::View*& page = this->pages[(int)section];
    if (page) return page;
    switch (section) {
        case Section::Videos:
            page = new FileListPage(FileListPage::Mode::Recent);
            break;
        case Section::Albums:
            page = new FileListPage(FileListPage::Mode::Albums);
            break;
        case Section::Books: {
            auto* books = new BookshelfPage();
            // UP from the shelf's first row returns here, to the sub tab bar.
            books->setUpTarget(this->pills[(int)Section::Books]);
            page = books;
            break;
        }
    }
    page->setGrow(1);
    return page;
}

void RecentPage::select(Section section, bool moveFocus) {
    const int index = (int)section;
    if (this->currentPage && section == this->current) {
        // 已经在该分类：不要重复 addView，否则会反复触发 willAppear 重置滚动。
        for (int i = 0; i < 3; i++)
            if (this->pills[i]) this->pills[i]->setActive(i == index);
        if (moveFocus && this->pills[index])
            brls::Application::giveFocus(this->pills[index]);
        return;
    }

    if (this->currentPage && this->currentPage->getParent() == this->host)
        this->host->removeView(this->currentPage, false);
    // removeView 不会清 lastFocusedView：留着它，DOWN 会聚焦到刚离开的页面
    // 里的旧单元格，摇杆就会“卡住”或跳到看不见的位置。
    this->host->setLastFocusedView(nullptr);

    brls::View* page = this->ensurePage(section);
    this->host->addView(page);
    this->currentPage = page;
    this->current = section;
    if (this->continueRow) {
        if (section == Section::Videos)
            this->continueRow->refresh();
        else
            this->continueRow->setActive(false);
    }
    // Keep the per-section PV of the old top-level tabs.
    if (section == Section::Albums)
        reportUsage("page", "albums");
    else if (section == Section::Books)
        reportUsage("page", "books");

    for (int i = 0; i < 3; i++)
        if (this->pills[i]) this->pills[i]->setActive(i == index);

    // UP from the content should return to the *selected* pill, otherwise the
    // focus could land on another one and switch sections by accident.
    this->tabBar->setLastFocusedView(this->pills[index]);

    if (moveFocus && this->pills[index])
        brls::Application::giveFocus(this->pills[index]);
}

brls::View* RecentPage::getDefaultFocus() {
    // Enter the page straight into its content; the sub tabs stay reachable
    // with UP from the first row.
    if (this->currentPage) {
        if (brls::View* focus = this->currentPage->getDefaultFocus())
            return focus;
    }
    if (this->pills[(int)this->current]) return this->pills[(int)this->current];
    return brls::Box::getDefaultFocus();
}

bool RecentPage::isFocusWithin(brls::View* view) const {
    for (brls::View* current = view; current; current = current->getParent())
        if (current == this) return true;
    return false;
}

void RecentPage::refreshSubtabs() {
    if (!this->ready) return;

    bool wanted[3];
    for (int i = 0; i < 3; i++) {
        wanted[i] = hasContent((Section)i);
        if (this->pills[i]) {
            this->pills[i]->setVisibility(wanted[i] ? brls::Visibility::VISIBLE
                                                    : brls::Visibility::GONE);
            // setVisibility alone is not enough: Box focus traversal still picks
            // hidden children, which would make LEFT / RIGHT land on a pill
            // that cannot be shown.
            this->pills[i]->setFocusable(wanted[i]);
        }
    }

    const int currentIndex = (int)this->current;
    if (!wanted[currentIndex]) {
        int next = -1;
        for (int i = 0; i < 3; i++)
            if (wanted[i]) {
                next = i;
                break;
            }
        // 三个分类都空了：主界面会隐藏整个「最近」标签，这里什么都不做。
        if (next < 0) return;
        this->select((Section)next, this->isFocusWithin(
                                       brls::Application::getCurrentFocus()));
        return;
    }

    if (!this->currentPage) {
        this->select(this->current, false);
        return;
    }

    // 焦点还停在刚刚被隐藏的标签上时，挪到当前分类，避免焦点悬空。
    brls::View* focused = brls::Application::getCurrentFocus();
    for (int i = 0; i < 3; i++) {
        if (i == currentIndex || wanted[i] || !this->pills[i]) continue;
        if (focused == this->pills[i] ||
            (focused && this->pills[i]->isFocused())) {
            brls::Application::giveFocus(this->pills[currentIndex]);
            break;
        }
    }
}

void RecentPage::willAppear(bool resetState) {
    brls::Box::willAppear(resetState);
    this->refreshSubtabs();
    // 从播放器返回时进度变了，重建一次「继续观看」。
    if (this->continueRow) {
        if (this->current == Section::Videos)
            this->continueRow->refresh();
        else
            this->continueRow->setActive(false);
    }
}

}  // namespace cloud
