//
// cloud: draws an in-memory cover / thumbnail as a rounded NVG image.
//

#pragma once

#include <string>

#include <borealis.hpp>

namespace cloud {

/// 把内存里的图片字节解码成 NVG 纹理画出来，按 cover 方式居中裁剪填充。
/// 相册墙、文件列表和「继续观看」卡片共用，免得每个页面重写一遍解码逻辑。
/// brls::Image 不能跟随卡片圆角，用它才能让封面顺着卡片裁切。
class CoverImageView : public brls::View {
public:
    ~CoverImageView() override;

    void setCornerRadii(float top, float bottom);
    void setCornerRadii(float topLeft, float topRight, float bottomRight,
                        float bottomLeft);

    void clearImage();

    /// 图片下面的底色（同样按圆角裁切）。没有封面时它就是占位色块；
    /// 有图时被图片盖住，只在图片透明处露出。
    void setFillColor(NVGcolor color);

    /// contain：整张图缩放到框内完整显示（台标这类透明底图形用），
    /// 默认的 cover 是放大裁剪填满（封面用）。
    void setContain(bool contain) {
        this->contain = contain;
        this->invalidate();
    }

    /// 解码 `bytes` 并换掉当前纹理；失败返回 false（保留原图）。
    bool setImageData(const std::string& bytes);

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    int texture = 0;
    bool contain = false;
    NVGcolor fillColor = nvgRGBA(0, 0, 0, 0);
    float radiusTL = 0;
    float radiusTR = 0;
    float radiusBR = 0;
    float radiusBL = 0;
};

}  // namespace cloud
