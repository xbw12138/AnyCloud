//
// cloud: "继续观看" row on the Recent tab.
//

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <borealis.hpp>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

/// 一条可续播的记录：最近打开过、还没看完的视频。
struct ResumeItem {
    DriveFile file;
    double position = 0;
    double duration = 0;
    int64_t openedAt = 0;
};

/// 最近打开、还有播放进度的视频，新的在前。
std::vector<ResumeItem> gatherResumeItems(size_t limit);

/// 横滑卡片行：封面 + 标题 + 进度条 + 剩余时间，A 键从上次的位置接着播。
/// 没有可续播内容时整行隐藏，不占位置也不参与焦点。
class ContinueWatchingRow : public brls::Box {
public:
    ContinueWatchingRow();

    /// 按播放记录重建卡片。回到页面、播放结束返回时都要调一次。
    void refresh();

    /// 没有卡片时返回 true。
    bool empty() const { return this->cards.empty(); }

    /// 显示 / 隐藏（隐藏时同时关掉卡片焦点，避免焦点落在看不见的卡片上）。
    void setActive(bool active);

private:
    class Card;

    void play(const ResumeItem& item);
    /// 删掉所有卡片；调用方负责先把焦点挪出去。
    void clearCards();
    /// 该条目所属网盘给封面图要求的鉴权头。
    std::string thumbnailHeaders(const ResumeItem& item) const;

    brls::Label* title = nullptr;
    brls::HScrollingFrame* scroller = nullptr;
    brls::Box* strip = nullptr;
    std::vector<brls::View*> cards;
};

}  // namespace cloud
