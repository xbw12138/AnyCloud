//
// cloud: draws an in-memory cover / thumbnail as a rounded NVG image.
//

#include "cloud/ui/cover_image_view.hpp"

#include <algorithm>

#ifdef CLOUD_HAS_WEBP
#include <webp/decode.h>
#endif

namespace cloud {

CoverImageView::~CoverImageView() {
    // Do not invalidate here: the parent may already be gone.
    if (this->texture > 0) {
        if (NVGcontext* vg = brls::Application::getNVGContext())
            nvgDeleteImage(vg, this->texture);
    }
}

void CoverImageView::setCornerRadii(float top, float bottom) {
    this->setCornerRadii(top, top, bottom, bottom);
}

void CoverImageView::setCornerRadii(float topLeft, float topRight,
                                    float bottomRight, float bottomLeft) {
    if (this->radiusTL == topLeft && this->radiusTR == topRight &&
        this->radiusBR == bottomRight && this->radiusBL == bottomLeft)
        return;
    this->radiusTL = topLeft;
    this->radiusTR = topRight;
    this->radiusBR = bottomRight;
    this->radiusBL = bottomLeft;
    this->invalidate();
}

void CoverImageView::clearImage() {
    if (this->texture <= 0) return;
    if (NVGcontext* vg = brls::Application::getNVGContext())
        nvgDeleteImage(vg, this->texture);
    this->texture = 0;
    this->invalidate();
}

void CoverImageView::setFillColor(NVGcolor color) {
    if (this->fillColor.r == color.r && this->fillColor.g == color.g &&
        this->fillColor.b == color.b && this->fillColor.a == color.a)
        return;
    this->fillColor = color;
    this->invalidate();
}

bool CoverImageView::setImageData(const std::string& bytes) {
    if (bytes.empty()) return false;
    NVGcontext* vg = brls::Application::getNVGContext();
    if (!vg) return false;
    this->clearImage();
    int texture = 0;
#ifdef CLOUD_HAS_WEBP
    // Quark hands out WebP covers, which the bundled stb_image rejects.
    if (bytes.size() > 12 && bytes.compare(0, 4, "RIFF") == 0 &&
        bytes.compare(8, 4, "WEBP") == 0) {
        int width = 0;
        int height = 0;
        uint8_t* pixels = WebPDecodeRGBA(
            reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
            &width, &height);
        if (pixels) {
            texture = nvgCreateImageRGBA(vg, width, height, 0, pixels);
            WebPFree(pixels);
        }
    }
#endif
    if (texture <= 0)
        texture = nvgCreateImageMem(vg, 0, (unsigned char*)bytes.data(),
                                    (int)bytes.size());
    if (texture <= 0) return false;
    this->texture = texture;
    this->invalidate();
    return true;
}

void CoverImageView::draw(NVGcontext* vg, float x, float y, float width,
                          float height, brls::Style style,
                          brls::FrameContext* ctx) {
    if (width <= 0 || height <= 0) return;
    // 先铺底色：没有封面时它就是占位块，有封面时被图片完全盖住。
    if (this->fillColor.a > 0.0f) {
        nvgBeginPath(vg);
        nvgRoundedRectVarying(vg, x, y, width, height, this->radiusTL,
                              this->radiusTR, this->radiusBR, this->radiusBL);
        nvgFillColor(vg, this->fillColor);
        nvgFill(vg);
    }
    if (this->texture <= 0) return;
    int imageWidth = 0;
    int imageHeight = 0;
    nvgImageSize(vg, this->texture, &imageWidth, &imageHeight);
    if (imageWidth <= 0 || imageHeight <= 0) return;
    // Cover fit: scale up and crop the overflow around the center. Contain
    // (station logos, which are transparent marks) scales down to fit instead.
    const float byWidth = width / (float)imageWidth;
    const float byHeight = height / (float)imageHeight;
    const float scale = this->contain ? std::min(byWidth, byHeight)
                                      : std::max(byWidth, byHeight);
    float drawWidth = imageWidth * scale;
    float drawHeight = imageHeight * scale;
    float ox = x + (width - drawWidth) * 0.5f;
    float oy = y + (height - drawHeight) * 0.5f;

    nvgBeginPath(vg);
    nvgRoundedRectVarying(vg, x, y, width, height, this->radiusTL,
                          this->radiusTR, this->radiusBR, this->radiusBL);
    nvgFillPaint(vg, nvgImagePattern(vg, ox, oy, drawWidth, drawHeight, 0,
                                     this->texture, 1.0f));
    nvgFill(vg);
}

}  // namespace cloud
