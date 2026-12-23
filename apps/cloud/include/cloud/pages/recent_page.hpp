//
// cloud: combined "recent" page with video / album / shelf sub tabs.
//

#pragma once

#include <borealis.hpp>

namespace cloud {

class ContinueWatchingRow;

/// 「最近」页：用一个二级标签栏把视频、专辑、书架收在一起，只展示有记录
/// 的分类，避免主标签栏被三个历史入口占满。
class RecentPage : public brls::Box {
public:
    RecentPage();
    ~RecentPage() override;

    void willAppear(bool resetState = false) override;
    brls::View* getDefaultFocus() override;

    /// 刷新二级标签：没有记录的分类隐藏；当前分类被清空时自动切到其它分类。
    void refreshSubtabs();

private:
    enum class Section { Videos = 0, Albums = 1, Books = 2 };

    class SubTabPill;

    void buildTabs();
    void select(Section section, bool moveFocus);
    brls::View* ensurePage(Section section);
    static bool hasContent(Section section);
    bool isFocusWithin(brls::View* view) const;

    brls::Box* tabBar = nullptr;
    /// 视频分类顶部的「继续观看」横滑行，没有可续播内容时整行隐藏。
    ContinueWatchingRow* continueRow = nullptr;
    brls::Box* host = nullptr;
    SubTabPill* pills[3] = {nullptr, nullptr, nullptr};
    brls::View* pages[3] = {nullptr, nullptr, nullptr};
    brls::View* currentPage = nullptr;
    Section current = Section::Videos;
    bool ready = false;
};

}  // namespace cloud
