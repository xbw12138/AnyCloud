//
// cloud: video / music playback page (libmpv).
//

#include "cloud/pages/player_page.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include <borealis/core/thread.hpp>
#include <stb_image.h>

#ifdef __SWITCH__
#include <switch.h>
#include <unistd.h>

// Set once while libnx loads the NRO; their difference is the heap ceiling.
// Keep these at global scope: GCC 15 mangles extern "C" variables declared
// inside an anonymous namespace, which breaks the link against libnx.
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
#endif

#include "cloud/drive/listening_store.hpp"
#include "cloud/drive/music_session.hpp"
#include "cloud/drive/playback_store.hpp"
#include "cloud/drive/recent_store.hpp"
#include "cloud/ui/loading_spinner.hpp"
#include "cloud/ui/perf_overlay.hpp"
#include "cloud/util/audio_name.hpp"
#include "cloud/util/error_log.hpp"
#include "cloud/util/trace_log.hpp"
#include "cloud/util/http_headers.hpp"
#include "cloud/util/keep_awake.hpp"
#include "cloud/util/pro_util.hpp"
#include "cloud/util/live_asr.hpp"
#include "cloud/util/media_order.hpp"
#include "cloud/util/music_meta.hpp"
#include "cloud/util/range_relay.hpp"
#include "cloud/util/sub_search.hpp"
#include "cloud/util/text_encoding.hpp"
#include "cpr/async.h"
#include "nxkit/config.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"
#include "nxkit/utils/number_helper.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

using namespace brls::literals;

namespace cloud {

namespace {

/// First UTF-8 character of `text`, used as the disc label glyph.
std::string firstGlyph(const std::string& text) {
    if (text.empty()) return std::string();
    unsigned char lead = (unsigned char)text[0];
    size_t length = lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
    if (length > text.size()) length = 1;
    return text.substr(0, length);
}

}  // namespace

/// NanoVG text measurement for the hand-drawn audio layout.
float audioTextWidth(NVGcontext* vg, const std::string& text, float size) {
    if (text.empty()) return 0.0f;
    nvgFontSize(vg, size);
    float bounds[4];
    nvgTextBounds(vg, 0, 0, text.c_str(), nullptr, bounds);
    return bounds[2] - bounds[0];
}

/// Cuts `text` back on UTF-8 boundaries until it fits `maxWidth` and ends it
/// with an ellipsis: long Chinese titles would otherwise run into the tag.
std::string audioFitText(NVGcontext* vg, const std::string& text, float size,
                         float maxWidth) {
    if (maxWidth <= 0) return "";
    if (audioTextWidth(vg, text, size) <= maxWidth) return text;
    std::string out = text;
    while (!out.empty()) {
        size_t cut = out.size() - 1;
        while (cut > 0 && ((unsigned char)out[cut] & 0xC0) == 0x80) cut--;
        out.erase(cut);
        std::string trimmed = out + "…";
        if (audioTextWidth(vg, trimmed, size) <= maxWidth) return trimmed;
    }
    return "…";
}

/// The bundled fonts only carry a regular face, so the semibold titles of the
/// reference are faked by drawing the same text twice with a hair of offset.
void audioDrawBold(NVGcontext* vg, float x, float y, const std::string& text,
                   float size, NVGcolor color) {
    nvgFontSize(vg, size);
    nvgFillColor(vg, color);
    nvgText(vg, x, y, text.c_str(), nullptr);
    nvgText(vg, x + 0.6f, y, text.c_str(), nullptr);
}

/// Full-screen audio stage, laid out like a widescreen music dashboard: an
/// immersive blue-purple backdrop, a dim spinning record with a thin tonearm on
/// the left and the queue on the right. Everything is painted with NanoVG so
/// the composition never depends on the box layout, and the dark palette stays
/// identical whatever theme the app runs.
class AudioStageView : public brls::View {
public:
    struct Row {
        std::string title;
        std::string artist;
        std::string tag;
    };

    AudioStageView() { this->setFocusable(false); }

    void setQueue(std::vector<Row> rows, size_t index) {
        this->rows = std::move(rows);
        this->index = index;
        this->selected = index;
        this->invalidate();
    }

    void setIndex(size_t value) {
        this->index = value;
        this->selected = value;
        this->invalidate();
    }

    /// Row the D-pad is pointing at; A starts it.
    void setSelection(size_t value) {
        if (this->selected == value) return;
        this->selected = value;
        this->invalidate();
    }

    /// Shuffle on/off and loop mode (0 off, 1 one, 2 all) for the header
    /// badges.
    void setModes(bool shuffleValue, int loopValue) {
        if (this->shuffle == shuffleValue && this->loopMode == loopValue)
            return;
        this->shuffle = shuffleValue;
        this->loopMode = loopValue;
        this->invalidate();
    }

    void setGlyph(std::string value) {
        this->glyph = std::move(value);
        this->invalidate();
    }

    void setPlaying(bool value) {
        if (this->playing == value) return;
        this->playing = value;
        this->invalidate();
    }

    void setProgress(double elapsed, double duration) {
        if (elapsed == this->elapsed && duration == this->duration) return;
        this->elapsed = elapsed;
        this->duration = duration;
        this->invalidate();
    }

    void setStatus(std::string value) {
        if (value == this->status) return;
        this->status = std::move(value);
        this->invalidate();
    }

    void setHint(std::string value) { this->hint = std::move(value); }

    struct LyricLine {
        double time = 0;
        std::string text;
    };

    /// Synced lyrics from LRCLIB; an empty string clears them.
    void setLyrics(const std::string& lrc) {
        this->lyrics.clear();
        if (!lrc.empty()) parseLrc(lrc, this->lyrics);
        this->invalidate();
    }

    /// Track text around the record: title / artist under it, the album above
    /// and one technical line (codec, sample rate, bitrate, size) below.
    /// `loaded=false` only shows what the file name already tells us; the
    /// technical line and the store lookup arrive later.
    void setTrackInfo(std::string titleValue, std::string artistValue,
                      std::string albumValue, std::string detailValue,
                      bool loaded = true) {
        this->trackTitle = std::move(titleValue);
        this->trackArtist = std::move(artistValue);
        this->album = std::move(albumValue);
        this->detail = std::move(detailValue);
        this->hasTrackInfo = true;
        this->detailsLoaded = loaded;
        this->invalidate();
    }

    /// Store lookup finished: fill the gaps the tags left and paint the cover
    /// inside the record label.
    void applyMeta(const std::string& albumValue, const std::string& year,
                   const std::string& coverPathValue) {
        if (!albumValue.empty() &&
            this->album.find(albumValue) == std::string::npos) {
            this->album = albumValue;
            if (!year.empty()) this->album += "  ·  " + year;
        } else if (!year.empty() &&
                   this->album.find(year) == std::string::npos) {
            this->album += (this->album.empty() ? "" : "  ·  ") + year;
        }
        if (!coverPathValue.empty()) this->coverPath = coverPathValue;
        this->invalidate();
    }

    /// A new file starts before its metadata is read.
    void resetTrackInfo() {
        this->coverPath.clear();
        this->detailsLoaded = false;
        this->album.clear();
        this->detail.clear();
        this->lyrics.clear();
        this->invalidate();
    }

    bool hasDetails() const { return this->detailsLoaded; }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (width <= 0 || height <= 0) return;
        nvgFontFaceId(vg, brls::Application::getDefaultFont());
        this->drawBackdrop(vg, x, y, width, height);
        this->drawDisc(vg, x, y, width, height);
        this->drawTrackInfo(vg, x, y, width, height);
        this->drawSpectrum(vg, x, y, width, height);
        this->drawQueue(vg, x, y, width, height);
        this->drawFooter(vg, x, y, width, height);
    }

private:
    static std::string timeText(double seconds) {
        if (seconds < 0) seconds = 0;
        const int total = (int)seconds;
        char buf[16];
        snprintf(buf, sizeof(buf), "%02d:%02d", total / 60, total % 60);
        return buf;
    }

    /// 20x20 average of the cover, uploaded once and stretched across the
    /// stage: the GPU's bilinear filter turns it into a soft frosted backdrop.
    int buildBlurTexture(NVGcontext* vg, const std::string& path) {
        int width = 0, height = 0, channels = 0;
        stbi_uc* pixels =
            stbi_load(path.c_str(), &width, &height, &channels, 3);
        if (!pixels || width <= 0 || height <= 0) {
            if (pixels) stbi_image_free(pixels);
            return 0;
        }

        const int size = 20;
        std::vector<unsigned char> rgba(size * size * 4);
        for (int y = 0; y < size; y++) {
            for (int x = 0; x < size; x++) {
                const int x0 = x * width / size;
                const int y0 = y * height / size;
                int x1 = (x + 1) * width / size;
                int y1 = (y + 1) * height / size;
                if (x1 <= x0) x1 = x0 + 1;
                if (y1 <= y0) y1 = y0 + 1;
                unsigned sum[3] = {0, 0, 0};
                unsigned count = 0;
                for (int sy = y0; sy < y1; sy++) {
                    for (int sx = x0; sx < x1; sx++) {
                        const unsigned char* p =
                            pixels + ((size_t)sy * width + sx) * 3;
                        sum[0] += p[0];
                        sum[1] += p[1];
                        sum[2] += p[2];
                        count++;
                    }
                }
                if (count == 0) count = 1;
                unsigned char* out = &rgba[((size_t)y * size + x) * 4];
                out[0] = (unsigned char)(sum[0] / count);
                out[1] = (unsigned char)(sum[1] / count);
                out[2] = (unsigned char)(sum[2] / count);
                out[3] = 255;
            }
        }
        stbi_image_free(pixels);
        return nvgCreateImageRGBA(vg, size, size, 0, rgba.data());
    }

    /// Diagonal blue-grey to deep purple, a cool wash in the upper left, a
    /// purple haze in the lower right and a vignette: at first glance the
    /// layers read like a blurred, frosted cover.
    void drawBackdrop(NVGcontext* vg, float x, float y, float width,
                      float height) {
        NVGpaint base = nvgLinearGradient(vg, x, y, x + width, y + height,
                                          nvgRGB(46, 58, 84),
                                          nvgRGB(36, 27, 50));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, base);
        nvgFill(vg);

        // Frosted cover behind everything: a 20x20 downsample stretched over
        // the whole page reads as a heavy blur without any shader work.
        if (!this->coverPath.empty()) {
            if (this->blurLoaded != this->coverPath) {
                if (this->blurImage > 0)
                    nvgDeleteImage(vg, this->blurImage);
                this->blurImage = this->buildBlurTexture(vg, this->coverPath);
                this->blurLoaded = this->coverPath;
            }
            if (this->blurImage > 0) {
                NVGpaint frosted = nvgImagePattern(vg, x, y, width, height,
                                                   0.0f, this->blurImage, 0.6f);
                nvgBeginPath(vg);
                nvgRect(vg, x, y, width, height);
                nvgFillPaint(vg, frosted);
                nvgFill(vg);
                // Flat dark wash: keeps the queue and the labels readable on
                // covers that are bright.
                nvgBeginPath(vg);
                nvgRect(vg, x, y, width, height);
                nvgFillColor(vg, nvgRGBA(9, 10, 18, 158));
                nvgFill(vg);
            }
        }

        NVGpaint cool = nvgRadialGradient(
            vg, x + width * 0.14f, y + height * 0.08f, 0.0f, width * 0.72f,
            nvgRGBA(118, 143, 188, 100), nvgRGBA(118, 143, 188, 0));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, cool);
        nvgFill(vg);

        NVGpaint purple = nvgRadialGradient(
            vg, x + width * 0.88f, y + height * 1.04f, 0.0f, width * 0.70f,
            nvgRGBA(98, 61, 134, 115), nvgRGBA(98, 61, 134, 0));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, purple);
        nvgFill(vg);

        NVGpaint wash = nvgRadialGradient(
            vg, x + width * 0.24f, y + height * 0.52f, 0.0f, width * 0.30f,
            nvgRGBA(255, 255, 255, 16), nvgRGBA(255, 255, 255, 0));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, wash);
        nvgFill(vg);

        NVGpaint vignette = nvgRadialGradient(
            vg, x + width * 0.5f, y + height * 0.5f, height * 0.34f,
            height * 0.98f, nvgRGBA(6, 8, 16, 0), nvgRGBA(6, 8, 16, 118));
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillPaint(vg, vignette);
        nvgFill(vg);
    }

    void drawDisc(NVGcontext* vg, float x, float y, float width,
                  float height) {
        const auto now = std::chrono::steady_clock::now();
        if (this->last.time_since_epoch().count() != 0) {
            double dt =
                std::chrono::duration<double>(now - this->last).count();
            if (dt > 0.25) dt = 0.25;
            if (this->playing) this->angle += (float)(dt * 8.0);
            if (this->angle >= 360.0f) this->angle -= 360.0f;
        }
        this->last = now;

        const float r = height * 0.21f;
        const float cx = x + width * 0.255f;
        const float cy = y + height * 0.428f;

        // Soft warm halo behind the record: the disc itself is solid now, so
        // the glow has to come from outside instead of shining through.
        NVGpaint bloom = nvgRadialGradient(
            vg, cx, cy, r * 0.9f, r * 1.55f, nvgRGBA(255, 122, 92, 30),
            nvgRGBA(255, 122, 92, 0));
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r * 1.55f);
        nvgFillPaint(vg, bloom);
        nvgFill(vg);
        NVGpaint cool = nvgRadialGradient(
            vg, cx, cy, r * 0.75f, r * 1.35f, nvgRGBA(126, 152, 210, 26),
            nvgRGBA(126, 152, 210, 0));
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r * 1.35f);
        nvgFillPaint(vg, cool);
        nvgFill(vg);

        // Contact shadow so the disc sits on the page instead of floating.
        NVGpaint shadow = nvgRadialGradient(
            vg, cx, cy + r * 0.16f, r * 0.55f, r * 1.12f,
            nvgRGBA(4, 5, 10, 150), nvgRGBA(4, 5, 10, 0));
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy + r * 0.16f, r * 1.12f);
        nvgFillPaint(vg, shadow);
        nvgFill(vg);

        // Solid vinyl pressing: a dark slate that stays readable on any
        // backdrop, with a faint light coming from the upper left.
        NVGpaint body = nvgRadialGradient(
            vg, cx - r * 0.32f, cy - r * 0.36f, r * 0.06f, r * 1.18f,
            nvgRGB(38, 41, 49), nvgRGB(8, 9, 13));
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r);
        nvgFillPaint(vg, body);
        nvgFill(vg);

        nvgSave(vg);
        nvgTranslate(vg, cx, cy);
        nvgRotate(vg, NVG_PI / 180.0f * this->angle);

        // Fine concentric grooves: dense, hair-thin and barely there.
        for (int i = 0; i < 52; i++) {
            const float radius = r * (0.40f + 0.0115f * (float)i);
            nvgBeginPath(vg);
            nvgCircle(vg, 0, 0, radius);
            nvgStrokeColor(vg, nvgRGBA(255, 255, 255, i % 4 == 0 ? 13 : 6));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
        }

        // One soft specular band that turns with the record, so the spinning
        // reads even though the grooves are symmetric.
        nvgBeginPath(vg);
        nvgMoveTo(vg, r * 0.16f, -r * 0.12f);
        nvgLineTo(vg, r * 0.98f, -r * 0.42f);
        nvgLineTo(vg, r * 0.98f, -r * 0.14f);
        nvgLineTo(vg, r * 0.16f, r * 0.04f);
        nvgClosePath(vg);
        NVGpaint sweep = nvgLinearGradient(vg, r * 0.2f, 0.0f, r, 0.0f,
                                           nvgRGBA(255, 255, 255, 26),
                                           nvgRGBA(255, 255, 255, 0));
        nvgFillPaint(vg, sweep);
        nvgFill(vg);
        nvgRestore(vg);

        // Centre label: the scraped cover when there is one, otherwise the
        // warm press label with the title glyph. The cover turns with the
        // record, exactly like a printed label.
        const float labelR = r * 0.40f;
        bool coverPainted = false;
        if (!this->coverPath.empty()) {
            if (this->loadedCover != this->coverPath) {
                if (this->coverImage > 0)
                    nvgDeleteImage(vg, this->coverImage);
                this->coverImage =
                    nvgCreateImage(vg, this->coverPath.c_str(), 0);
                this->loadedCover = this->coverPath;
            }
            if (this->coverImage > 0) {
                nvgSave(vg);
                nvgTranslate(vg, cx, cy);
                nvgRotate(vg, NVG_PI / 180.0f * this->angle);
                NVGpaint cover = nvgImagePattern(
                    vg, -labelR, -labelR, labelR * 2.0f, labelR * 2.0f, 0.0f,
                    this->coverImage, 1.0f);
                nvgBeginPath(vg);
                nvgCircle(vg, 0, 0, labelR);
                nvgFillPaint(vg, cover);
                nvgFill(vg);
                // Vignette: a bright cover would otherwise read as a white
                // sticker glued onto the black disc.
                NVGpaint shade = nvgRadialGradient(
                    vg, 0, 0, labelR * 0.55f, labelR, nvgRGBA(0, 0, 0, 0),
                    nvgRGBA(0, 0, 0, 118));
                nvgBeginPath(vg);
                nvgCircle(vg, 0, 0, labelR);
                nvgFillPaint(vg, shade);
                nvgFill(vg);
                nvgRestore(vg);
                coverPainted = true;
            }
        }

        if (!coverPainted) {
            NVGpaint label = nvgRadialGradient(
                vg, cx - labelR * 0.35f, cy - labelR * 0.42f, labelR * 0.1f,
                labelR * 1.15f, nvgRGB(255, 132, 96), nvgRGB(206, 62, 38));
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, labelR);
            nvgFillPaint(vg, label);
            nvgFill(vg);
        }

        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, labelR);
        nvgStrokeColor(vg, nvgRGBA(255, 236, 226, 74));
        nvgStrokeWidth(vg, 1.2f);
        nvgStroke(vg);

        if (!coverPainted && !this->glyph.empty() && this->playing) {
            nvgFontSize(vg, labelR * 0.92f);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 228));
            nvgText(vg, cx, cy + labelR * 0.03f, this->glyph.c_str(), nullptr);
        }

        // Spindle hole.
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r * 0.026f);
        nvgFillColor(vg, nvgRGB(12, 13, 18));
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r * 0.026f);
        nvgStrokeColor(vg, nvgRGBA(255, 255, 255, 40));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);

        // Outer rim: a hairline plus a soft inner bevel.
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r);
        nvgStrokeColor(vg, nvgRGBA(255, 255, 255, 34));
        nvgStrokeWidth(vg, 1.4f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r - 1.6f);
        nvgStrokeColor(vg, nvgRGBA(0, 0, 0, 120));
        nvgStrokeWidth(vg, 2.0f);
        nvgStroke(vg);

        // Glassy highlight over the upper-left quadrant.
        NVGpaint sheen = nvgRadialGradient(
            vg, cx - r * 0.38f, cy - r * 0.44f, 1.0f, r * 0.85f,
            nvgRGBA(255, 255, 255, 24), nvgRGBA(255, 255, 255, 0));
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r);
        nvgFillPaint(vg, sheen);
        nvgFill(vg);

        if (this->playing) return;

        // Paused: dim the label and put a play triangle over it.
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, labelR);
        nvgFillColor(vg, nvgRGBA(6, 7, 12, 148));
        nvgFill(vg);
        const float s = labelR * 0.36f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - s * 0.52f, cy - s);
        nvgLineTo(vg, cx + s * 1.02f, cy);
        nvgLineTo(vg, cx - s * 0.52f, cy + s);
        nvgClosePath(vg);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 224));
        nvgFill(vg);
    }

    /// Beat-driven bar meter pinned to the bottom edge of the page. There is
    /// no PCM tap here, so the heights are a smooth pseudo-spectrum keyed off
    /// the clock: it dances while the track plays and settles flat when paused.
    void drawSpectrum(NVGcontext* vg, float x, float y, float width,
                      float height) {
        const int bars = 96;
        const float barWidth = 3.0f;
        const float left = x + width * 0.06f;
        const float totalWidth = width * 0.88f;
        const float gap = (totalWidth - bars * barWidth) / (float)(bars - 1);
        if (gap <= 0.0f) return;
        const float baseline = y + height * 0.996f;
        const float maxHeight = height * 0.024f;

        const double phase =
            (double)std::chrono::steady_clock::now().time_since_epoch().count() /
            1000000000.0;

        for (int i = 0; i < bars; i++) {
            const float t = (float)i / (float)(bars - 1);
            const float envelope = 0.30f + 0.70f * std::sin(t * NVG_PI);
            float level = 0.18f;
            if (this->playing) {
                const float a =
                    0.5f + 0.5f * (float)std::sin(phase * 2.6 + i * 0.42);
                const float b = 0.5f +
                                0.5f * (float)std::sin(phase * 1.5 + i * 0.23 +
                                                       1.3);
                level = 0.18f + 0.82f * (a * 0.62f + b * 0.38f);
            }
            float barHeight = maxHeight * envelope * level;
            if (barHeight < 2.0f) barHeight = 2.0f;

            const float fade = 0.35f + 0.65f * std::sin(t * NVG_PI);
            nvgBeginPath(vg);
            nvgRect(vg, left + i * (barWidth + gap), baseline - barHeight,
                    barWidth, barHeight);
            nvgFillColor(vg, i % 9 == 0
                                 ? nvgRGBA(255, 132, 96,
                                           (unsigned char)(178 * fade))
                                 : nvgRGBA(255, 255, 255,
                                           (unsigned char)(124 * fade)));
            nvgFill(vg);
        }
    }

    /// Text around the record: the album above it, then title, artist and one
    /// technical line underneath. Without these the left column was just a
    /// disc floating in empty space.
    void drawTrackInfo(NVGcontext* vg, float x, float y, float width,
                       float height) {
        if (!this->hasTrackInfo) return;
        const float cx = x + width * 0.255f;
        const float columnW = width * 0.40f;

        const std::string albumText =
            audioFitText(vg, this->album, 15.0f, columnW);
        if (!albumText.empty()) {
            this->centerText(vg, albumText, 15.0f, cx, y + height * 0.168f,
                             nvgRGBA(255, 255, 255, 132), false);
        }

        const std::string titleText =
            audioFitText(vg, this->trackTitle, 25.0f, columnW);
        if (!titleText.empty()) {
            this->centerText(vg, titleText, 25.0f, cx, y + height * 0.674f,
                             nvgRGBA(255, 255, 255, 242), true);
        }

        const std::string artistText =
            audioFitText(vg, this->trackArtist, 14.5f, columnW);
        if (!artistText.empty()) {
            this->centerText(vg, artistText, 14.5f, cx, y + height * 0.708f,
                             nvgRGBA(255, 255, 255, 152), false);
        }

        const std::string detailText =
            audioFitText(vg, this->detail, 12.5f, columnW);
        if (!detailText.empty()) {
            this->centerText(vg, detailText, 12.5f, cx, y + height * 0.741f,
                             nvgRGBA(255, 255, 255, 106), false);
        }
    }

    void centerText(NVGcontext* vg, const std::string& text, float size,
                    float cx, float cy, NVGcolor color, bool bold) {
        const float w = audioTextWidth(vg, text, size) + (bold ? 0.6f : 0.0f);
        const float left = cx - w * 0.5f;
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        if (bold) {
            audioDrawBold(vg, left, cy, text, size, color);
            return;
        }
        nvgFontSize(vg, size);
        nvgFillColor(vg, color);
        nvgText(vg, left, cy, text.c_str(), nullptr);
    }

    /// Parses "[mm:ss.xx] text" lines; a line may carry several timestamps.
    static void parseLrc(const std::string& lrc,
                         std::vector<LyricLine>& out) {
        size_t pos = 0;
        while (pos < lrc.size()) {
            size_t end = lrc.find('\n', pos);
            std::string line = lrc.substr(
                pos, end == std::string::npos ? std::string::npos : end - pos);
            pos = (end == std::string::npos) ? lrc.size() : end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();

            std::vector<double> times;
            size_t i = 0;
            while (i < line.size() && line[i] == '[') {
                const size_t close = line.find(']', i);
                if (close == std::string::npos) break;
                const std::string tag = line.substr(i + 1, close - i - 1);
                int minutes = 0;
                double seconds = 0;
                if (sscanf(tag.c_str(), "%d:%lf", &minutes, &seconds) == 2)
                    times.push_back(minutes * 60 + seconds);
                i = close + 1;
            }
            if (times.empty()) continue;

            std::string text = line.substr(i);
            while (!text.empty() && text.front() == ' ') text.erase(0, 1);
            while (!text.empty() &&
                   (text.back() == ' ' || text.back() == '\r'))
                text.pop_back();
            if (text.empty()) continue;
            for (double time : times) out.push_back({time, text});
        }
        std::sort(out.begin(), out.end(),
                  [](const LyricLine& a, const LyricLine& b) {
                      return a.time < b.time;
                  });
    }

    /// Current line plus a dimmed preview of the next one, under the progress
    /// bar where the key hints normally sit.
    void drawLyrics(NVGcontext* vg, float x, float y, float width,
                    float height) {
        if (this->lyrics.empty()) return;
        size_t index = 0;
        for (size_t i = 0; i < this->lyrics.size(); i++) {
            if (this->lyrics[i].time <= this->elapsed + 0.08) index = i;
            else break;
        }
        const float cx = x + width * 0.5f;
        const float maxWidth = width * 0.72f;

        const std::string current =
            audioFitText(vg, this->lyrics[index].text, 16.0f, maxWidth);
        if (!current.empty())
            this->centerText(vg, current, 16.0f, cx, y + height * 0.897f,
                             nvgRGBA(255, 255, 255, 226), false);
        if (index + 1 < this->lyrics.size()) {
            const std::string next =
                audioFitText(vg, this->lyrics[index + 1].text, 13.0f, maxWidth);
            if (!next.empty())
                this->centerText(vg, next, 13.0f, cx, y + height * 0.927f,
                                 nvgRGBA(255, 255, 255, 104), false);
        }
    }

    /// "当前播放 (147)" plus the rows around the selected entry: number, white
    /// title, orange tag, dim artist. The row under the D-pad is highlighted,
    /// the playing row gets a white outline and an animated equalizer.
    void drawQueue(NVGcontext* vg, float x, float y, float width,
                   float height) {
        const float listX = x + width * 0.515f;
        const float listW = width * 0.425f;
        const float headerY = y + height * 0.100f;
        const float rowH = height * 0.0736f;
        const float firstY = y + height * 0.165f;
        const int visible = 10;

        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        const std::string heading = brls::getStr("cloud/player/now_playing");
        audioDrawBold(vg, listX, headerY, heading, 26.0f,
                      nvgRGBA(255, 255, 255, 238));
        const float headingWidth = audioTextWidth(vg, heading, 26.0f) + 0.6f;

        nvgFontSize(vg, 16.0f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 96));
        const std::string count = "(" + std::to_string(this->rows.size()) + ")";
        nvgText(vg, listX + headingWidth + 14.0f, headerY + 1.5f,
                count.c_str(), nullptr);

        // Mode badges on the right of the header: shuffle and loop state.
        float badgeRight = listX + listW;
        auto drawBadge = [&](const std::string& text, NVGcolor fill,
                             NVGcolor color) {
            const float fontSize = 12.0f;
            const float widthOf = audioTextWidth(vg, text, fontSize) + 18.0f;
            badgeRight -= widthOf;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, badgeRight, headerY - 10.5f, widthOf, 21.0f,
                           10.5f);
            nvgFillColor(vg, fill);
            nvgFill(vg);
            nvgFontSize(vg, fontSize);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, color);
            nvgText(vg, badgeRight + widthOf * 0.5f, headerY + 0.5f,
                    text.c_str(), nullptr);
            badgeRight -= 8.0f;
        };
        if (this->loopMode != 0) {
            drawBadge(brls::getStr(this->loopMode == 1
                                       ? "cloud/player/badge_loop_one"
                                       : "cloud/player/badge_loop_all"),
                      nvgRGBA(255, 255, 255, 22),
                      nvgRGBA(255, 255, 255, 190));
        }
        if (this->shuffle) {
            drawBadge("cloud/player/badge_shuffle"_i18n,
                      nvgRGBA(255, 92, 60, 40), nvgRGBA(255, 140, 108, 235));
        }

        if (this->rows.empty()) return;

        // Keep the D-pad selection on the third visible row while scrolling.
        int first = 0;
        if (this->selected > 2) first = (int)this->selected - 2;
        if (first + visible > (int)this->rows.size())
            first = (int)this->rows.size() > visible
                        ? (int)this->rows.size() - visible
                        : 0;

        for (int i = 0; i < visible; i++) {
            const int rowIndex = first + i;
            if (rowIndex >= (int)this->rows.size()) break;
            const Row& row = this->rows[rowIndex];
            const bool current = (size_t)rowIndex == this->index;
            const bool selectedRow = (size_t)rowIndex == this->selected;
            const float yc = firstY + rowH * (float)i;

            if (current) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, listX - 16.0f, yc - rowH * 0.42f,
                               listW + 16.0f, rowH * 0.84f, 9.0f);
                nvgFillColor(vg, nvgRGBA(255, 255, 255, 14));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBA(255, 255, 255, selectedRow ? 235 : 200));
                nvgStrokeWidth(vg, 1.6f);
                nvgStroke(vg);

                // Three little bars where the row number sits: they dance
                // while the track plays and freeze when paused.
                const double phase =
                    (double)std::chrono::steady_clock::now()
                        .time_since_epoch()
                        .count() /
                    1000000000.0;
                const float baseX = listX + 2.0f;
                const float heights[3] = {7.0f, 11.0f, 8.5f};
                for (int b = 0; b < 3; b++) {
                    float h = heights[b];
                    if (this->playing)
                        h += 3.5f * (float)std::sin(phase * 6.0 + b * 1.9);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, baseX + b * 6.0f, yc + 7.0f - h, 4.0f,
                                   h, 2.0f);
                    nvgFillColor(vg, nvgRGBA(255, 84, 112, 255));
                    nvgFill(vg);
                }
            } else {
                if (selectedRow) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, listX - 16.0f, yc - rowH * 0.40f,
                                   listW + 16.0f, rowH * 0.80f, 9.0f);
                    nvgFillColor(vg, nvgRGBA(255, 255, 255, 20));
                    nvgFill(vg);
                }
                nvgFontSize(vg, 15.0f);
                nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
                nvgFillColor(vg, nvgRGBA(255, 255, 255,
                                         selectedRow ? 190 : 105));
                const std::string number = std::to_string(rowIndex + 1);
                nvgText(vg, listX + 24.0f, yc, number.c_str(), nullptr);
            }

            const float titleX = listX + 44.0f;
            const float titleSize = 21.0f;
            const float tagSize = 11.5f;
            const float artistSize = 14.5f;

            const float tagW =
                row.tag.empty() ? 0.0f : audioTextWidth(vg, row.tag, tagSize) + 16.0f;
            const std::string artistText =
                row.artist.empty() ? std::string() : "- " + row.artist;
            const float artistW =
                row.artist.empty()
                    ? 0.0f
                    : audioTextWidth(vg, artistText, artistSize) + 12.0f;
            const float titleMax = listX + listW - titleX - tagW - artistW -
                                   (row.tag.empty() ? 0.0f : 12.0f);
            const std::string title =
                audioFitText(vg, row.title, titleSize, titleMax);

            nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            audioDrawBold(vg, titleX, yc, title, titleSize,
                          nvgRGBA(255, 255, 255,
                                  (current || selectedRow) ? 255 : 222));
            float cursor = titleX + audioTextWidth(vg, title, titleSize) + 0.6f;

            if (!row.tag.empty()) {
                cursor += 12.0f;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, cursor, yc - 9.5f, tagW, 19.0f, 9.5f);
                nvgFillColor(vg, nvgRGBA(255, 92, 60, 34));
                nvgFill(vg);
                nvgFontSize(vg, tagSize);
                nvgFillColor(vg, nvgRGBA(255, 118, 84, 235));
                nvgText(vg, cursor + 8.0f, yc + 0.5f, row.tag.c_str(), nullptr);
                cursor += tagW;
            }

            if (!row.artist.empty()) {
                nvgFontSize(vg, artistSize);
                nvgFillColor(vg, nvgRGBA(255, 255, 255, 110));
                nvgText(vg, cursor + 12.0f, yc + 1.0f, artistText.c_str(),
                        nullptr);
            }
        }
    }

    /// Under the record: transient status, a hairline progress bar with the
    /// elapsed / total times, and the key hints across the bottom.
    void drawFooter(NVGcontext* vg, float x, float y, float width,
                    float height) {
        const float r = height * 0.205f;
        const float cx = x + width * 0.255f;

        if (!this->status.empty()) {
            nvgFontSize(vg, 13.0f);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 148));
            nvgText(vg, cx, y + height * 0.778f, this->status.c_str(), nullptr);
        }

        const float barY = y + height * 0.83f;
        const float half = r * 0.92f;
        nvgFontSize(vg, 12.5f);
        nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 120));
        nvgText(vg, cx - half - 12.0f, barY, timeText(this->elapsed).c_str(),
                nullptr);
        nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        nvgText(vg, cx + half + 12.0f, barY,
                (this->duration > 0 ? timeText(this->duration) : "--:--").c_str(),
                nullptr);

        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - half, barY - 1.5f, half * 2.0f, 3.0f, 1.5f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 32));
        nvgFill(vg);

        if (this->duration > 0) {
            float progress = (float)(this->elapsed / this->duration);
            if (progress < 0) progress = 0;
            if (progress > 1) progress = 1;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - half, barY - 1.5f,
                           std::max(half * 2.0f * progress, 3.0f), 3.0f, 1.5f);
            nvgFillColor(vg, nvgRGBA(255, 120, 88, 220));
            nvgFill(vg);
        }

        if (!this->lyrics.empty()) {
            this->drawLyrics(vg, x, y, width, height);
        } else if (!this->hint.empty()) {
            nvgFontSize(vg, 11.5f);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 74));
            nvgText(vg, x + width * 0.5f, y + height * 0.955f,
                    this->hint.c_str(), nullptr);
        }
    }

    std::vector<Row> rows;
    size_t index = 0;
    size_t selected = 0;
    bool shuffle = false;
    int loopMode = 0;
    std::string glyph;
    std::string status;
    std::string hint;
    std::string trackTitle;
    std::string trackArtist;
    std::string album;
    std::string detail;
    bool hasTrackInfo = false;
    /// Track tags and the store lookup have been read for this file.
    bool detailsLoaded = false;
    /// Scraped cover on the card and its NanoVG texture.
    std::string coverPath;
    std::string loadedCover;
    int coverImage = 0;
    /// Downsampled cover used as the frosted backdrop.
    int blurImage = 0;
    std::string blurLoaded;
    std::vector<LyricLine> lyrics;
    bool playing = true;
    double elapsed = 0;
    double duration = 0;
    float angle = 0.0f;
    std::chrono::steady_clock::time_point last{};
};

namespace {

// Temporary on-device diagnostics, same file the QR view logs to.
void logDebug(const std::string& line) {
#ifdef __SWITCH__
    FILE* file = fopen("sdmc:/switch/nxkit/qr_debug.log", "a");
#else
    FILE* file = fopen("/tmp/qr_debug.log", "a");
#endif
    if (!file) return;
    fprintf(file, "%s\n", line.c_str());
    fclose(file);
}

#ifdef __SWITCH__
/// Console volume, through the same service the quick settings slider uses,
/// so ↑/↓ behave like the system volume keys instead of only scaling mpv.
/// Falls back to silence on failure: the caller then adjusts mpv instead.
class SystemVolumeControl {
public:
    static SystemVolumeControl& instance() {
        static SystemVolumeControl control;
        return control;
    }

    /// True when the console audio service accepted the setup: volume then
    /// lives in the system settings instead of mpv.
    bool available() const { return this->ready; }

    /// Returns the new volume as a percentage, or -1 when the system refused.
    int step(int delta) {        if (!this->ready) return -1;
        AudioTarget target = AudioTarget_Invalid;
        if (R_FAILED(audctlGetActiveOutputTarget(&target)) ||
            target == AudioTarget_Invalid)
            target = AudioTarget_Speaker;

        s32 current = 0;
        s32 low = 0;
        s32 high = 100;
        if (R_FAILED(audctlGetTargetVolume(&current, target)) ||
            R_FAILED(audctlGetTargetVolumeMin(&low)) ||
            R_FAILED(audctlGetTargetVolumeMax(&high)) ||
            high <= low)
            return -1;

        // Step by whole percent of the range so the OSD number matches the
        // slider the user sees in the system menu.
        const int span = (int)(high - low);
        const int stepSize = span >= 20 ? span / 20 : 1;
        int value = (int)current + (delta > 0 ? stepSize : -stepSize);
        if (value < (int)low) value = (int)low;
        if (value > (int)high) value = (int)high;
        if (R_FAILED(audctlSetTargetVolume(target, (s32)value))) return -1;
        return (value - (int)low) * 100 / span;
    }

private:
    SystemVolumeControl() {
        this->ready = R_SUCCEEDED(audctlInitialize());
        logDebug(std::string("player: audctl ") +
                 (this->ready ? "ready" : "unavailable"));
    }

    bool ready = false;
};
#endif

std::string speedText(double speed) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%gx", speed);
    return buf;
}

std::string extensionOf(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext;
}

bool isSubtitleName(const std::string& name) {
    std::string ext = extensionOf(name);
    return ext == "srt" || ext == "ass" || ext == "ssa" || ext == "vtt";
}

/// Name without the extension, lowercased: "Movie.CHS.srt" -> "movie.chs".
std::string stemOf(const std::string& name) {
    size_t slash = name.find_last_of("/\\");
    std::string base =
        slash == std::string::npos ? name : name.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    std::transform(base.begin(), base.end(), base.begin(), ::tolower);
    return base;
}

/// "Movie" matches "Movie.srt", "Movie.chs.srt" and "Movie-简中.ass", but not
/// "Movie2.srt".
bool subtitleMatchesVideo(const std::string& videoStem,
                          const std::string& subName) {
    std::string stem = stemOf(subName);
    if (stem == videoStem) return true;
    if (stem.size() <= videoStem.size()) return false;
    if (stem.compare(0, videoStem.size(), videoStem) != 0) return false;
    char next = stem[videoStem.size()];
    return next == '.' || next == ' ' || next == '-' || next == '_';
}

struct AspectOption {
    /// i18n key, or a literal ratio for the fixed entries.
    const char* label;
    /// mpv `video-aspect-override` value; nullptr means "stretch to fill".
    const char* value;
};

const AspectOption kAspects[] = {
    {"cloud/player/aspect_default", "no"},
    {"16:9", "16:9"},
    {"4:3", "4:3"},
    {"1:1", "1:1"},
    {"21:9", "21:9"},
    {"cloud/player/aspect_stretch", nullptr},
};
const int kAspectCount = (int)(sizeof(kAspects) / sizeof(kAspects[0]));

/// 响度归一目标（LUFS）档位。第一档是关闭，之后是常用三档。
const char* const kLoudnormValues[] = {"", "-23.0", "-18.0", "-16.0"};
const int kLoudnormCount =
    (int)(sizeof(kLoudnormValues) / sizeof(kLoudnormValues[0]));
/// 均衡器预设：全部 0 dB 时显示「平直」，其余按听感命名。
struct EqPreset {
    const char* key;
    int gains[8];
};
const EqPreset kEqPresets[] = {
    {"cloud/player/eq_flat", {0, 0, 0, 0, 0, 0, 0, 0}},
    {"cloud/player/eq_rock", {-4, -2, 0, 2, 4, 5, 5, 4}},
    {"cloud/player/eq_pop", {2, 3, 4, 2, -1, -1, 2, 4}},
    {"cloud/player/eq_classical", {4, 3, 1, 0, -1, 0, 2, 4}},
    {"cloud/player/eq_bass_boost", {6, 5, 3, 1, 0, 0, 0, 0}},
    {"cloud/player/eq_vocal_boost", {-2, -1, 0, 2, 4, 5, 4, 2}},
};
const int kEqPresetCount = (int)(sizeof(kEqPresets) / sizeof(kEqPresets[0]));

std::string aspectLabel(const AspectOption& option) {
    if (strncmp(option.label, "cloud/", 6) == 0)
        return brls::getStr(option.label);
    return option.label;
}

/// 响度归一档位文案：关闭用不带参数的 key，其余带 LUFS 值。
std::string loudnormLabel(int index) {
    if (index <= 0) return brls::getStr("cloud/player/loudnorm_off");
    const char* value = index < kLoudnormCount ? kLoudnormValues[index] : "";
    return brls::getStr("cloud/player/loudnorm_value", value);
}

/// 当前均衡器增益与哪条预设一致，找不到时返回 -1（菜单会显示「自定义」）。
int eqPresetIndex(const std::vector<int>& gains) {
    if (gains.size() < 8) return 0;
    for (int i = 0; i < kEqPresetCount; i++)
        if (std::equal(kEqPresets[i].gains, kEqPresets[i].gains + 8,
                       gains.begin()))
            return i;
    return -1;
}

/// Random generator shared by every shuffle round of the session.
std::mt19937& audioRng() {
    static std::mt19937 rng(
        (unsigned)std::chrono::steady_clock::now().time_since_epoch().count());
    return rng;
}

/// Heap state for the error log: a hardware decoder that keeps failing after
/// several files is usually the process running out of memory rather than an
/// unsupported codec, and the heap only ever grows.
///
/// 不能用 mallinfo()：newlib 的实现不加锁地遍历 malloc 空闲链表，播放时解码
/// 线程正在同时 malloc/free，遍历到一半会踩空指针（真机 Data Abort，栈在
/// __malloc_update_mallinfo）。sbrk(0) 只读堆顶，不做任何遍历。
///
/// 这里曾经给诊断日志留过例外，理由是「每 5 秒才走一次，不会改变崩溃时机」。
/// 2.6.17 真机证伪了它：拖动进度条后解码器要冲掉整条参考帧队列再重建，
/// 那几秒里 malloc/free 最密，UI 线程的 mallinfo() 正好撞在半个链表上，
/// 崩溃栈就是 publishPerfStats -> mallinfo -> __malloc_update_mallinfo。
/// 所以性能浮层与加载日志一律只用 heapText()，UI 线程不再遍历堆。
std::string heapText() {
    const char* begin = fake_heap_start;
    const char* end = fake_heap_end;
    const char* brk = (const char*)sbrk(0);
    const long long committed =
        (begin && brk && brk > begin) ? (long long)(brk - begin) : 0;
    const long long total =
        (begin && end && end > begin) ? (long long)(end - begin) : 0;
    return "committed=" + std::to_string(committed) +
           " total=" + std::to_string(total);
}

/// 4K copy-back 播放到一两分钟后，堆里总有人的越界写把空闲块头踩成垃圾，然后
/// 「下一个调用 malloc 的线程」死在摘链表那一步 —— 受害者换了五六个，肇事者一直
/// 没露面。这里在开播时放一块已知内容的哨兵，每 5 秒校验一次：一旦被踩坏就把
/// 位置与当时的播放进度写进错误日志，把范围缩到两次校验之间。
std::vector<unsigned char> gHeapCanary;
bool gCanaryLogged = false;

void canaryArm() {
    if (gHeapCanary.empty()) gHeapCanary.assign(4096, 0xA5);
}

void canaryCheck(double pos) {
    if (gHeapCanary.empty() || gCanaryLogged) return;
    for (size_t i = 0; i < gHeapCanary.size(); ++i) {
        if (gHeapCanary[i] != 0xA5) {
            gCanaryLogged = true;
            ErrorLog::instance().write(
                "heap: 哨兵在第 " + std::to_string(i) + " 字节被踩坏 pos=" +
                std::to_string((long long)pos) + "s " + heapText());
            return;
        }
    }
}

}  // namespace

void SeekBarView::draw(NVGcontext* vg, float x, float y, float width,
                       float height, brls::Style style,
                       brls::FrameContext* ctx) {
    if (width <= 0 || height <= 0) return;

    const float centerY = y + height * 0.5f;
    const float trackHeight = 5.0f;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, centerY - trackHeight * 0.5f, width, trackHeight,
                   trackHeight * 0.5f);
    nvgFillColor(vg, this->trackColor);
    nvgFill(vg);

    const float filled = width * this->progress;
    if (filled <= 0) return;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, centerY - trackHeight * 0.5f,
                   std::max(filled, trackHeight), trackHeight,
                   trackHeight * 0.5f);
    nvgFillColor(vg, brls::Application::getTheme()["brls/accent"]);
    nvgFill(vg);

    nvgBeginPath(vg);
    nvgCircle(vg, x + filled, centerY, 7.0f);
    nvgFillColor(vg, this->thumbColor);
    nvgFill(vg);
}

/// Bottom-centred live captions for the video page. Painted with NanoVG so it
/// stays above the picture without touching the OSD layout; two lines fit a
/// long Chinese hypothesis, and a dark plate keeps the text readable.
class LiveCaptionView : public brls::View {
public:
    LiveCaptionView() { this->setFocusable(false); }

    void setText(std::string value) {
        if (value == this->text) return;
        this->text = std::move(value);
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (this->text.empty() || width <= 0 || height <= 0) return;

        const float fontSize = 26.0f;
        const float maxWidth = width * 0.78f;
        // draw() runs every frame while a caption is on screen; measuring the
        // glyphs again for an unchanged hypothesis would cost milliseconds.
        if (this->cachedWidth != width || this->cachedText != this->text) {
            this->cachedText = this->text;
            this->cachedWidth = width;
            this->cachedLines = wrap(vg, this->text, fontSize, maxWidth, 2);
            this->cachedTextWidth = 0;
            for (const auto& line : this->cachedLines)
                this->cachedTextWidth =
                    std::max(this->cachedTextWidth,
                             audioTextWidth(vg, line, fontSize));
        }
        const std::vector<std::string>& lines = this->cachedLines;
        if (lines.empty()) return;

        const float lineHeight = fontSize * 1.32f;
        const float blockHeight = lineHeight * lines.size();
        const float bottom = y + height * 0.865f;
        const float top = bottom - blockHeight;

        const float textWidth = this->cachedTextWidth;
        const float padX = 18.0f;
        const float padY = 9.0f;

        nvgFontFaceId(vg, brls::Application::getDefaultFont());
        nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

        nvgBeginPath(vg);
        nvgRoundedRect(vg, x + width * 0.5f -
                               (std::min(textWidth, maxWidth) + padX * 2) * 0.5f,
                       top - padY, std::min(textWidth, maxWidth) + padX * 2,
                       blockHeight + padY * 2, 10.0f);
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 150));
        nvgFill(vg);

        for (size_t i = 0; i < lines.size(); i++) {
            const float lineY = top + lineHeight * (i + 0.5f);
            nvgFontSize(vg, fontSize);
            nvgFillColor(vg, nvgRGBA(0, 0, 0, 190));
            nvgText(vg, x + width * 0.5f + 1.0f, lineY + 1.0f,
                    lines[i].c_str(), nullptr);
            nvgFillColor(vg, nvgRGBA(255, 255, 255, 245));
            nvgText(vg, x + width * 0.5f, lineY, lines[i].c_str(), nullptr);
        }
    }

private:
    std::string cachedText;
    std::vector<std::string> cachedLines;
    float cachedWidth = -1.0f;
    float cachedTextWidth = 0.0f;

    /// Greedy UTF-8 wrap that keeps at most `maxLines` lines; the last line is
    /// ellipsized when the hypothesis is longer than the plate.
    static std::vector<std::string> wrap(NVGcontext* vg,
                                         const std::string& text, float size,
                                         float maxWidth, int maxLines) {
        std::vector<std::string> lines;
        std::string line;
        size_t i = 0;
        while (i < text.size()) {
            const unsigned char lead = (unsigned char)text[i];
            size_t length =
                lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
            if (i + length > text.size()) length = 1;
            const std::string glyph = text.substr(i, length);
            const std::string next = line + glyph;
            if (!line.empty() &&
                audioTextWidth(vg, next, size) > maxWidth) {
                lines.push_back(line);
                line.clear();
                if ((int)lines.size() == maxLines - 1) {
                    line = audioFitText(vg, text.substr(i), size, maxWidth);
                    i = text.size();
                    break;
                }
                continue;
            }
            line = next;
            i += length;
        }
        if (!line.empty()) lines.push_back(line);
        return lines;
    }

    std::string text;
};

PlayerPage::PlayerPage(std::shared_ptr<DriveProvider> provider,
                       std::vector<DriveFile> playlist, size_t index,
                       bool isAudio, bool resumeInPlace)
    : provider(std::move(provider)),
      isAudio(isAudio),
      playlist(std::move(playlist)),
      playlistIndex(index),
      resumeInPlace(resumeInPlace) {
    if (this->playlist.empty()) this->playlist.push_back(DriveFile{});
    if (this->playlistIndex >= this->playlist.size())
        this->playlistIndex = this->playlist.size() - 1;
    this->file = this->playlist[this->playlistIndex];
    // Only a queue that parsed into distinct episode numbers gets numbered in
    // the UI; anything else keeps plain names.
    this->episodeQueue = !this->isAudio && playlistHasEpisodes(this->playlist);
    this->updateEpisodeInfo();
    logDebug("player: open '" + this->file.name + "' idx=" +
             std::to_string(this->playlistIndex) + "/" +
             std::to_string(this->playlist.size()) +
             (this->isAudio ? " audio" : " video"));

    this->setAxis(brls::Axis::COLUMN);
    this->setGrow(1);
    // Take focus (and hide the highlight box) so the file list cell that
    // opened us does not keep drawing its focus ring over the video.
    this->setFocusable(true);
    this->setHideHighlight(true);

#ifdef __SWITCH__
    // Report the console as playing media, otherwise the screen dims and the
    // system sleep timer eventually kicks in while the video keeps playing.
    cloud::keepAwake("player");
    // 音频页打开即把模块的播放收回来：app 与模块各占一条音频输出，两边同时
    // 出声会打架。用户回到播放页，就是要在这里听。
    if (this->isAudio && cloud::proModulePlaysAudio())
        cloud::proSendCommand("stop");
#endif

#ifdef NXKIT_WITH_MPV
    this->mpvAvailable = true;
#endif
    // Continue where the previous session stopped.
    this->resumePosition = PlaybackStore::instance().position(this->file.id);
    this->resumeTarget = this->resumePosition;
    this->loadPlaybackSettings();

    if (this->isAudio) {
        // The stage covers the whole page and paints its own dark blue-purple
        // backdrop, the record and the queue. Absolute NanoVG painting keeps
        // the composition independent of the box layout and of the app theme.
        this->setAxis(brls::Axis::COLUMN);
        this->setAlignItems(brls::AlignItems::STRETCH);
        this->setBackgroundColor(nvgRGBA(0, 0, 0, 0));

        std::vector<AudioStageView::Row> rows;
        rows.reserve(this->playlist.size());
        for (const auto& entry : this->playlist) {
            AudioName name = describeAudio(entry.name);
            rows.push_back({name.title, name.artist, name.tag});
        }
        AudioName current = describeAudio(this->file.name);

        this->stage = new AudioStageView();
        this->stage->setGrow(1);
        this->stage->setQueue(std::move(rows), this->playlistIndex);
        this->stage->setGlyph(firstGlyph(current.title));
        this->stage->setTrackInfo(current.title, current.artist,
                                  std::string(), std::string(), false);
        this->stage->setHint(this->showKeyHint
                                 ? "cloud/player/hint_audio"_i18n
                                 : std::string());
        this->stage->setModes(this->shuffle, (int)this->loopMode);
        this->stage->setStatus("cloud/player/loading"_i18n);
        this->addView(this->stage);

        // Publish the track so the shell can show its "now playing" overlay
        // once this page is closed.
        MusicSession::instance().attach();
        MusicSession::instance().setTrack(current.title, current.artist,
                                          this->provider, this->playlist,
                                          this->playlistIndex);
        if (this->resumeInPlace) {
            // mpv keeps playing this track: no seek, the queue cursor starts
            // on the row that is actually running.
            this->resumePosition = 0;
            this->selectedIndex = this->playlistIndex;
        }
    } else {
        // A video replaces whatever music was playing in the background.
        MusicSession::instance().clear();
        // 这里不能设底色：Box::draw 在 mpv.draw() 之后跑，不透明的黑底会把
        // 画面整个盖掉。加载期的黑由 MPVCore 建好 FBO 时清一次黑来保证。
        // Clean overlay without any dark gradient: only the title at the top,
        // the progress bar pinned to the bottom edge and a small status / key
        // line above it, so the picture stays untouched.
        this->osdPanel = new brls::Box(brls::Axis::COLUMN);
        this->osdPanel->setGrow(1);
        this->osdPanel->setJustifyContent(brls::JustifyContent::SPACE_BETWEEN);
        this->osdPanel->setAlignItems(brls::AlignItems::STRETCH);
        this->osdPanel->setPadding(26, 44, 22, 44);

        this->osdName = new brls::Label();
        this->osdName->setText(this->file.name);
        this->osdName->setFontSize(26);
        this->osdName->setSingleLine(true);
        this->osdName->setTextColor(nvgRGBA(255, 255, 255, 255));
        this->osdPanel->addView(this->osdName);

        brls::Box* bottom = new brls::Box(brls::Axis::COLUMN);
        bottom->setAlignItems(brls::AlignItems::STRETCH);

        this->metaLabel = new brls::Label();
        this->metaLabel->setFontSize(15);
        this->metaLabel->setSingleLine(true);
        this->metaLabel->setTextColor(nvgRGBA(255, 255, 255, 185));
        bottom->addView(this->metaLabel);

        this->hintLabel = new brls::Label();
        this->hintLabel->setFontSize(13);
        this->hintLabel->setMarginTop(4);
        this->hintLabel->setSingleLine(true);
        this->hintLabel->setTextColor(nvgRGBA(255, 255, 255, 145));
        this->hintLabel->setText(this->showKeyHint
                                     ? (this->liveChannelSwitch
                                            ? "cloud/tv/hint"_i18n
                                            : "cloud/player/hint_video"_i18n)
                                     : std::string());
        bottom->addView(this->hintLabel);

        brls::Box* progressRow = new brls::Box(brls::Axis::ROW);
        progressRow->setAlignItems(brls::AlignItems::CENTER);
        progressRow->setMarginTop(10);

        this->elapsedLabel = new brls::Label();
        this->elapsedLabel->setFontSize(16);
        this->elapsedLabel->setTextColor(nvgRGBA(255, 255, 255, 225));
        this->elapsedLabel->setText("00:00");
        progressRow->addView(this->elapsedLabel);

        this->seekBar = new SeekBarView();
        this->seekBar->setGrow(1);
        this->seekBar->setHeight(18);
        this->seekBar->setMargins(0, 14, 0, 14);
        progressRow->addView(this->seekBar);

        this->durationLabel = new brls::Label();
        this->durationLabel->setFontSize(16);
        this->durationLabel->setTextColor(nvgRGBA(255, 255, 255, 225));
        this->durationLabel->setText("--:--");
        progressRow->addView(this->durationLabel);

        bottom->addView(progressRow);
        this->osdPanel->addView(bottom);

        this->osdPanel->setVisibility(brls::Visibility::GONE);
        this->addView(this->osdPanel);

        // Absolute and centred so it never touches the OSD layout, and hidden
        // as soon as the status line leaves the "loading" text.
        this->spinner = new LoadingSpinner();
        static_cast<LoadingSpinner*>(this->spinner)
            ->setCaption("cloud/player/loading"_i18n);
        this->spinner->setPositionType(brls::PositionType::ABSOLUTE);
        this->spinner->setPositionLeftPercentage(50);
        this->spinner->setPositionTopPercentage(50);
        this->spinner->setTranslationX(-42);
        this->spinner->setTranslationY(-42);
        this->spinner->setVisibility(brls::Visibility::GONE);
        this->addView(this->spinner);

        // Live captions sit above the picture and ignore input; they draw
        // nothing until Vosk reports a hypothesis.
        this->captionView = new LiveCaptionView();
        this->captionView->setPositionType(brls::PositionType::ABSOLUTE);
        this->captionView->setPositionLeft(0);
        this->captionView->setPositionTop(0);
        this->captionView->setWidthPercentage(100);
        this->captionView->setHeightPercentage(100);
        this->addView(this->captionView);

        // End-of-file card: absolute, bottom right and never focusable, so the
        // picture keeps the whole screen and the D-pad stays with the page.
        this->nextPanel = new brls::Box(brls::Axis::COLUMN);
        this->nextPanel->setPositionType(brls::PositionType::ABSOLUTE);
        this->nextPanel->setPositionRight(44);
        this->nextPanel->setPositionBottom(112);
        this->nextPanel->setWidth(430);
        this->nextPanel->setPadding(16, 24, 16, 24);
        this->nextPanel->setCornerRadius(14);
        this->nextPanel->setBackgroundColor(nvgRGBA(0, 0, 0, 205));
        this->nextPanel->setFocusable(false);
        this->nextPanel->setVisibility(brls::Visibility::GONE);

        this->nextNameLabel = new brls::Label();
        this->nextNameLabel->setFontSize(18);
        this->nextNameLabel->setSingleLine(true);
        this->nextNameLabel->setTextColor(nvgRGBA(255, 255, 255, 255));
        this->nextPanel->addView(this->nextNameLabel);

        this->nextCountLabel = new brls::Label();
        this->nextCountLabel->setFontSize(13);
        this->nextCountLabel->setMarginTop(6);
        this->nextCountLabel->setSingleLine(true);
        this->nextCountLabel->setTextColor(nvgRGBA(255, 255, 255, 165));
        this->nextPanel->addView(this->nextCountLabel);

        this->addView(this->nextPanel);
    }

    attachPerfOverlay(this);

#ifdef NXKIT_WITH_MPV
    // A: pause / resume. Left/Right: seek. B: exit.
    this->registerAction(
        "", brls::BUTTON_A,
        [this](brls::View*) -> bool {
            // The "即将播放" card is waiting: A starts the next entry at once.
            if (this->waitingNext) {
                this->cancelNextCountdown();
                this->playNextEntry();
                return true;
            }
            // Audio: A starts the row the D-pad points at; on the playing row
            // it toggles pause like everywhere else.
            if (this->isAudio && this->selectedIndex != this->playlistIndex) {
                this->playAt(this->selectedIndex);
                return true;
            }
            auto& mpv = nxkit::MPVCore::instance();
            if (mpv.isPaused())
                mpv.resume();
            else
                mpv.pause();
            this->updateOsd();
            // Keep the OSD on screen while paused, fade it once playing.
            this->showOsd(!mpv.isPaused());
            return true;
        },
        true);
    this->registerAction(
        "", brls::BUTTON_LEFT,
        [this](brls::View*) -> bool {
            this->switchLiveChannel(-1);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_RIGHT,
        [this](brls::View*) -> bool {
            this->switchLiveChannel(1);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_DOWN,
        [this](brls::View*) -> bool {
            if (this->isAudio)
                this->moveSelection(1);
            else
                this->adjustVolume(-5);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_UP,
        [this](brls::View*) -> bool {
            if (this->isAudio)
                this->moveSelection(-1);
            else
                this->adjustVolume(5);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_B,
        [this](brls::View*) -> bool {
            // While the countdown runs B only stops it: the player stays open
            // on the last frame.
            if (this->waitingNext) {
                this->cancelNextCountdown();
                return true;
            }
            logDebug("player: exit key, back to list");
            // Remember the position before tearing the player down.
            this->savePosition();
            // Music can be left running: the dialog decides whether the stream
            // is handed to the background or stopped with the page.
            if (this->isAudio) {
                this->exitWithChoice();
                return true;
            }
            auto& mpv = nxkit::MPVCore::instance();
            mpv.stop();
            mpv.reset();
            brls::Application::popActivity();
            return true;
        },
        true);

    this->registerAction(
        "cloud/player/prev"_i18n, brls::BUTTON_LB,
        [this](brls::View*) -> bool {
            this->playPreviousManual();
            return true;
        });
    this->registerAction(
        "cloud/player/next"_i18n, brls::BUTTON_RB,
        [this](brls::View*) -> bool {
            this->playNextManual();
            return true;
        });
    // ZL / ZR jump half a minute on video; on the audio page they adjust the
    // volume, since ↑/↓ move the queue there.
    this->registerAction(
        "", brls::BUTTON_LT,
        [this](brls::View*) -> bool {
            if (this->isAudio)
                this->adjustVolume(-5);
            else
                this->seekBy(-30);
            return true;
        },
        true, true);
    this->registerAction(
        "", brls::BUTTON_RT,
        [this](brls::View*) -> bool {
            if (this->isAudio)
                this->adjustVolume(5);
            else
                this->seekBy(30);
            return true;
        },
        true, true);

    if (!this->isAudio) {
        // Y opens the playlist too: quality and tracks now live in the X
        // settings menu. On the TV page the playlist holds a single channel,
        // so Y opens the channel list instead (电视家: menu -> channel list).
        this->registerAction(
            "cloud/player/playlist"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->showOsd();
                if (this->liveChannelList) {
                    this->liveChannelList();
                    return true;
                }
                this->showPlaylistMenu();
                return true;
            });
    } else {
        // Audio: Y toggles shuffle.
        this->registerAction(
            "cloud/player/shuffle"_i18n, brls::BUTTON_Y,
            [this](brls::View*) -> bool {
                this->toggleShuffle();
                return true;
            });
    }

    // X opens one settings menu for speed, aspect, loop mode and the sleep
    // timer; works for audio too. PLUS opens the online subtitle search.
    this->registerAction(
        "cloud/player/menu"_i18n, brls::BUTTON_X,
        [this](brls::View*) -> bool {
            this->showOsd();
            this->showSettingsMenu();
            return true;
        });
    this->registerAction(
        "cloud/player/sub_search"_i18n, brls::BUTTON_START,
        [this](brls::View*) -> bool {
            this->showSubSearchMenu();
            return true;
        });

    this->eventSub = nxkit::MPVCore::instance().getEvent()->subscribe(
        [this, alive = this->alive](nxkit::MpvEventEnum event) {
            brls::sync([this, alive, event] {
                if (!*alive) return;
                this->onMpvEvent((int)event);
            });
        });
#endif

    TraceLog::instance().add("player: ctor -> play");
    this->play();
    TraceLog::instance().add("player: ctor done");
}

PlayerPage::~PlayerPage() {
    logDebug("player: destroy '" + this->file.name + "'");
    ErrorLog::instance().write("player: close heap " + heapText());
    *this->alive = false;
    this->stopLiveSubtitles();
    this->cancelNextCountdown();
    this->cancelLoadingWatchdog();
    if (this->osdTimer) {
        brls::cancelDelay(this->osdTimer);
        this->osdTimer = 0;
    }
    if (this->volumeTimer) {
        brls::cancelDelay(this->volumeTimer);
        this->volumeTimer = 0;
    }
    this->cancelSleepTimer();
    this->savePosition();
#ifdef __SWITCH__
    cloud::releaseAwake("player");
#endif
    if (this->isAudio) {
#ifdef NXKIT_WITH_MPV
        // The page can close in three ways: the queue ran out (nothing left to
        // play), the user picked "stop" in the exit dialog, or a track is still
        // running. Only the last one is handed to the background, so a finished
        // track never leaves a "now playing" overlay behind.
        const bool finished = this->playbackEnded || this->stopOnExit ||
                              nxkit::MPVCore::instance().isStopped();
        if (finished) {
            if (this->stopOnExit) {
                nxkit::MPVCore::instance().stop();
                nxkit::MPVCore::instance().reset();
            }
            MusicSession::instance().clear();
        } else if (cloud::proModuleAvailable()) {
            // 交给模块：mpv 停掉，音频输出让给模块，这样按 HOME 之后还在放。
            // 代价是循环与随机播放留在这里，模块只按列表顺序走。
            nxkit::MPVCore::instance().stop();
            MusicSession::instance().clear();
            this->handOverMusicToModule();
        } else {
            MusicSession::instance().background(this->shuffle,
                                                (int)this->loopMode);
        }
#else
        MusicSession::instance().clear();
#endif
    }
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    mpv.getEvent()->unsubscribe(this->eventSub);
    // Both streams publish decoder stats; drop them when the page goes away so
    // the global HUD does not keep showing a closed file.
    cloud::clearPlayerPerfStats();
    if (!this->isAudio) {
        // Music keeps playing after the page is closed, so browsing the library
        // does not cut the track. Anything that starts a new stream replaces it.
        mpv.stop();
        // 4K 的拷贝解码还在写帧时就把渲染目标清掉，解码线程会在
        // ff_nvtegra_wait_decode / av_nvtegra_dfs_update 里踩空崩溃（真机复现
        // 过）。给核心线程一点时间真正停下来；超时就照旧继续，不卡住退出。
        for (int i = 0; i < 20 && !mpv.isStopped(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        mpv.reset();
    }
#endif
}

void PlayerPage::play() {
    if (!this->mpvAvailable) {
        this->setStatus("cloud/player/unavailable"_i18n);
        return;
    }
    // Breadcrumb for the error log: a native crash leaves no other trace, so
    // the last lines tell which provider / container was being opened.
    // (No names: only provider, extension and size.)
    ErrorLog::instance().write(
        "player: open provider=" +
        (this->provider ? this->provider->id() : std::string("none")) +
        " ext=" + extensionOf(this->file.name) +
        " size=" + std::to_string(this->file.size) +
        (this->isAudio ? " audio" : " video"));
    TraceLog::instance().add(std::string("player: play ") +
                             (this->isAudio ? "audio" : "video"));
    this->triedCopyBack = false;
    ErrorLog::instance().write("player: heap " + heapText());
#ifdef NXKIT_WITH_MPV
    if (this->isAudio) {
        // Reopened from the background overlay: mpv is still decoding this
        // track, so taking the stream over avoids the silence of resolving the
        // url and buffering it again. One-shot: switching tracks afterwards
        // has to load the new stream normally.
        if (this->resumeInPlace) {
            this->resumeInPlace = false;
            auto& mpv = nxkit::MPVCore::instance();
            if (!mpv.isStopped()) {
                this->updateOsd();
                return;
            }
        }
        this->playOriginal();
        return;
    }
    // Subtitles live next to the video, fetch the list while the stream is
    // negotiated so both requests run in parallel.
    this->requestSubtitles();
    // Prefer transcoded streams (no special headers required).
    logDebug("player: requesting streams");
    // Switching entries clears the stream list while the previous request may
    // still be in flight. Remember which file this answer belongs to so a late
    // reply can never start the old video again.
    const std::string fileId = this->file.id;
    TraceLog::instance().add("player: request videoStreams");
    this->provider->videoStreams(
        this->file.id,
        [this, alive = this->alive, fileId](
            const std::vector<VideoStream>& streams, const std::string& def,
            const std::string& error) {
            TraceLog::instance().add("player: streams cb -> sync");
            brls::sync([this, alive, fileId, streams, def, error] {
                TraceLog::instance().add("player: streams apply");
                if (!*alive) return;
                if (this->file.id != fileId) return;
                logDebug("player: streams n=" + std::to_string(streams.size()) +
                         " err=" + error);
                TraceLog::instance().add(
                    "player: streams n=" + std::to_string(streams.size()) +
                    " err=" + std::to_string(error.size()));
                if (!error.empty() || streams.empty()) {
                    if (!error.empty())
                        ErrorLog::instance().write(
                            "player: quality list failed provider=" +
                            (this->provider ? this->provider->id()
                                            : std::string("none")) +
                            " error=" + error);
                    this->playOriginal();
                    return;
                }
                this->streams = streams;
                this->streamIndex = 0;
                for (size_t i = 0; i < streams.size(); i++) {
                    if (streams[i].resolution == def) {
                        this->streamIndex = (int)i;
                        break;
                    }
                }
                this->streamDuration =
                    (double)streams[this->streamIndex].duration;
                this->startUrl(streams[this->streamIndex].url,
                               this->provider->playbackHeaders());
            });
        });
#endif
}

void PlayerPage::playOriginal() {
    logDebug("player: requesting download info");
    TraceLog::instance().add("player: playOriginal");
    // The raw link has its own duration; drop any length left by a transcoded
    // stream so the seek bar does not lie.
    this->streamDuration = 0;
    const std::string fileId = this->file.id;
    this->provider->downloadInfo(
        this->file.id,
        [this, alive = this->alive, fileId](
            const std::string& url, const std::string& headers,
            const std::string& error) {
            TraceLog::instance().add("player: downloadInfo cb -> sync");
            brls::sync([this, alive, fileId, url, headers, error] {
                TraceLog::instance().add("player: downloadInfo apply");
                if (!*alive) return;
                if (this->file.id != fileId) return;
                logDebug("player: download info err=" + error +
                         " urlLen=" + std::to_string(url.size()));
                TraceLog::instance().add(
                    "player: link err=" + std::to_string(error.size()) +
                    " urlLen=" + std::to_string(url.size()));
                if (!error.empty() || url.empty()) {
                    ErrorLog::instance().write(
                        "player: playback link failed provider=" +
                        (this->provider ? this->provider->id()
                                        : std::string("none")) +
                        " error=" + error);
                    this->setStatus(
                        error.empty() ? "cloud/player/no_stream"_i18n : error);
                    return;
                }
                // Baidu only serves bounded ranges of up to 4 MiB; ffmpeg
                // opens with `Range: bytes=0-` and gets 403 (31326). Route the
                // link through the local relay, which rewrites each request to
                // a bounded upstream range.
                if (this->provider->kind() == "baidu" &&
                    url.rfind("http", 0) == 0) {
                    const std::string local = RangeRelay::instance().serve(
                        url, headers, this->file.size);
                    if (!local.empty()) {
                        logDebug("player: baidu relay " + local);
                        this->fallbackHeaders.clear();
                        this->triedFallbackHeaders = true;
                        this->startUrl(local, "");
                        return;
                    }
                }
                // Streaming headers differ from download headers for some
                // drives (Baidu's CDN rejects the netdisk UA with 403 but the
                // same link works with a browser identity).
                std::string playback = this->provider->playbackHeaders();
                // Some Baidu CDN nodes still require the account cookie and
                // netdisk UA; keep the download headers as a one-shot retry.
                this->fallbackHeaders =
                    (this->provider->kind() == "baidu" && !headers.empty())
                        ? headers
                        : std::string();
                this->triedFallbackHeaders = false;
                this->startUrl(url, playback.empty() ? headers : playback);
            });
        });
}

bool PlayerPage::playAt(size_t index) {
    if (index >= this->playlist.size()) return false;

    if (this->waitingNext) this->cancelNextCountdown();
    this->playlistIndex = index;
    this->selectedIndex = index;
    // The started track leaves the current shuffle round.
    for (auto it = this->shuffleBag.begin(); it != this->shuffleBag.end();
         ++it) {
        if (*it == index) {
            this->shuffleBag.erase(it);
            break;
        }
    }
    this->file = this->playlist[index];
    // Stamp the drive the file is played from; the player may have been started
    // for a drive that is not the currently active one (recent views).
    if (this->file.providerId.empty() && this->provider) {
        this->file.providerId = this->provider->id();
        this->file.provider = this->provider->name();
    }
    this->updateEpisodeInfo();
    // Local files are opened by path, they cannot be resolved back through a
    // drive later, so they never enter the recent list.
    if (this->provider && this->provider->kind() != "local")
        RecentStore::instance().add(this->file);
    logDebug("player: play index " + std::to_string(index) + " '" +
             this->file.name + "'");

    // Start the entry from scratch: drop everything tied to the previous one
    // so its quality list or resume position cannot leak into it.
    this->resumePosition = PlaybackStore::instance().position(this->file.id);
    this->resumeTarget = this->resumePosition;
    this->streams.clear();
    this->streamIndex = -1;
    this->streamDuration = 0;
    this->lastUrl.clear();
    this->lastHeaders.clear();
    this->fallbackHeaders.clear();
    this->triedFallbackHeaders = false;
    this->triedLocalCache = false;
    this->triedDecoderRestart = false;
    this->decoderRestarts = 0;
    this->statusOverride = false;
    // A new track starts: the page is live again.
    this->playbackEnded = false;
    // Subtitles belong to the video that was playing, not to the new one.
    this->subtitles.clear();
    this->subtitleIndex = -1;
    this->audioTracks.clear();
    this->embeddedSubtitles.clear();
    this->activeSubtitlePath.clear();
    this->pendingSubtitlePath.clear();

    if (this->titleLabel) this->titleLabel->setText(this->file.name);
    if (this->osdName) this->osdName->setText(this->file.name);
    if (this->seekBar) this->seekBar->setProgress(0);
    if (this->elapsedLabel) this->elapsedLabel->setText("00:00");
    if (this->durationLabel) this->durationLabel->setText("--:--");
    if (this->metaLabel) this->metaLabel->setText("");
    if (this->stage) {
        AudioName info = describeAudio(this->file.name);
        this->resolvedTitle.clear();
        this->resolvedArtist.clear();
        this->stage->setIndex(index);
        this->stage->setGlyph(firstGlyph(info.title));
        this->stage->resetTrackInfo();
        this->stage->setTrackInfo(info.title, info.artist, std::string(),
                                  std::string(), false);
        this->stage->setProgress(0, 0);
    }
    if (this->isAudio) {
        AudioName info = describeAudio(this->file.name);
        MusicSession::instance().setTrack(info.title, info.artist,
                                          this->provider, this->playlist,
                                          index);
    }
    this->setStatus("cloud/player/loading"_i18n);
    // Keep the bottom panel hidden until the viewer asks for it: showing it
    // here made it flash on every entry.
    if (this->osdPanel) this->osdPanel->setVisibility(brls::Visibility::GONE);

    this->play();
    return true;
}

bool PlayerPage::playNext() {
    if (this->shuffle) {
        // Loop one is handled before this call; otherwise a shuffle round
        // restarts only in "loop all", so the queue stops after every track
        // played once when looping is off.
        const size_t next =
            this->nextShuffled(this->loopMode == LoopMode::All);
        if (next >= this->playlist.size()) return false;
        return this->playAt(next);
    }
    return this->playAt(this->playlistIndex + 1);
}

bool PlayerPage::hasNextEntry() const {
    if (this->playlist.size() < 2) return false;
    if (this->playlistIndex + 1 < this->playlist.size()) return true;
    return this->loopMode == LoopMode::All;
}

bool PlayerPage::playNextEntry() {
    if (this->playNext()) return true;
    if (this->loopMode == LoopMode::All && this->playlist.size() > 1)
        return this->playAt(0);
    return false;
}

void PlayerPage::updateEpisodeInfo() {
    this->episodeSeason = 0;
    this->episodeNumber = 0;
    if (!this->episodeQueue) return;
    const EpisodeKey key = parseEpisodeKey(this->file.name);
    if (!key.valid()) return;
    this->episodeSeason = key.season;
    this->episodeNumber = key.episode;
}

std::string PlayerPage::episodeLabel() const {
    if (this->episodeNumber <= 0) return std::string();
    if (this->episodeSeason > 0)
        return brls::getStr("cloud/player/episode_season", this->episodeSeason,
                            this->episodeNumber);
    return brls::getStr("cloud/player/episode", this->episodeNumber);
}

void PlayerPage::startNextCountdown() {
    if (this->isAudio || !this->nextPanel) return;

    // The card names the entry that is about to start, including the wrap from
    // the last entry back to the first in "loop all" mode.
    size_t next = this->playlistIndex + 1;
    if (this->loopMode == LoopMode::All && next >= this->playlist.size()) next = 0;
    const std::string name =
        next < this->playlist.size() ? this->playlist[next].name : std::string();

    if (this->nextNameLabel)
        this->nextNameLabel->setText(
            brls::getStr("cloud/player/next_title", name));
    // The OSD would sit right under the card and show a stale "paused" line.
    if (this->osdPanel) this->osdPanel->setVisibility(brls::Visibility::GONE);

    this->waitingNext = true;
    this->nextCountdown = 10;
    this->tickNextCountdown();
}

void PlayerPage::cancelNextCountdown() {
    this->waitingNext = false;
    this->nextCountdown = 0;
    if (this->nextTimer) {
        brls::cancelDelay(this->nextTimer);
        this->nextTimer = 0;
    }
    if (this->nextPanel) this->nextPanel->setVisibility(brls::Visibility::GONE);
}

void PlayerPage::tickNextCountdown() {
    if (!this->waitingNext) return;

    if (this->nextCountdown > 0) {
        if (this->nextCountLabel)
            this->nextCountLabel->setText(
                brls::getStr("cloud/player/next_count", this->nextCountdown));
        if (this->nextPanel)
            this->nextPanel->setVisibility(brls::Visibility::VISIBLE);
        this->nextCountdown--;
        this->nextTimer = brls::delay(1000, [this, alive = this->alive] {
            if (!*alive) return;
            this->nextTimer = 0;
            this->tickNextCountdown();
        });
        return;
    }

    // Time is up: continue like a manual skip would.
    this->cancelNextCountdown();
    if (!this->playNextEntry()) {
        this->playbackEnded = true;
        brls::Application::popActivity();
    }
}

size_t PlayerPage::nextShuffled(bool wrap) {
    if (this->playlist.size() <= 1) return this->playlist.size();
    if (this->shuffleBag.empty()) {
        // A finished round only restarts when wrapping is allowed.
        if (this->shuffleRoundUsed && !wrap) return this->playlist.size();
        this->shuffleBag.reserve(this->playlist.size() - 1);
        for (size_t i = 0; i < this->playlist.size(); i++) {
            if (i != this->playlistIndex) this->shuffleBag.push_back(i);
        }
        std::shuffle(this->shuffleBag.begin(), this->shuffleBag.end(),
                     audioRng());
        this->shuffleRoundUsed = true;
    }
    const size_t next = this->shuffleBag.back();
    this->shuffleBag.pop_back();
    return next;
}

void PlayerPage::moveSelection(int delta) {
    if (this->playlist.empty()) return;
    int next = (int)this->selectedIndex + delta;
    if (next < 0) next = 0;
    if (next >= (int)this->playlist.size())
        next = (int)this->playlist.size() - 1;
    this->selectedIndex = (size_t)next;
    if (this->stage) this->stage->setSelection(this->selectedIndex);
}

void PlayerPage::toggleShuffle() {
    this->shuffle = !this->shuffle;
    this->shuffleBag.clear();
    this->shuffleRoundUsed = false;
    if (this->stage) this->stage->setModes(this->shuffle, (int)this->loopMode);
    this->showPlayerMessage(this->shuffle
                                ? "cloud/player/shuffle_on"_i18n
                                : "cloud/player/shuffle_off"_i18n);
}

void PlayerPage::playNextManual() {
    if (this->playlist.empty()) return;
    if (this->shuffle) {
        const size_t next = this->nextShuffled(true);
        if (next < this->playlist.size()) this->playAt(next);
        return;
    }
    if (this->playlistIndex + 1 < this->playlist.size()) {
        this->playAt(this->playlistIndex + 1);
        return;
    }
    if (this->loopMode == LoopMode::All && this->playlist.size() > 1) {
        this->playAt(0);
        return;
    }
    brls::Application::notify("cloud/player/last"_i18n);
}

void PlayerPage::playPreviousManual() {
    if (this->playlist.empty()) return;
    if (this->playlistIndex > 0) {
        this->playAt(this->playlistIndex - 1);
        return;
    }
    if (this->loopMode == LoopMode::All && this->playlist.size() > 1) {
        this->playAt(this->playlist.size() - 1);
        return;
    }
    brls::Application::notify("cloud/player/first"_i18n);
}

std::string PlayerPage::loopLabel() const {
    switch (this->loopMode) {
        case LoopMode::One:
            return "cloud/player/loop_one"_i18n;
        case LoopMode::All:
            return "cloud/player/loop_all"_i18n;
        default:
            return "cloud/player/loop_off"_i18n;
    }
}

void PlayerPage::setLoopMode(LoopMode mode) {
    this->loopMode = mode;
    brls::Application::notify(this->loopLabel());
    // notify() is a no-op in this borealis build, so also show the mode on
    // the player OSD.
    this->showPlayerMessage(this->loopLabel());
    if (this->stage) this->stage->setModes(this->shuffle, (int)this->loopMode);
    this->showOsd();
    this->updateOsd();
}

void PlayerPage::showLoopMenu() {
    std::vector<std::string> options = {
        "cloud/player/loop_off"_i18n,
        "cloud/player/loop_one"_i18n,
        "cloud/player/loop_all"_i18n,
    };
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/loop"_i18n, options,
        [this](int selected) {
            if (selected < 0 || selected > 2) return;
            this->setLoopMode(static_cast<LoopMode>(selected));
        },
        (int)this->loopMode);
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

/// 手动换线路：直播频道常常挂了好几条镜像，第一条时不时是死的（连接被拒），
/// 或者能连上但慢得卡。X 菜单里列出全部线路，选中就在这个页面上重起。
void PlayerPage::showLineMenu() {
    if (this->liveLines.empty()) return;
    std::vector<std::string> options;
    for (size_t i = 0; i < this->liveLines.size(); i++)
        options.push_back(brls::getStr("cloud/player/line", (int)i + 1));
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/line_menu"_i18n, options,
        [choice](int selected) { *choice = selected; },
        (int)this->liveLineIndex, [this, choice](int) {
            if (*choice < 0 || *choice >= (int)this->liveLines.size()) return;
            this->liveLineIndex = *choice;
            TraceLog::instance().add("player: 手动换线路 " +
                                     std::to_string(*choice + 1));
            // 用户亲自挑的这条就是最好的：让调用方记下来，下次打开直接用它。
            if (this->onLiveLinePicked) this->onLiveLinePicked((size_t)*choice);
            this->playChannelUrl(this->fileName(), this->liveLines[*choice]);
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::loadPlaybackSettings() {
    auto& config = nxkit::Config::instance();
    const double speed = config.getDouble("player.speed", 1.0);
    if (speed >= 0.5 && speed <= 2.0) this->playbackSpeed = speed;
    const int aspect = config.getInt("player.aspect", 0);
    if (aspect >= 0 && aspect < kAspectCount) this->aspectIndex = aspect;
    // 响度归一与均衡器同样要回灌到 mpv 静态量：起播路径按这些值下发滤镜。
    // （在 NXKIT_WITH_MPV 之外也用得到 —— mpv 核心只在启用时存在。）
    const int loudnorm = config.getInt("player.loudnorm_index", 0);
    if (loudnorm >= 0 && loudnorm < kLoudnormCount)
        this->loudnormIndex = loudnorm;
    // 均衡器存成字符串 "0,0,4,4,..."（8 个频点），与 speed/aspect 的存储方式
    // 一致；解析失败就退回全平直。
    const std::string stored = config.getString("player.eq_gains", "");
    if (!stored.empty()) {
        this->eqGains.clear();
        std::string token;
        for (size_t i = 0; i <= stored.size(); i++) {
            if (i == stored.size() || stored[i] == ',') {
                if (!token.empty()) {
                    try {
                        this->eqGains.push_back(std::stoi(token));
                    } catch (...) {
                    }
                    token.clear();
                }
                continue;
            }
            token += stored[i];
        }
    }
    while (this->eqGains.size() < 8) this->eqGains.push_back(0);
    this->eqGains.resize(8);
    // 字幕延迟 / 字号与倍速、画面比例同一套记忆：进页即恢复。
    const double subDelay = config.getDouble("player.sub_delay", 0.0);
    if (subDelay >= -1.0 && subDelay <= 1.0) this->subDelay = subDelay;
    const int subSize = config.getInt("player.sub_font_size", 45);
    if (subSize >= 20 && subSize <= 80) this->subFontSize = subSize;
    this->subtitlesEnabled = config.getBool("player.subtitles", true);
    this->showKeyHint = config.getBool("player.show_hint", true);
    this->autoplayNext = config.getBool("player.autoplay", true);
    this->liveSubtitles = config.getBool("player.live_subtitles", false);

#ifdef NXKIT_WITH_MPV
    nxkit::MPVCore::LOUDNORM_NORM =
        this->loudnormIndex > 0 ? kLoudnormValues[this->loudnormIndex]
                                : std::string();
    nxkit::MPVCore::EQ_GAINS = this->eqGains;
    const int volume = config.getInt("player.volume", -1);
    // On the console the volume lives in the system settings (audctl) and
    // already survives a restart; scaling mpv on top of that would apply the
    // level twice. Only the mpv fallback needs the remembered value.
    bool systemVolume = false;
#ifdef __SWITCH__
    systemVolume = SystemVolumeControl::instance().available();
#endif
    if (!systemVolume && volume >= 0 && volume <= 100)
        nxkit::MPVCore::instance().setVolume(volume);
#endif
}

void PlayerPage::storePlaybackSettings() {
    auto& config = nxkit::Config::instance();
    config.setDouble("player.speed", this->playbackSpeed);
    config.setInt("player.aspect", this->aspectIndex);
    config.setInt("player.loudnorm_index", this->loudnormIndex);
    std::string gains;
    for (size_t i = 0; i < this->eqGains.size(); i++) {
        if (i) gains += ",";
        gains += std::to_string(this->eqGains[i]);
    }
    config.setString("player.eq_gains", gains);
    config.setDouble("player.sub_delay", this->subDelay);
    config.setInt("player.sub_font_size", this->subFontSize);
    config.setBool("player.subtitles", this->subtitlesEnabled);
    config.setBool("player.live_subtitles", this->liveSubtitles);
#ifdef NXKIT_WITH_MPV
    config.setInt("player.volume", nxkit::MPVCore::VIDEO_VOLUME);
#endif
    config.save();
}

void PlayerPage::toggleLiveSubtitles() {
    if (this->liveSubtitles) {
        this->liveSubtitles = false;
        this->stopLiveSubtitles();
        this->storePlaybackSettings();
        this->showPlayerMessage("cloud/player/live_sub_off"_i18n);
        return;
    }
    this->ensureAsrModel();
}

void PlayerPage::ensureAsrModel() {
    if (!LiveAsr::modelReady()) {
        brls::Dialog* dialog =
            new brls::Dialog("cloud/player/live_sub_download_ask"_i18n);
        dialog->addButton("cloud/download/cancel"_i18n, [] {});
        dialog->addButton(
            "cloud/player/live_sub_download"_i18n,
            [this, alive = this->alive] {
                this->showPlayerMessage(
                    "cloud/player/live_sub_downloading"_i18n);
                auto lastShown = std::make_shared<std::chrono::steady_clock::time_point>(
                    std::chrono::steady_clock::now() -
                    std::chrono::seconds(2));
                downloadAsrModel(
                    [this, alive, lastShown](int percent,
                                             const std::string& status) {
                        if (status == "extracting") {
                            brls::sync([this, alive] {
                                if (!*alive) return;
                                this->showPlayerMessage(
                                    "cloud/player/live_sub_extracting"_i18n);
                            });
                            return;
                        }
                        if (status != "downloading") return;
                        // Refresh at most once a second: the hint hides itself
                        // after three seconds, and a slow link can keep one
                        // percent for a long time.
                        const auto now = std::chrono::steady_clock::now();
                        if (now - *lastShown < std::chrono::seconds(1)) return;
                        *lastShown = now;
                        brls::sync([this, alive, percent] {
                            if (!*alive) return;
                            this->showPlayerMessage(brls::getStr(
                                "cloud/player/live_sub_progress", percent));
                        });
                    },
                    [this, alive](bool ok, const std::string& error) {
                        brls::sync([this, alive, ok, error] {
                            if (!*alive) return;
                            if (!ok) {
                                logDebug("asr: model download failed: " + error);
                                this->showPlayerMessage(
                                    "cloud/player/live_sub_failed"_i18n);
                                return;
                            }
                            this->liveSubtitles = true;
                            this->storePlaybackSettings();
                            this->startLiveSubtitles();
                            this->showPlayerMessage(
                                "cloud/player/live_sub_on"_i18n);
                        });
                    });
            });
        dialog->open();
        return;
    }
    this->liveSubtitles = true;
    this->storePlaybackSettings();
    this->startLiveSubtitles();
    this->showPlayerMessage("cloud/player/live_sub_on"_i18n);
}

void PlayerPage::startLiveSubtitles() {
    if (this->isAudio || !this->liveSubtitles || this->lastUrl.empty()) return;

    LiveAsr& asr = LiveAsr::instance();
    // Balanced decoding with the standard sync is the best compromise found on
    // hardware: the presets are not configurable any more.
    LiveAsr::applyQuality(1);
    asr.setTextCallback([this, alive = this->alive](const std::string& text,
                                                    bool final) {
        brls::sync([this, alive, text, final] {
            if (!*alive || !this->captionView) return;
            this->captionView->setText(text);
            if (final) {
                // A finished line stays until silence or the next hypothesis;
                // the token cancels the clear when speech resumes first.
                const int token = ++this->captionToken;
                brls::delay(4500, [this, alive, token] {
                    if (!*alive || token != this->captionToken) return;
                    if (this->captionView) this->captionView->setText("");
                });
            } else {
                ++this->captionToken;
            }
        });
    });
    asr.setStatusCallback([this, alive = this->alive](const std::string& status) {
        brls::sync([this, alive, status] {
            if (!*alive) return;
            if (status == "loading")
                this->showPlayerMessage("cloud/player/live_sub_loading"_i18n);
            else if (status == "no-audio")
                this->showPlayerMessage("cloud/player/live_sub_no_audio"_i18n);
            else if (status == "error")
                this->showPlayerMessage("cloud/player/live_sub_failed"_i18n);
        });
    });

    if (!asr.start(this->lastUrl, this->lastHeaders)) {
        this->showPlayerMessage("cloud/player/live_sub_failed"_i18n);
    }
}

void PlayerPage::stopLiveSubtitles() {
    LiveAsr& asr = LiveAsr::instance();
    asr.stop();
    asr.setTextCallback({});
    asr.setStatusCallback({});
    ++this->captionToken;
    if (this->captionView) this->captionView->setText("");
}

void PlayerPage::showSettingsMenu() {
    // Speed, aspect, tracks, loop and the sleep timer live behind one key:
    // each entry opens its own dropdown, prefixed with the value in use.
    // 看电视时菜单只留用得上的：一个台就是一条流，倍速、清晰度、字幕、循环
    // 都是看点播才有的事，留着只是让人多翻几屏。
    const bool isLive = this->liveChannelSwitch != nullptr;
    std::vector<std::string> options;
    std::vector<int> targets;
    // 直播时最常动的是线路，放在第一项，不必翻过倍速和画面比例。
    if (!this->liveLines.empty()) {
        options.push_back(brls::getStr(
            "cloud/player/line_current", (int)this->liveLineIndex + 1,
            (int)this->liveLines.size()));
        targets.push_back(10);
    }
    if (!isLive) {
        options.push_back(brls::getStr("cloud/player/speed_current",
                                       speedText(this->playbackSpeed)));
        targets.push_back(0);
    }
    if (!this->isAudio) {
        options.push_back(brls::getStr(
            "cloud/player/aspect_current",
            aspectLabel(kAspects[this->aspectIndex])));
        targets.push_back(1);
        if (!isLive) {
            options.push_back("cloud/player/quality"_i18n);
            targets.push_back(2);
            options.push_back("cloud/player/track"_i18n);
            targets.push_back(3);
        }
        options.push_back(this->liveSubtitles
                             ? "cloud/player/live_sub_on"_i18n
                             : "cloud/player/live_sub_off"_i18n);
        targets.push_back(6);
        if (!isLive) {
            options.push_back(brls::getStr(
                "cloud/player/sub_adjust", this->subText()));
            targets.push_back(9);
        }
    }
    // 响度归一与均衡器：音乐页是主场景，视频页也保留入口（配乐/对白更顺）。
    options.push_back(brls::getStr(
        "cloud/player/loudnorm_current",
        loudnormLabel(this->loudnormIndex)));
    targets.push_back(7);
    {
        const int eqIndex = eqPresetIndex(this->eqGains);
        std::string label = eqIndex >= 0
                                ? brls::getStr(kEqPresets[eqIndex].key)
                                : brls::getStr("cloud/player/eq_custom");
        options.push_back(
            brls::getStr("cloud/player/eq_current", label));
    }
    targets.push_back(8);
    if (!isLive) {
        options.push_back(
            brls::getStr("cloud/player/loop_current", this->loopLabel()));
        targets.push_back(4);
    }
    options.push_back(this->sleepMinutes > 0
                          ? brls::getStr("cloud/player/sleep_active",
                                         this->sleepMinutes)
                          : std::string("cloud/player/sleep"_i18n));
    targets.push_back(5);

    // The dropdown pops itself right after the selection callback, so the
    // follow-up menus have to be opened from the dismiss callback.
    auto choice = std::make_shared<int>(-1);
    auto targetsShared = std::make_shared<std::vector<int>>(std::move(targets));
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/menu"_i18n, options,
        [choice](int selected) { *choice = selected; }, 0,
        [this, choice, targetsShared](int) {
            if (*choice < 0 || *choice >= (int)targetsShared->size()) return;
            switch ((*targetsShared)[*choice]) {
                case 0:
                    this->showSpeedMenu();
                    break;
                case 1:
                    this->showAspectMenu();
                    break;
                case 2:
                    this->showQualityMenu();
                    break;
                case 3:
                    this->showTrackMenu();
                    break;
                case 4:
                    this->showLoopMenu();
                    break;
                case 5:
                    this->showSleepTimerMenu();
                    break;
                case 6:
                    this->toggleLiveSubtitles();
                    break;
                case 7:
                    this->showLoudnormMenu();
                    break;
                case 8:
                    this->showEqMenu();
                    break;
                case 9:
                    this->showSubAdjustMenu();
                    break;
                case 10:
                    this->showLineMenu();
                    break;
                default:
                    break;
            }
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

/// 字幕菜单条目文案：延迟 + 字号（正负号照实显示，如 "-0.5s · 55pt"）。
std::string PlayerPage::subText() const {
    char delay[32];
    snprintf(delay, sizeof(delay), "%.1fs", this->subDelay);
    return std::string(delay) + " · " + std::to_string(this->subFontSize) + "pt";
}

/// 字幕微调菜单：一级选「延迟」或「字号」，二级给 ± 步进。
void PlayerPage::showSubAdjustMenu() {
    std::vector<std::string> options = {
        brls::getStr("cloud/player/sub_delay"),
        brls::getStr("cloud/player/sub_size"),
    };
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/sub_adjust"_i18n, options,
        [choice](int selected) { *choice = selected; }, 0,
        [this, choice](int) {
            if (*choice == 0)
                this->showSubDelayMenu();
            else if (*choice == 1)
                this->showSubSizeMenu();
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::showSubDelayMenu() {
    std::vector<std::string> items;
    // -1.0s 到 +1.0s、0.1s 一档，0 放中间。
    for (int i = -10; i <= 10; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.1fs", i / 10.0);
        items.push_back(buf);
    }
    int current = 0;
    for (int i = -10; i <= 10; i++) {
        if (std::fabs(i / 10.0 - this->subDelay) < 1e-6) {
            current = i + 10;
            break;
        }
    }
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/sub_delay"_i18n, items,
        [choice](int selected) { *choice = selected; }, current,
        [this, choice](int) {
            if (*choice < 0) return;
            this->subDelay = (*choice - 10) / 10.0;
            this->applySubDelay();
            this->storePlaybackSettings();
            this->showPlayerMessage(brls::getStr(
                "cloud/player/sub_delay_set", this->subText()));
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::showSubSizeMenu() {
    std::vector<std::string> items;
    // 20pt 到 80pt、5pt 一档。
    for (int i = 20; i <= 80; i += 5)
        items.push_back(std::to_string(i) + "pt");
    int current = (this->subFontSize - 20) / 5;
    if (current < 0) current = 0;
    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/sub_size"_i18n, items,
        [choice](int selected) { *choice = selected; }, current,
        [this, choice](int) {
            if (*choice < 0) return;
            this->subFontSize = 20 + *choice * 5;
            this->applySubSize();
            this->storePlaybackSettings();
            this->showPlayerMessage(brls::getStr(
                "cloud/player/sub_size_set", std::to_string(this->subFontSize) + "pt"));
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::applySubDelay() {
#ifdef NXKIT_WITH_MPV
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f", this->subDelay);
    nxkit::MPVCore::instance().command_async("set", "sub-delay", buf);
#endif
}

void PlayerPage::applySubSize() {
#ifdef NXKIT_WITH_MPV
    nxkit::MPVCore::instance().command_async(
        "set", "sub-font-size", std::to_string(this->subFontSize));
#endif
}

/// PLUS: 弹出键盘输入片名，搜索 OpenSubtitles，结果列进下拉框。
void PlayerPage::showSubSearchMenu() {
    const std::string hint =
        this->file.name.empty() ? std::string() : stemOf(this->file.name);
    brls::Application::getImeManager()->openForText(
        [this, alive = this->alive](std::string typed) {
            if (!*alive) return;
            if (typed.empty()) {
                this->showPlayerMessage("cloud/player/sub_search_cancel"_i18n);
                return;
            }
            this->showPlayerMessage("cloud/player/sub_search_searching"_i18n);
            this->runSubSearch(typed);
        },
        brls::getStr("cloud/player/sub_search_query"), "", 128, hint);
}

void PlayerPage::runSubSearch(const std::string& query) {
    const std::string fileId = this->file.id;
    searchOnlineSubtitles(
        query, "zho",
        [this, alive = this->alive, fileId](const std::vector<OnlineSubtitle>&
                                                hits,
                                            const std::string& error) {
            if (!*alive) return;
            if (this->file.id != fileId) return;
            if (!error.empty()) {
                this->showPlayerMessage(error);
                return;
            }
            if (hits.empty()) {
                this->showPlayerMessage("cloud/player/sub_search_empty"_i18n);
                return;
            }
            std::vector<std::string> names;
            names.reserve(hits.size());
            for (const auto& hit : hits)
                names.push_back(hit.title.empty() ? hit.url : hit.title);
            auto choice = std::make_shared<int>(-1);
            brls::Dropdown* dropdown = new brls::Dropdown(
                "cloud/player/sub_search_results"_i18n, names,
                [choice](int selected) { *choice = selected; }, 0,
                [this, alive = this->alive, fileId, hits, choice](int) {
                    if (*choice < 0 || *choice >= (int)hits.size()) return;
                    const OnlineSubtitle hit = hits[(size_t)*choice];
                    this->showPlayerMessage(
                        "cloud/player/sub_search_download"_i18n);
                    cpr::async([this, alive, fileId, hit] {
                        const std::string path = downloadOnlineSubtitle(hit);
                        brls::sync([this, alive, fileId, path] {
                            if (!*alive) return;
                            if (this->file.id != fileId) return;
                            if (path.empty()) {
                                this->showPlayerMessage(
                                    "cloud/player/sub_search_failed"_i18n);
                                return;
                            }
                            this->loadSubSearchResult(path);
                        });
                    });
                });
            brls::Application::pushActivity(new brls::Activity(dropdown));
        });
}

/// 下载完成：把在线字幕挂到当前文件上（与本地外挂字幕同一入口）。
void PlayerPage::loadSubSearchResult(const std::string& path) {
    // selectSubtitle() 走 provider->downloadInfo()，在线字幕的地址已经是
    // 本地路径，直接挂上即可，不经过 provider。
    DriveFile file;
    file.id = path;
    file.name = "Online.srt";
    file.isDir = false;
    this->subtitles.clear();
    this->subtitles.push_back(std::move(file));
    this->subtitlesEnabled = true;
    this->storePlaybackSettings();
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.isStopped()) {
        this->pendingSubtitlePath = path;
        this->showPlayerMessage("cloud/player/subtitle_loaded"_i18n +
                                " Online.srt");
        return;
    }
    const int64_t before = mpv.getInt("track-list/count");
    mpv.command_async("sub-add", path, "select");
    mpv.command_async("set", "sub-visibility", "yes");
    this->showOsd();
    brls::delay(1500, [this, alive = this->alive, before] {
        if (!*alive) return;
        auto& mpvNow = nxkit::MPVCore::instance();
        int64_t tracks = mpvNow.getInt("track-list/count");
        logDebug("player: subtitle tracks=" + std::to_string(tracks) +
                 " before=" + std::to_string(before));
        this->showPlayerMessage(tracks > before
                                    ? "cloud/player/subtitle_loaded"_i18n +
                                          " Online.srt"
                                    : "cloud/player/subtitle_failed"_i18n);
    });
}

void PlayerPage::showSleepTimerMenu() {
    std::vector<std::string> options = {
        "cloud/player/sleep_off"_i18n,
        brls::getStr("cloud/player/sleep_minutes", 30),
        brls::getStr("cloud/player/sleep_minutes", 60),
        brls::getStr("cloud/player/sleep_minutes", 90),
    };
    const int minutes[] = {0, 30, 60, 90};
    int current = 0;
    for (int i = 1; i < 4; i++)
        if (this->sleepMinutes == minutes[i]) current = i;

    auto choice = std::make_shared<int>(-1);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/sleep"_i18n, options,
        [choice](int selected) { *choice = selected; }, current,
        [this, choice](int) {
            if (*choice <= 0) {
                this->cancelSleepTimer();
                this->showPlayerMessage("cloud/player/sleep_off"_i18n);
                return;
            }
            this->startSleepTimer(*choice == 1 ? 30 : (*choice == 2 ? 60 : 90));
        });
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::startSleepTimer(int minutes) {
    this->cancelSleepTimer();
    this->sleepMinutes = minutes;
    this->sleepTimer = brls::delay(
        (size_t)minutes * 60 * 1000, [this, alive = this->alive] {
            if (!*alive) return;
            this->sleepTimer = 0;
            this->sleepMinutes = 0;
            logDebug("player: sleep timer fired");
            // Pause first so the stream is not left playing while the page
            // tears down, then leave the player.
            this->savePosition();
#ifdef NXKIT_WITH_MPV
            nxkit::MPVCore::instance().pause();
#endif
            if (this->isAudio) this->stopOnExit = true;
            brls::Application::popActivity();
        });
    this->showOsd();
    this->showPlayerMessage(brls::getStr("cloud/player/sleep_on", minutes));
    this->updateOsd();
}

void PlayerPage::cancelSleepTimer() {
    if (this->sleepTimer) {
        brls::cancelDelay(this->sleepTimer);
        this->sleepTimer = 0;
    }
    this->sleepMinutes = 0;
}

void PlayerPage::showPlaylistMenu() {
    this->showOsd();
    if (this->playlist.size() <= 1) {
        brls::Application::notify("cloud/player/playlist_empty"_i18n);
        return;
    }
    std::vector<std::string> names;
    names.reserve(this->playlist.size());
    for (size_t i = 0; i < this->playlist.size(); i++) {
        names.push_back((i == this->playlistIndex ? "▶ " : "   ") +
                        this->playlist[i].name);
    }
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/playlist"_i18n, names,
        [this, alive = this->alive](int selected) {
            if (!*alive) return;
            if (selected < 0 || selected >= (int)this->playlist.size() ||
                (size_t)selected == this->playlistIndex)
                return;
            this->playAt((size_t)selected);
        },
        (int)this->playlistIndex);
    brls::Application::pushActivity(new brls::Activity(dropdown));
}

void PlayerPage::setLiveLines(std::vector<std::string> lines, size_t index) {
    this->liveLines = std::move(lines);
    this->liveLineIndex = index < this->liveLines.size() ? index : 0;
}

void PlayerPage::setLiveChannels(std::function<void(int)> onSwitch) {
    this->liveChannelSwitch = std::move(onSwitch);
    // 看电视时这两块都归上层：台名和台标由状态栏画（就在同一个位置，两块同时
    // 显示会重叠成一团），直播也没有时长可拖，进度条是纯占位。
    if (this->osdName) this->osdName->setVisibility(brls::Visibility::GONE);
    if (this->seekBar) this->seekBar->setVisibility(brls::Visibility::GONE);
    if (this->elapsedLabel)
        this->elapsedLabel->setVisibility(brls::Visibility::GONE);
    if (this->durationLabel)
        this->durationLabel->setVisibility(brls::Visibility::GONE);
}

void PlayerPage::setLiveChannelList(std::function<void()> onOpen) {
    this->liveChannelList = std::move(onOpen);
}

/// 上层的浮层挂成本页最后一个子视图：Box::draw 按加入顺序画，所以它一定压在
/// 画面之上。非聚焦容器，里面的行自己拿焦点。
void PlayerPage::setChromeLayer(brls::View* view) {
    if (!view) return;
    this->addView(view);
}

/// Name of the channel the page currently shows (its playlist entry).
std::string PlayerPage::fileName() const {
    if (this->playlistIndex < this->playlist.size())
        return this->playlist[this->playlistIndex].name;
    return std::string();
}

/// Starts a different url on the same page: used by the TV page's L / R
/// channel switching, where pushing a new page would flash.
void PlayerPage::playChannelUrl(const std::string& name, const std::string& url) {
    DriveFile file;
    file.id = url;
    file.name = name;
    file.providerId = "push";
    file.provider = "LAN";
    this->playlist.assign(1, file);
    this->playlistIndex = 0;
    this->file = file;
    this->updateEpisodeInfo();
    this->statusOverride = false;
    this->playbackEnded = false;
    if (this->titleLabel) this->titleLabel->setText(name);
    if (this->osdName) this->osdName->setText(name);
    this->startUrl(url, "");
}

/// L / R in TV mode: next / previous channel, wrapping at both ends. The
/// probe-and-pick sheet only appears for multi-line channels, which is what
/// 电视家 does as well.
void PlayerPage::switchLiveChannel(int step) {
    if (!this->liveChannelSwitch) {
        this->seekBy(step > 0 ? 10 : -10);
        return;
    }
    this->liveChannelSwitch(step);
    this->showPlayerMessage(step > 0 ? "cloud/tv/channel_next"_i18n
                                     : "cloud/tv/channel_prev"_i18n);
}

void PlayerPage::startUrl(const std::string& url, const std::string& headers) {
#ifdef NXKIT_WITH_MPV
    logDebug("player: startUrl '" + this->file.name + "' hdr=" +
             std::to_string(headers.size()) +
             " m3u8=" + (url.find(".m3u8") != std::string::npos ? "1" : "0"));
    this->lastUrl = url;
    this->lastHeaders = headers;
    this->loggedHwdec.clear();
    this->loadedOnce = false;
    this->probedUrl = false;
    this->triedHttpFallback = false;
    TraceLog::instance().add("player: startUrl -> startMpvStream");
    // Stops and resets mpv (so a previous file's headers cannot leak), then
    // applies the provider headers and starts the url.
    startMpvStream(url, headers);
    TraceLog::instance().add("player: startMpvStream done");
    this->armLoadingWatchdog();
    // Captions follow every stream (re)load: a quality switch or software
    // fallback restarts the tap on the new url.
    if (this->liveSubtitles && !this->isAudio) this->startLiveSubtitles();
    // A reload (quality change, software decoding fallback) drops the subtitle
    // track too; queue the local copy so it comes back with the video.
    if (!this->activeSubtitlePath.empty())
        this->pendingSubtitlePath = this->activeSubtitlePath;
#else
    (void)url;
    (void)headers;
#endif
}

void PlayerPage::cacheAndPlay() {
#ifdef NXKIT_WITH_MPV
    if (this->lastUrl.empty()) return;
    logDebug("player: caching '" + this->file.name + "' for playback");
    const std::string url = this->lastUrl;
    // Bounded ranges are served to the netdisk identity only.
    const std::string headers = this->fallbackHeaders.empty()
                                    ? this->lastHeaders
                                    : this->fallbackHeaders;
    const std::string name = this->file.name;
    const uint64_t expected = this->file.size;
    const auto alive = this->alive;
    this->setStatus("cloud/player/loading"_i18n);
    nxkit::ensureDirectory(nxkit::dataPath("cache/"));
    cpr::async([this, alive, url, headers, name, expected] {
        std::string stem = name;
        for (char& c : stem) {
            bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                        c == '_';
            if (!keep) c = '_';
        }
        if (stem.size() > 64) stem = stem.substr(stem.size() - 64);
        const std::string path = nxkit::dataPath("cache/" + stem);
        FILE* out = fopen(path.c_str(), "wb");
        if (!out) {
            brls::sync([this, alive] {
                if (*alive) this->setStatus("cloud/player/error"_i18n);
            });
            return;
        }
        constexpr size_t kChunk = 4 * 1024 * 1024;
        uint64_t written = 0;
        uint64_t total = 0;
        bool failed = false;
        int reported = 0;
        while (true) {
            nxkit::HttpClient client;
            client.setHeaderBlock(headers);
            client.setTimeout(60000);
            client.setHeader("Range",
                             "bytes=" + std::to_string(written) + "-" +
                                 std::to_string(written + kChunk - 1));
            nxkit::HttpResult result;
            try {
                result = client.get(url);
            } catch (const std::exception&) {
                failed = true;
                break;
            }
            if (!result.ok || result.body.empty()) {
                failed = true;
                break;
            }
            if (total == 0) {
                auto it = result.headers.find("content-range");
                if (it != result.headers.end()) {
                    size_t slash = it->second.find('/');
                    if (slash != std::string::npos) {
                        try {
                            total = std::stoull(it->second.substr(slash + 1));
                        } catch (...) {
                        }
                    }
                }
            }
            if (fwrite(result.body.data(), 1, result.body.size(), out) !=
                result.body.size()) {
                failed = true;
                break;
            }
            written += result.body.size();
            const uint64_t goal = total > 0 ? total : expected;
            if (goal > 0) {
                int pct = (int)(written * 100 / goal);
                if (pct / 10 != reported / 10) {
                    reported = pct;
                    brls::sync([this, alive, pct] {
                        if (!*alive) return;
                        this->setStatus(brls::getStr("cloud/player/loading") +
                                        " " + std::to_string(pct) + "%");
                    });
                }
            }
            // 200 means the server ignored the range and sent the rest.
            if (result.status != 206) break;
            if (total > 0 && written >= total) break;
            if (result.body.size() < kChunk) break;
        }
        fclose(out);
        if (failed || written == 0) {
            remove(path.c_str());
            brls::sync([this, alive] {
                if (!*alive) return;
                this->setStatus("cloud/player/error"_i18n);
            });
            return;
        }
        logDebug("player: cached " + std::to_string(written) + " bytes");
        brls::sync([this, alive, path] {
            if (!*alive) return;
            this->startUrl(path, "");
            // Keep the flag set: a broken cache must not restart the download.
            this->triedLocalCache = true;
        });
    });
#endif
}

/// Some Quark files use codecs the console's hwdec path rejects; retrying the
/// same url with software decoding usually still plays them.
/// 直出失败转 copy-back、或降级软解时都会重新 setUrl：把当前位置一并带过去，
/// 否则会出现「左上角提示了继续播放，实际从头开始」。
void PlayerPage::carryResumeForReload() {
#ifdef NXKIT_WITH_MPV
    if (this->resumePosition > 0) return;
    auto& mpv = nxkit::MPVCore::instance();
    double pos = mpv.getDouble("time-pos");
    if (pos <= 0) pos = mpv.getPlaybackTime();
    if (pos <= 0) pos = this->resumeTarget;
    if (pos > 0) {
        this->resumePosition = pos;
        logDebug("player: carry resume " +
                 std::to_string((long long)pos) + "s");
    }
#endif
}

void PlayerPage::retryWithCopyBack() {
#ifdef NXKIT_WITH_MPV
    if (this->triedCopyBack || this->lastUrl.empty()) return;
    this->triedCopyBack = true;
    // mpv silently drops to software decoding when the direct Tegra decoder
    // rejects a stream (4K HEVC does here). Copy-back uses the same hardware
    // decoder plus one frame copy, which beats CPU decoding by a wide margin.
    ErrorLog::instance().write("player: hardware decode failed, retry");
    TraceLog::instance().add("player: retry decode");
    ErrorLog::instance().write("player: heap " + heapText());
    auto& mpv = nxkit::MPVCore::instance();
    this->carryResumeForReload();
    mpv.stop();
    // 缓冲深度和解码线程数在起播时已经下发过（stop/setUrl 不会清掉运行时
    // 选项），这里只需要重新起一遍解码器并带上续播位置。
    mpv.command_async("set", "hwdec", nxkit::kHwdecMethod);
    mpv.setUrl(this->lastUrl);
#endif
}

void PlayerPage::onMpvEvent(int event) {
    logDebug("player: mpv event " + std::to_string(event));
    TraceLog::instance().add("player: mpv event " + std::to_string(event));
#ifdef NXKIT_WITH_MPV
    using nxkit::MpvEventEnum;
    switch ((MpvEventEnum)event) {
        case MpvEventEnum::LOADING_START:
            this->setStatus("cloud/player/loading"_i18n);
            break;
        case MpvEventEnum::LOADING_END:
            this->setStatus("");
            break;
        case MpvEventEnum::MPV_LOADED: {
            this->setStatus("");
            this->loadedOnce = true;
            this->cancelLoadingWatchdog();
            auto& mpv = nxkit::MPVCore::instance();
            // 同一次播放里切换解码方式会重新 setUrl，加载事件因此不止一次。
            // 只要播放位置还没有回到续播点，就再跳一次，避免后面的重载把
            // 第一次的跳转冲掉（表现为提示了续播却从头播）。
            if (this->resumePosition <= 0 && this->resumeTarget > 0) {
                double now = mpv.getDouble("time-pos");
                if (now < this->resumeTarget - 20.0)
                    this->resumePosition = this->resumeTarget;
            }
            ErrorLog::instance().write(
                "player: loaded resume=" +
                std::to_string((long long)this->resumePosition) + "s speed=" +
                speedText(this->playbackSpeed));
            // 每次加载都记一条：解码器在这台机器上建不出直出设备，
            // 会先落到软件解码再转 copy-back，这条路径是崩溃的高发区。
            {
                auto& mpvNow = nxkit::MPVCore::instance();
                const std::string nowHwdec = mpvNow.getString("hwdec-current");
                const int64_t nowDuration = mpvNow.getInt("duration");
                ErrorLog::instance().write(
                    "player: mpv loaded hwdec=" +
                    (nowHwdec.empty() ? std::string("none") : nowHwdec) +
                    " restarts=" + std::to_string(this->decoderRestarts) +
                    " pos=" + std::to_string((long long)mpvNow.getDouble("time-pos")) +
                    " dur=" + std::to_string(nowDuration) + " " + heapText());
            }
            // The demuxer knows the container's audio / subtitle tracks now.
            this->scanTracks();
            // reset() clears mpv properties between files: restore the speed
            // the user picked in the X settings menu.
            if (this->playbackSpeed != 1.0) mpv.setSpeed(this->playbackSpeed);
            // Aspect override is also lost on reset(); restore the user's pick.
            if (this->aspectIndex != 0) this->applyAspect(this->aspectIndex, false);
            // 音频滤镜（响度归一 / 均衡器）同样在 reset 后丢失，起播时重新下发。
            mpv.applyAudioFilter();
            // 字幕延迟 / 字号在 reset 后同样会丢，起播时补回。
            this->applySubDelay();
            this->applySubSize();
            // Attach the subtitle that was picked before the file was ready.
            if (!this->pendingSubtitlePath.empty()) {
                std::string path = this->pendingSubtitlePath;
                this->pendingSubtitlePath.clear();
                mpv.command_async("sub-add", path, "select");
                mpv.command_async("set", "sub-visibility",
                                  this->subtitlesEnabled ? "yes" : "no");
            }
            // The stream is seekable now: jump to the remembered position.
            if (this->resumePosition > 0) {
                int64_t target = (int64_t)this->resumePosition;
                this->resumePosition = 0;
                logDebug("player: resume at " + std::to_string(target));
                mpv.seek(target);
                mpv.showOsdText("cloud/player/resume"_i18n + " " +
                                wiliwili::sec2Time(target));
            }
            // Show the OSD once, then let it fade out during playback.
            this->updateOsd();
            break;
        }
        case MpvEventEnum::MPV_FILE_ERROR:
            // 坏帧只让这一帧失效，但 ffmpeg 内部的重建会让已提交的旧帧继续跑，
            // 堆的压力因此失控。照 NVDEC / VPL 的做法整台重启：把解码器连状态
            // 一起换掉。上限 4 次 —— 这部片在 112 秒和 119 秒各有一次坏帧。
            if (this->decoderRestarts < 4 && this->lastUrl.size() > 8) {
                this->decoderRestarts++;
                this->triedDecoderRestart = true;
                const std::string restartUrl = this->lastUrl;
                const std::string restartHeaders = this->lastHeaders;
                logDebug("player: restarting decoder for a bad frame #" +
                         std::to_string(this->decoderRestarts));
                TraceLog::instance().add(
                    "player: decoder restart #" +
                    std::to_string(this->decoderRestarts));
                ErrorLog::instance().write(
                    "player: decoder restart #" +
                    std::to_string(this->decoderRestarts));
                this->carryResumeForReload();
                auto& mpvRestart = nxkit::MPVCore::instance();
                mpvRestart.stop();
                brls::sync([this, alive = this->alive, restartUrl,
                            restartHeaders] {
                    if (!*alive) return;
                    this->startUrl(restartUrl, restartHeaders);
                });
                break;
            }
            // Live sources list several mirrors per channel and the first one
            // is regularly dead (connection refused), so walk on to the next
            // mirror instead of failing the whole channel.
            if (!this->liveLines.empty() &&
                this->liveLineIndex + 1 < this->liveLines.size()) {
                this->liveLineIndex++;
                const std::string next = this->liveLines[this->liveLineIndex];
                logDebug("player: live fallback line " +
                         std::to_string(this->liveLineIndex + 1));
                TraceLog::instance().add(
                    "player: live fallback line " +
                    std::to_string(this->liveLineIndex + 1));
                this->setStatus("cloud/player/loading"_i18n);
                this->startUrl(next, "");
                break;
            }
            // Baidu links signed for the web session are sometimes refused
            // when fetched with the browser identity; retry once with the
            // download headers (netdisk UA + cookie) before giving up.
            if (!this->triedFallbackHeaders && !this->fallbackHeaders.empty() &&
                !this->lastUrl.empty()) {
                this->triedFallbackHeaders = true;
                logDebug("player: retrying with provider download headers");
                TraceLog::instance().add("player: retry provider headers");
                this->setStatus("cloud/player/loading"_i18n);
                this->startUrl(this->lastUrl, this->fallbackHeaders);
                break;
            }
            // ffmpeg's mbedtls read hits EOF on the Baidu CDN while the same
            // link answers fine over plain http, so retry it downgraded once.
            if (!this->triedHttpFallback && !this->lastUrl.empty() &&
                this->lastUrl.rfind("https://", 0) == 0 &&
                this->lastUrl.find("baidupcs.com") != std::string::npos) {
                this->triedHttpFallback = true;
                std::string httpUrl = "http://" + this->lastUrl.substr(8);
                std::string httpHeaders =
                    this->provider ? this->provider->playbackHeaders()
                                   : this->lastHeaders;
                if (httpHeaders.empty()) httpHeaders = this->lastHeaders;
                logDebug("player: retrying baidu link over http");
                TraceLog::instance().add("player: retry baidu http");
                this->setStatus("cloud/player/loading"_i18n);
                this->startUrl(httpUrl, httpHeaders);
                break;
            }
            // Some Baidu files only answer bounded (<= 4 MB) range requests,
            // which the demuxer cannot use; audio is small enough to pull into
            // the local cache once and play from there.
            if (this->isAudio && !this->triedLocalCache && this->provider &&
                this->provider->kind() == "baidu" && !this->lastUrl.empty() &&
                this->lastUrl.find("://") != std::string::npos) {
                this->triedLocalCache = true;
                this->cacheAndPlay();
                break;
            }
            this->setStatus("cloud/player/error"_i18n);
            this->showOsd(false);
            ErrorLog::instance().write(
                "player: file error provider=" +
                (this->provider ? this->provider->id() : std::string("none")));
            if (!this->probedUrl && !this->lastUrl.empty() &&
                this->lastUrl.rfind("http", 0) == 0) {
                this->probedUrl = true;
                const std::string url = this->lastUrl;
                const std::string headers = this->lastHeaders;
                const std::string altHeaders =
                    this->provider ? this->provider->playbackHeaders()
                                   : std::string();
                cpr::async([this, alive = this->alive, url, headers,
                            altHeaders] {
                    auto fetch = [&url](const std::string& fields) {
                        nxkit::HttpResult out;
                        try {
                            nxkit::HttpClient client;
                            client.setHeaderBlock(fields);
                            // Only the status matters; do not pull the film.
                            // Range must be its own header: appending it to the
                            // provider block turned it into part of the last
                            // value whenever that block had no trailing CRLF
                            // (Quark's), so the CDN answered 200 with the whole
                            // file and cpr buffered gigabytes -> bad_alloc.
                            client.setHeader("Range", "bytes=0-1023");
                            client.setMaxBodyBytes(8 * 1024);
                            client.setTimeout(20000);
                            out = client.get(url);
                        } catch (const std::exception& e) {
                            out.ok = false;
                            out.error = e.what();
                        }
                        return out;
                    };
                    // Always log the body: Baidu reports the real cause
                    // (error_code 31360 expire / 31362 sign) inside the 403
                    // payload, and without it the log only said "403".
                    auto describe = [](const nxkit::HttpResult& value) {
                        std::string detail = std::to_string(value.status);
                        if (!value.error.empty())
                            detail += " error=" + value.error;
                        if (!value.body.empty())
                            detail += " body=" + value.body.substr(0, 200);
                        return detail;
                    };
                    nxkit::HttpResult result = fetch(headers);
                    logDebug("player: probe status=" + describe(result));
                    if (!altHeaders.empty() && altHeaders != headers) {
                        nxkit::HttpResult alt = fetch(altHeaders);
                        logDebug("player: probe playback status=" +
                                 describe(alt));
                        if (alt.status >= 200 && alt.status < 300)
                            result = alt;
                    }
                    if (result.status < 400) return;
                    ErrorLog::instance().write(
                        "player: stream probe failed, http " + describe(result));
                    const std::string text =
                        "cloud/player/error"_i18n + "  HTTP " +
                        std::to_string(result.status);
                    brls::sync([this, alive, text] {
                        if (!*alive) return;
                        this->setStatus(text);
                    });
                });
            }
            this->retryWithCopyBack();
            break;
        case MpvEventEnum::END_OF_FILE:
            TraceLog::instance().add("player: end of file");
            // The video ran to the end: nothing to resume next time.
            PlaybackStore::instance().update(this->file.id, 0, 0);
            if (this->loopMode == LoopMode::One) {
                this->playAt(this->playlistIndex);
                return;
            }
            // "自动播放下一集": ten seconds to stop the countdown instead of
            // switching the moment the credits start.
            if (this->autoplayNext && !this->isAudio && !this->shuffle &&
                this->hasNextEntry()) {
                this->startNextCountdown();
                return;
            }
            // Play the next file of the same directory, if there is one.
            if (this->playNext()) return;
            if (this->loopMode == LoopMode::All) {
                this->playAt(0);
                return;
            }
            logDebug("player: end of file, back to list");
            // mpv's idle flag may not have arrived yet, and a closed page would
            // otherwise hand a silent stream to the background overlay.
            this->playbackEnded = true;
            brls::Application::popActivity();
            return;
        case MpvEventEnum::UPDATE_PROGRESS:
            break;
        default:
            break;
    }
    this->updateOsd();
#endif
}

void PlayerPage::setStatus(const std::string& text) {
    this->statusOverride = !text.empty();
    // The spinner only covers the wait for the first frame; errors and normal
    // status lines leave the picture alone.
    if (this->spinner) {
        const std::string loading = brls::getStr("cloud/player/loading");
        const bool waiting =
            !text.empty() && text.compare(0, loading.size(), loading) == 0;
        this->spinner->setVisibility(waiting ? brls::Visibility::VISIBLE
                                             : brls::Visibility::GONE);
    }
    // Video: the status replaces the resolution line in the OSD; audio: it
    // becomes the state line under the record.
    if (this->metaLabel) {
        this->metaLabel->setText(text);
        return;
    }
    if (this->stage) this->stage->setStatus(text);
}

void PlayerPage::armLoadingWatchdog() {
    this->cancelLoadingWatchdog();
    this->loadingTimer = brls::delay(
        kLoadingWatchdogMs, [this, alive = this->alive] {
            if (!*alive) return;
            this->loadingTimer = 0;
            this->onLoadingTimeout();
        });
}

void PlayerPage::cancelLoadingWatchdog() {
    if (this->loadingTimer) {
        brls::cancelDelay(this->loadingTimer);
        this->loadingTimer = 0;
    }
}

/// mpv 在「连首块都读不到」的干等状态下既不报 loaded 也不报 error —— 它就是
/// 不出事件。没有这个看门狗，画面会一直转圈，用户只能 home 出去。
void PlayerPage::onLoadingTimeout() {
    logDebug("player: loading watchdog fired '" + this->file.name + "'");
    TraceLog::instance().add("player: loading watchdog fired");
    ErrorLog::instance().write(
        "player: loading timeout provider=" +
        (this->provider ? this->provider->id() : std::string("none")) +
        " url=" + this->lastUrl);

    // 直链是带签名的一次性链接，TLS 半死后 ffmpeg 不会重连（stream-lavf-o 关
    // 了 reconnect，那是为 SMB 的 reopen 崩溃加的）。换成原始直链再试一次：
    // 转码流走的是另一组 CDN，绕开刚才那条死掉的路。
    if (!this->triedOriginalLink && this->streams.size() > 1) {
        this->triedOriginalLink = true;
        logDebug("player: watchdog retrying with the original link");
        TraceLog::instance().add("player: watchdog retry original link");
        this->setStatus("cloud/player/loading"_i18n);
        this->playOriginal();
        return;
    }

    this->setStatus("cloud/player/loading_timeout"_i18n);
    this->showOsd(false);
}

void PlayerPage::loadTrackDetails() {
    if (!this->stage) return;
    AudioName info = describeAudio(this->file.name);
    std::string album;
    std::string detail;

#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    // The tags carry the real title / artist; the file name may be an ASCII
    // fallback ("_14.mp4", "download.flac") or a plain track number.
    const std::string tagTitle = mpv.getString("metadata/by-key/title");
    const std::string tagArtist = mpv.getString("metadata/by-key/artist");
    if (!tagTitle.empty()) info.title = tagTitle;
    if (!tagArtist.empty()) info.artist = tagArtist;
    album = mpv.getString("metadata/by-key/album");
    // The sleeve line reads better with the release year next to the album;
    // tags usually carry "2016" or "2016-11-25", so only the year is kept.
    std::string year = mpv.getString("metadata/by-key/date");
    if (year.size() > 4) year.resize(4);
    for (char c : year) {
        if (c < '0' || c > '9') {
            year.clear();
            break;
        }
    }
    if (!year.empty()) album = album.empty() ? year : album + "  ·  " + year;

    std::string codec = mpv.getString("file-format");
    if (codec.empty()) {
        const size_t dot = this->file.name.find_last_of('.');
        if (dot != std::string::npos)
            codec = this->file.name.substr(dot + 1);
    }
    for (char& c : codec) c = (char)toupper((unsigned char)c);

    auto append = [&detail](const std::string& part) {
        if (part.empty()) return;
        if (!detail.empty()) detail += "  ·  ";
        detail += part;
    };
    append(codec);

    const int64_t rate = mpv.getInt("audio-params/samplerate") > 0
                             ? mpv.getInt("audio-params/samplerate")
                             : mpv.getInt("audio-samplerate");
    if (rate > 0) {
        char buffer[32];
        if (rate % 1000 == 0)
            snprintf(buffer, sizeof(buffer), "%lld kHz",
                     (long long)(rate / 1000));
        else
            snprintf(buffer, sizeof(buffer), "%.1f kHz", (double)rate / 1000.0);
        append(buffer);
    }
    double bitrate = mpv.getDouble("audio-bitrate");
    if (bitrate <= 0 && this->file.size > 0) {
        // Local files often report no bitrate; average size over duration is
        // close enough and always available.
        const double seconds = this->mediaDuration();
        if (seconds > 1.0)
            bitrate = (double)this->file.size * 8.0 / seconds;
    }
    if (bitrate > 0) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%lld kbps",
                 (long long)(bitrate / 1000.0 + 0.5));
        append(buffer);
    }
#endif

    if (this->file.size > 0) {
        char buffer[32];
        if (this->file.size >= (1ULL << 30))
            snprintf(buffer, sizeof(buffer), "%.1f GB",
                     (double)this->file.size / (double)(1ULL << 30));
        else
            snprintf(buffer, sizeof(buffer), "%.1f MB",
                     (double)this->file.size / (1024.0 * 1024.0));
        detail += detail.empty() ? "" : "  ·  ";
        detail += buffer;
    }

    this->resolvedTitle = info.title;
    this->resolvedArtist = info.artist;
    this->stage->setTrackInfo(info.title, info.artist, album, detail);
    this->fetchStoreMeta();

    fetchLyrics(info.title, info.artist, album,
                (double)this->mediaDuration(),
                [this, alive = this->alive](const std::string& lrc) {
                    if (!*alive || !this->stage) return;
                    this->stage->setLyrics(lrc);
                });
}

void PlayerPage::fetchStoreMeta() {
    if (!this->stage) return;
    const AudioName fallback = describeAudio(this->file.name);
    const std::string title =
        this->resolvedTitle.empty() ? fallback.title : this->resolvedTitle;
    const std::string artist =
        this->resolvedArtist.empty() ? fallback.artist : this->resolvedArtist;
    fetchMusicMeta(title, artist,
                   [this, alive = this->alive](const MusicMeta& meta) {
                       if (!*alive || !this->stage) return;
                       this->stage->applyMeta(meta.album, meta.year,
                                              meta.coverPath);
                       // The album wall lives off the same record, so hand it
                       // the scraped artwork instead of looking it up again.
                       if (!meta.coverPath.empty())
                           ListeningStore::instance().setCover(
                               this->provider, this->playlist,
                               this->playlistIndex, meta.coverPath);
                   });
}

void PlayerPage::publishPerfStats() {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    cloud::PlayerPerfStats stats;
    if (this->isAudio) {
        stats.audio = true;
        stats.codec = mpv.getString("audio-params/format");
        if (stats.codec.empty()) stats.codec = mpv.getString("audio-codec-name");
        stats.sampleRate = (int)mpv.getInt("audio-params/samplerate");
        stats.channels = (int)mpv.getInt("audio-params/channel-count");
        if (stats.channels <= 0)
            stats.channels = (int)mpv.getInt("audio-out-params/channel-count");
        stats.cacheSeconds = mpv.getDouble("demuxer-cache-duration");
        if (stats.codec.empty() && stats.sampleRate <= 0 &&
            stats.channels <= 0) {
            cloud::clearPlayerPerfStats();
            return;
        }
        cloud::setPlayerPerfStats(stats);
        return;
    }
    stats.codec = mpv.getString("video-format");
    stats.width = (int)mpv.getInt("video-params/w");
    stats.height = (int)mpv.getInt("video-params/h");
    if (stats.codec.empty() || stats.width <= 0 || stats.height <= 0) {
        cloud::clearPlayerPerfStats();
        return;
    }
    stats.fps = mpv.getDouble("container-fps");
    if (stats.fps <= 0) stats.fps = mpv.getDouble("estimated-vf-fps");
    const std::string hwdec = mpv.getString("hwdec-current");
    stats.hwdec = (hwdec.empty() || hwdec == "no") ? "SW" : hwdec;
    // One line per playback, so a crash report can be matched with the decoder
    // that was really used (mpv.log is held open by mpv and unreadable).
    if (stats.hwdec != this->loggedHwdec) {
        this->loggedHwdec = stats.hwdec;
        ErrorLog::instance().write(
            "player: hwdec=" + stats.hwdec + " format=" + stats.codec + " " +
            std::to_string(stats.width) + "x" +
            std::to_string(stats.height));
    }
    // Any hardware decoder is preferable to decoding a 4K stream on the CPU:
    // retry once with copy-back, and log the heap because a rejected decoder is
    // usually the frame pool not fitting rather than an unsupported codec.
    if (stats.hwdec == "SW" && !this->triedCopyBack) {
        this->retryWithCopyBack();
        cloud::clearPlayerPerfStats();
        return;
    }
    stats.droppedFrames = mpv.getInt("frame-drop-count");
    stats.cacheSeconds = mpv.getDouble("demuxer-cache-duration");
    cloud::setPlayerPerfStats(stats);

    // Live diagnostics: mpv.log is held open by mpv and cannot be read over the
    // LAN share while the player runs, so cache depth / throughput / drops are
    // mirrored into the trace log, which stays readable.
    canaryArm();
    const auto now = std::chrono::steady_clock::now();
    if (now - this->lastPerfTrace >= std::chrono::seconds(5)) {
        this->lastPerfTrace = now;
        canaryCheck(mpv.getDouble("playback-time"));
        const std::string heap = heapText();
        // dfd / disp / fps / app 用来区分三种「跟不上」：dfd 涨 = 解码器；
        // drop 涨而 dfd 不涨 = 显示/渲染这一侧；app（主循环每秒帧数）低于
        // 片源帧率 = 整个 UI 循环都跑不动，60fps 片源首先受害。
        char line[300];
        snprintf(line, sizeof(line),
                 "perf: cache=%.1fs spd=%lldKB/s drop=%lld dfd=%lld "
                 "disp=%.1f fps=%.1f app=%zu paused=%d %dx%d %s",
                 mpv.getDouble("demuxer-cache-duration"),
                 (long long)(mpv.getInt("cache-speed") / 1024),
                 (long long)mpv.getInt("frame-drop-count"),
                 (long long)mpv.getInt("decoder-frame-drop-count"),
                 mpv.getDouble("display-fps"), stats.fps,
                 brls::Application::getFPS(),
                 (int)mpv.getInt("paused-for-cache"), stats.width,
                 stats.height, heap.c_str());
        TraceLog::instance().add(line);
    }
#endif
}

void PlayerPage::updateOsd() {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();

    if (this->isAudio) {
        this->publishPerfStats();
        if (!this->stage) return;
        const double duration = this->mediaDuration();
        const bool running = !mpv.isPaused() && !mpv.isStopped();
        this->stage->setPlaying(running);
        this->stage->setProgress(mpv.playback_time, duration);
        // The tags are only readable once mpv opened the file.
        if ((duration > 0 || mpv.playback_time > 0.5) &&
            !this->stage->hasDetails())
            this->loadTrackDetails();
        MusicSession::instance().setPlaying(running);

        // A loading / error line set through setStatus wins until it is
        // cleared; otherwise the stage shows the loop / speed / paused state.
        if (this->statusOverride) return;
        std::string text;
        if (this->loopMode != LoopMode::Off) text = this->loopLabel();
        if (this->playbackSpeed != 1.0) {
            if (!text.empty()) text += "  ·  ";
            text += speedText(this->playbackSpeed);
        }
        if (mpv.isPaused()) {
            if (!text.empty()) text += "  ·  ";
            text += "cloud/player/paused"_i18n;
        }
        this->stage->setStatus(text);
        return;
    }

    if (mpv.isStopped()) {
        cloud::clearPlayerPerfStats();
        return;
    }
    this->publishPerfStats();

    // Once the picture is running the arc must go away even if the status line
    // was never cleared.
    if (this->spinner && mpv.playback_time > 0)
        this->spinner->setVisibility(brls::Visibility::GONE);

    const double duration = this->mediaDuration();
    if (this->seekBar)
        this->seekBar->setProgress(duration > 0
                                       ? (float)(mpv.playback_time / duration)
                                       : 0.0f);
    if (this->elapsedLabel)
        this->elapsedLabel->setText(
            wiliwili::sec2Time((int64_t)mpv.playback_time));
    if (this->durationLabel)
        this->durationLabel->setText(
            duration > 0 ? wiliwili::sec2Time((int64_t)duration) : "--:--");

    if (!this->metaLabel || this->statusOverride) return;
    std::string meta;
    // Episode numbers first: on a series queue "第 3 集 · 3/12" reads better
    // than the plain file counter alone.
    if (this->episodeQueue) meta = this->episodeLabel();
    if (this->playlist.size() > 1) {
        if (!meta.empty()) meta += "  ·  ";
        meta += std::to_string(this->playlistIndex + 1) + "/" +
                std::to_string(this->playlist.size());
    }
    if (this->streamIndex >= 0 && this->streamIndex < (int)this->streams.size()) {
        if (!meta.empty()) meta += "  ·  ";
        meta += this->streams[this->streamIndex].resolution;
    }
    if (this->loopMode != LoopMode::Off) {
        if (!meta.empty()) meta += "  ·  ";
        meta += this->loopLabel();
    }
    if (this->playbackSpeed != 1.0) {
        if (!meta.empty()) meta += "  ·  ";
        meta += speedText(this->playbackSpeed);
    }
    if (mpv.isPaused()) {
        if (!meta.empty()) meta += "  ·  ";
        meta += "cloud/player/paused"_i18n;
    }
    this->metaLabel->setText(meta);
#endif
}

double PlayerPage::mediaDuration() const {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.duration > 0) return mpv.duration;
#endif
    return this->streamDuration;
}

void PlayerPage::seekBy(int64_t seconds) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.isStopped()) return;
    mpv.seekRelative(seconds);
    // Show the target position right away: on a remote stream the next
    // playback-time update can take a moment to arrive.
    double target = mpv.playback_time + (double)seconds;
    if (target < 0) target = 0;
    const double duration = this->mediaDuration();
    if (duration > 0 && target > duration) target = duration;

    if (this->seekBar && duration > 0)
        this->seekBar->setProgress((float)(target / duration));
    if (this->stage && duration > 0)
        this->stage->setProgress(target, duration);
    if (this->elapsedLabel)
        this->elapsedLabel->setText(wiliwili::sec2Time((int64_t)target));
    if (this->durationLabel)
        this->durationLabel->setText(
            duration > 0 ? wiliwili::sec2Time((int64_t)duration) : "--:--");
    if (this->metaLabel)
        this->metaLabel->setText(seconds > 0 ? "cloud/player/forward"_i18n
                                             : "cloud/player/backward"_i18n);
    if (this->stage)
        this->showPlayerMessage(seconds > 0 ? "cloud/player/forward"_i18n
                                           : "cloud/player/backward"_i18n);
    this->showOsd();
#else
    (void)seconds;
#endif
}

void PlayerPage::adjustVolume(int delta) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.isStopped()) return;
    int shown = -1;
#ifdef __SWITCH__
    // Prefer the console's own volume, so the OSD number matches the system
    // slider and the change is audible outside the player too.
    shown = SystemVolumeControl::instance().step(delta);
#endif
    if (shown < 0) {
        // Fallback: scale mpv only. VIDEO_VOLUME is updated synchronously by
        // setVolume, unlike the observed property, so fast presses still step.
        int value = nxkit::MPVCore::VIDEO_VOLUME + delta;
        if (value < 0) value = 0;
        if (value > 100) value = 100;
        mpv.setVolume(value);
        shown = value;
    }
    if (this->isAudio)
        this->showPlayerMessage("cloud/player/volume"_i18n + " " +
                                std::to_string(shown));
    else
        this->showVolume(shown);
    // Remembered for the mpv fallback path; the console keeps its own level.
    nxkit::Config::instance().setInt("player.volume", shown);
    nxkit::Config::instance().save();
#else
    (void)delta;
#endif
}

void PlayerPage::showVolume(int percent) {
    this->volumePercent = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    this->volumeVisible = true;
    if (this->volumeTimer) brls::cancelDelay(this->volumeTimer);
    this->volumeTimer = brls::delay(1400, [this, alive = this->alive] {
        if (!*alive) return;
        this->volumeTimer = 0;
        this->volumeVisible = false;
    });
}

/// Vertical meter on the left edge, vertically centred, so the volume change is
/// readable without covering the middle of the picture.
void PlayerPage::drawVolume(NVGcontext* vg, float x, float y, float width,
                            float height) {
    if (this->isAudio || !this->volumeVisible || this->volumePercent < 0)
        return;

    const float barWidth = 8.0f;
    const float barHeight = 190.0f;
    const float bx = x + 34.0f;
    const float by = y + (height - barHeight) * 0.5f;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx, by, barWidth, barHeight, barWidth * 0.5f);
    nvgFillColor(vg, nvgRGBA(255, 255, 255, 54));
    nvgFill(vg);

    const float level = barHeight * (float)this->volumePercent / 100.0f;
    if (level > 0.5f) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, bx, by + barHeight - level, barWidth, level,
                       barWidth * 0.5f);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 235));
        nvgFill(vg);
    }

    nvgFontFaceId(vg, brls::Application::getDefaultFont());
    nvgFontSize(vg, 20.0f);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    nvgFillColor(vg, nvgRGBA(255, 255, 255, 225));
    const std::string value = std::to_string(this->volumePercent);
    nvgText(vg, bx + barWidth + 12.0f, by + barHeight * 0.5f, value.c_str(),
            nullptr);
}

void PlayerPage::showOsd(bool autoHide) {
    if (this->osdTimer) {
        brls::cancelDelay(this->osdTimer);
        this->osdTimer = 0;
    }
    if (this->isAudio || !this->osdPanel) return;

    this->osdPanel->setVisibility(brls::Visibility::VISIBLE);
    if (!autoHide) return;

    // Hide again after a few seconds of uninterrupted playback.
    this->osdTimer = brls::delay(4200, [this, alive = this->alive] {
        if (!*alive) return;
        this->osdTimer = 0;
#ifdef NXKIT_WITH_MPV
        auto& mpv = nxkit::MPVCore::instance();
        if (mpv.isStopped() || mpv.isPaused()) return;
#endif
        if (this->osdPanel)
            this->osdPanel->setVisibility(brls::Visibility::GONE);
    });
}

void PlayerPage::showPlayerMessage(const std::string& text) {
    const int token = ++this->messageToken;
    // The audio stage has no hint label: transient feedback ("音量 60") takes
    // over its state line and falls back to the loop / paused state after a
    // moment.
    if (this->stage) {
        this->setStatus(text);
        brls::delay(3000, [this, alive = this->alive, token] {
            if (!*alive || token != this->messageToken) return;
            this->setStatus("");
            this->updateOsd();
        });
        return;
    }
    if (!this->hintLabel) return;
    const std::string hint = this->showKeyHint
                                 ? (this->liveChannelSwitch
                                        ? "cloud/tv/hint"_i18n
                                        : "cloud/player/hint_video"_i18n)
                                 : std::string();
    this->hintLabel->setText(text);
    this->showOsd();
    brls::delay(3000, [this, alive = this->alive, hint, token] {
        if (!*alive || token != this->messageToken) return;
        if (this->hintLabel) this->hintLabel->setText(hint);
    });
}

void PlayerPage::showQualityMenu() {
#ifdef NXKIT_WITH_MPV
    logDebug("player: Y pressed, streams=" + std::to_string(this->streams.size()));
    if (this->streams.empty()) {
        // The transcode request failed earlier (the CDN sometimes answers 400)
        // and playback fell back to the raw download link. Ask again on demand
        // instead of silently ignoring the key.
        this->provider->videoStreams(
            this->file.id,
            [this, alive = this->alive](const std::vector<VideoStream>& streams,
                                        const std::string& def,
                                        const std::string& error) {
                brls::sync([this, alive, streams, def, error] {
                    if (!*alive) return;
                    logDebug("player: quality refetch n=" +
                             std::to_string(streams.size()) + " err=" + error);
                    if (streams.empty() || !error.empty()) {
                        brls::Application::notify(
                            "cloud/player/no_quality"_i18n);
                        return;
                    }
                    this->streams = streams;
                    this->streamIndex = 0;
                    for (size_t i = 0; i < streams.size(); i++) {
                        if (streams[i].resolution == def) {
                            this->streamIndex = (int)i;
                            break;
                        }
                    }
                    this->presentQualityMenu();
                });
            });
        return;
    }
    this->presentQualityMenu();
#endif
}

void PlayerPage::presentQualityMenu() {
#ifdef NXKIT_WITH_MPV
    std::vector<std::string> names;
    for (const auto& s : this->streams) {
        // Transcoded playlists only carry a quality name, original files
        // carry a resolution too.
        if (s.width > 0 && s.height > 0)
            names.push_back(s.resolution + "  " + std::to_string(s.width) +
                            "x" + std::to_string(s.height));
        else
            names.push_back(s.resolution);
    }
    // A Dropdown is a full screen view, it only becomes visible once pushed as
    // an activity (see the borealis demo).
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/quality"_i18n, names,
        [this](int selected) {
            if (selected < 0 || selected >= (int)this->streams.size() ||
                selected == this->streamIndex)
                return;
            this->streamIndex = selected;
            this->streamDuration = (double)this->streams[selected].duration;
            this->startUrl(this->streams[selected].url,
                           this->provider->playbackHeaders());
        },
        this->streamIndex);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::showSpeedMenu() {
#ifdef NXKIT_WITH_MPV
    static const double kSpeeds[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};
    const int count = (int)(sizeof(kSpeeds) / sizeof(kSpeeds[0]));

    std::vector<std::string> items;
    int current = 2;
    for (int i = 0; i < count; i++) {
        items.push_back(speedText(kSpeeds[i]));
        if (std::fabs(kSpeeds[i] - this->playbackSpeed) < 1e-6) current = i;
    }

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/speed"_i18n, items,
        [this](int selected) {
            if (selected < 0 || selected >= count) return;
            this->applySpeed(kSpeeds[selected]);
        },
        current);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::applySpeed(double speed) {
#ifdef NXKIT_WITH_MPV
    this->playbackSpeed = speed;
    nxkit::MPVCore::instance().setSpeed(speed);
#endif
    this->storePlaybackSettings();
    this->showOsd();
    this->showPlayerMessage(brls::getStr("cloud/player/speed_on", speedText(speed)));
    this->updateOsd();
}

void PlayerPage::showAspectMenu() {
#ifdef NXKIT_WITH_MPV
    std::vector<std::string> items;
    for (int i = 0; i < kAspectCount; i++)
        items.push_back(aspectLabel(kAspects[i]));

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/aspect"_i18n, items,
        [this, alive = this->alive](int selected) {
            if (!*alive) return;
            this->applyAspect(selected, true);
        },
        this->aspectIndex);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::showLoudnormMenu() {
#ifdef NXKIT_WITH_MPV
    std::vector<std::string> items;
    for (int i = 0; i < kLoudnormCount; i++)
        items.push_back(loudnormLabel(i));

    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/loudnorm"_i18n, items,
        [this, alive = this->alive](int selected) {
            if (!*alive) return;
            if (selected < 0 || selected >= kLoudnormCount) return;
            this->loudnormIndex = selected;
            // mpv 只在解码器启动时读 audio-filter，改完要重启当前解码器，
            // 否则要等下一部片才生效。
            nxkit::MPVCore::LOUDNORM_NORM =
                selected > 0 ? kLoudnormValues[selected] : std::string();
            nxkit::MPVCore::instance().applyAudioFilter();
            this->storePlaybackSettings();
            this->showPlayerMessage(loudnormLabel(selected));
            this->showOsd();
        },
        this->loudnormIndex);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::showEqMenu() {
#ifdef NXKIT_WITH_MPV
    std::vector<std::string> items;
    for (int i = 0; i < kEqPresetCount; i++)
        items.push_back(brls::getStr(kEqPresets[i].key));

    const int current = eqPresetIndex(this->eqGains);
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/eq"_i18n, items,
        [this, alive = this->alive](int selected) {
            if (!*alive) return;
            if (selected < 0 || selected >= kEqPresetCount) return;
            this->eqGains.assign(kEqPresets[selected].gains,
                                 kEqPresets[selected].gains + 8);
            // 与响度归一同一套下发路径：mpv 起播时才读 audio-filter。
            nxkit::MPVCore::EQ_GAINS = this->eqGains;
            nxkit::MPVCore::instance().applyAudioFilter();
            this->storePlaybackSettings();
            this->showPlayerMessage(brls::getStr(kEqPresets[selected].key));
            this->showOsd();
        },
        current >= 0 ? current : 0);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::applyAspect(int index, bool notify) {
    if (index < 0 || index >= kAspectCount) return;
    this->aspectIndex = index;
    this->storePlaybackSettings();
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    const AspectOption& option = kAspects[index];
    if (option.value) {
        mpv.command_async("set", "keepaspect", "yes");
        mpv.command_async("set", "video-aspect-override", option.value);
    } else {
        // "Stretch": ignore the source ratio and fill the screen.
        mpv.command_async("set", "keepaspect", "no");
        mpv.command_async("set", "video-aspect-override", "no");
    }
#endif
    if (!notify) return;
    this->showOsd();
    this->showPlayerMessage(aspectLabel(kAspects[index]));
    this->updateOsd();
}

void PlayerPage::requestSubtitles() {
    this->subtitles.clear();
    this->subtitleIndex = -1;
    this->activeSubtitlePath.clear();
    this->subtitleScanId = this->file.id;
    this->subtitleScanStem = stemOf(this->file.name);
    this->subtitleScanPage = 0;
    if (!this->provider || this->file.parentId.empty()) {
        logDebug("player: subtitle scan skipped (no parent dir)");
        return;
    }
    this->fetchSubtitlePage();
}

void PlayerPage::fetchSubtitlePage() {
    const std::string fileId = this->subtitleScanId;
    const std::string parentId = this->file.parentId;
    const std::string stem = this->subtitleScanStem;
    const int page = ++this->subtitleScanPage;
    logDebug("player: subtitle scan dir=" + parentId + " page=" +
             std::to_string(page));
    this->provider->listFiles(
        parentId, page, 100,
        [this, alive = this->alive, fileId, stem, page](
            const std::vector<DriveFile>& files, int total,
            const std::string& error) {
            brls::sync([this, alive, fileId, stem, page, files, total, error] {
                if (!*alive) return;
                if (this->subtitleScanId != fileId) return;
                if (!error.empty()) {
                    logDebug("player: subtitle scan err=" + error);
                    return;
                }

                int matched = -2;  // -2: nothing yet
                for (const auto& file : files) {
                    if (file.isDir || !isSubtitleName(file.name)) continue;
                    this->subtitles.push_back(file);
                    if (matched == -2 && subtitleMatchesVideo(stem, file.name))
                        matched = (int)this->subtitles.size() - 1;
                }

                // Big folders paginate; two extra pages cover a whole season
                // of episodes with their subtitle files.
                bool more =
                    !files.empty() && page < 3 &&
                    (total < 0 ? files.size() >= 100 : page * 100 < total);
                if (more) {
                    this->fetchSubtitlePage();
                    return;
                }

                logDebug("player: subtitles n=" +
                         std::to_string(this->subtitles.size()));
                if (this->subtitles.empty()) return;
                // Auto-load the same-name subtitle, or the only one around.
                if (matched == -2 && this->subtitles.size() == 1) matched = 0;
                if (matched >= 0 && this->subtitlesEnabled)
                    this->selectSubtitle(matched);
            });
        });
}

/// Human readable name of an embedded track: its title, its language or a
/// plain fallback when the container carries neither.
std::string PlayerPage::trackText(const MediaTrack& track) {
    std::string text = track.title;
    if (!track.lang.empty() && track.lang != text)
        text = text.empty() ? track.lang : text + " (" + track.lang + ")";
    if (text.empty()) text = "Track " + std::to_string(track.id);
    if (!track.codec.empty()) text += " · " + track.codec;
    return text;
}

void PlayerPage::scanTracks() {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    this->audioTracks.clear();
    this->embeddedSubtitles.clear();
    if (mpv.isStopped()) return;

    // aid / sid hold the id of the active track, "no" when disabled. Track
    // entries themselves are read through track-list/<n>/... properties; format
    // flags are requested as strings because mpv only converts those to int64
    // reliably for numeric properties.
    auto parseId = [](const std::string& value) -> int64_t {
        return (value.empty() || value == "no") ? -1 : atoll(value.c_str());
    };
    const int64_t audioId = parseId(mpv.getString("aid"));
    const int64_t subId = parseId(mpv.getString("sid"));

    const int64_t count = mpv.getInt("track-list/count");
    for (int64_t i = 0; i < count; i++) {
        const std::string prefix = "track-list/" + std::to_string(i) + "/";
        const std::string type = mpv.getString(prefix + "type");
        if (type != "audio" && type != "sub") continue;
        // External subtitles are the files this page adds itself; they are
        // already listed separately in the menu.
        if (type == "sub" && mpv.getString(prefix + "external") == "yes") continue;

        MediaTrack track;
        track.id = mpv.getInt(prefix + "id");
        track.title = mpv.getString(prefix + "title");
        track.lang = mpv.getString(prefix + "lang");
        track.codec = mpv.getString(prefix + "codec");
        if (type == "audio") {
            track.selected = track.id == audioId;
            this->audioTracks.push_back(std::move(track));
        } else {
            track.selected = track.id == subId;
            this->embeddedSubtitles.push_back(std::move(track));
        }
    }
    logDebug("player: tracks audio=" + std::to_string(this->audioTracks.size()) +
             " sub=" + std::to_string(this->embeddedSubtitles.size()));
#endif
}

void PlayerPage::showTrackMenu() {
#ifdef NXKIT_WITH_MPV
    // Pick up tracks added after load (mpv exposes HLS subtitle groups late).
    this->scanTracks();

    bool subSelected = this->subtitleIndex >= 0;
    for (const auto& track : this->embeddedSubtitles)
        subSelected = subSelected || track.selected;
    if (this->subtitles.empty() && this->embeddedSubtitles.empty() &&
        this->audioTracks.empty()) {
        this->showPlayerMessage("cloud/player/track_none"_i18n);
        return;
    }

    enum class Kind { Off, EmbeddedSub, FileSub, Audio, Header };
    struct Item {
        Kind kind;
        int index;
        /// mpv track id for embedded entries; index would go stale when the
        /// stream reloads while the menu is open.
        int64_t trackId;
    };

    std::vector<std::string> names;
    std::vector<Item> items;
    // The menu starts with "subtitles off" so a mis-downloaded track can be
    // hidden without leaving the video.
    names.push_back(std::string(subSelected ? "   " : "▶ ") +
                    "cloud/player/subtitle_off"_i18n);
    items.push_back({Kind::Off, -1, 0});

    for (size_t i = 0; i < this->embeddedSubtitles.size(); i++) {
        const MediaTrack& track = this->embeddedSubtitles[i];
        names.push_back(std::string(track.selected ? "▶ " : "   ") +
                        brls::getStr("cloud/player/track_embedded") + " · " +
                        trackText(track));
        items.push_back({Kind::EmbeddedSub, (int)i, track.id});
    }
    for (size_t i = 0; i < this->subtitles.size(); i++) {
        names.push_back(std::string((int)i == this->subtitleIndex ? "▶ " : "   ") +
                        brls::getStr("cloud/player/track_file") + " · " +
                        this->subtitles[i].name);
        items.push_back({Kind::FileSub, (int)i, 0});
    }
    if (!this->audioTracks.empty()) {
        names.push_back("── " + brls::getStr("cloud/player/track_audio") + " ──");
        items.push_back({Kind::Header, -1, 0});
        for (size_t i = 0; i < this->audioTracks.size(); i++) {
            const MediaTrack& track = this->audioTracks[i];
            names.push_back(std::string(track.selected ? "▶ " : "   ") +
                            trackText(track));
            items.push_back({Kind::Audio, (int)i, track.id});
        }
    }

    // Highlight the currently active entry.
    int current = 0;
    for (size_t i = 0; i < names.size(); i++) {
        if (names[i].compare(0, 4, "▶ ") == 0) {
            current = (int)i;
            break;
        }
    }

    // The Dropdown callback copies the item table, so share it by value.
    auto entries = std::make_shared<std::vector<Item>>(std::move(items));
    brls::Dropdown* dropdown = new brls::Dropdown(
        "cloud/player/track"_i18n, names,
        [this, alive = this->alive, entries](int selected) {
            if (!*alive) return;
            if (selected < 0 || selected >= (int)entries->size()) return;
            const Item& item = (*entries)[selected];
            switch (item.kind) {
                case Kind::Off:
                    this->selectSubtitle(-1);
                    break;
                case Kind::EmbeddedSub:
                    this->selectEmbeddedSubtitle(item.trackId);
                    break;
                case Kind::FileSub:
                    this->selectSubtitle(item.index);
                    break;
                case Kind::Audio:
                    this->selectAudioTrack(item.trackId);
                    break;
                default:
                    break;
            }
        },
        current);
    brls::Application::pushActivity(new brls::Activity(dropdown));
#endif
}

void PlayerPage::selectEmbeddedSubtitle(int64_t trackId) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    // An embedded track replaces any downloaded subtitle file.
    this->subtitleIndex = -1;
    this->activeSubtitlePath.clear();
    this->pendingSubtitlePath.clear();
    this->subtitlesEnabled = trackId >= 0;
    this->storePlaybackSettings();

    std::string label;
    for (auto& track : this->embeddedSubtitles) {
        track.selected = track.id == trackId;
        if (track.selected) label = trackText(track);
    }
    mpv.command_async("set", "sid",
                      trackId < 0 ? std::string("no") : std::to_string(trackId));
    mpv.command_async("set", "sub-visibility", trackId < 0 ? "no" : "yes");
    this->showOsd();
    this->showPlayerMessage(
        "cloud/player/subtitle_switched"_i18n + (label.empty() ? "" : " " + label));
    this->updateOsd();
#endif
}

void PlayerPage::selectAudioTrack(int64_t trackId) {
#ifdef NXKIT_WITH_MPV
    if (trackId < 0) return;
    auto& mpv = nxkit::MPVCore::instance();
    std::string label;
    for (auto& track : this->audioTracks) {
        track.selected = track.id == trackId;
        if (track.selected) label = trackText(track);
    }
    mpv.command_async("set", "aid", std::to_string(trackId));
    logDebug("player: audio track -> " + std::to_string(trackId));
    this->showOsd();
    this->showPlayerMessage(
        "cloud/player/audio_switched"_i18n + (label.empty() ? "" : " " + label));
    this->updateOsd();
#endif
}

void PlayerPage::selectSubtitle(int index) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (index < 0 || index >= (int)this->subtitles.size()) {
        this->subtitleIndex = -1;
        this->activeSubtitlePath.clear();
        this->pendingSubtitlePath.clear();
        // Remember "subtitles off" so the next video does not turn them back
        // on by itself.
        this->subtitlesEnabled = false;
        this->storePlaybackSettings();
        // Also drop an embedded subtitle track that may be selected.
        mpv.command_async("set", "sid", "no");
        mpv.command_async("set", "sub-visibility", "no");
        this->showPlayerMessage("cloud/player/subtitle_off"_i18n);
        return;
    }
    if (!this->provider) return;

    const DriveFile sub = this->subtitles[index];
    const std::string fileId = this->file.id;
    this->subtitlesEnabled = true;
    this->storePlaybackSettings();
    logDebug("player: subtitle load '" + sub.name + "'");
    this->provider->downloadInfo(
        sub.id,
        [this, alive = this->alive, fileId, sub, index](
            const std::string& url, const std::string& headers,
            const std::string& error) {
            brls::sync([this, alive, fileId, sub, index, url, headers, error] {
                if (!*alive) return;
                if (this->file.id != fileId) return;
                if (!error.empty() || url.empty()) {
                    logDebug("player: subtitle url err=" + error);
                    this->showPlayerMessage(
                        "cloud/player/subtitle_failed"_i18n);
                    return;
                }
                const std::string ext = extensionOf(sub.name);
                // Download and re-encode off the main thread, mpv only eats
                // UTF-8 subtitles and Chinese releases are often GBK.
                cpr::async([this, alive, fileId, sub, index, url, headers,
                            ext] {
                    std::string body;
                    std::string reason;
                    try {
                        nxkit::HttpClient client;
                        client.setHeaderBlock(headers);
                        client.setTimeout(30000);
                        nxkit::HttpResult result = client.get(url);
                        if (result.ok) {
                            body = std::move(result.body);
                        } else {
                            reason = "http " + std::to_string(result.status);
                            if (!result.error.empty())
                                reason += " " + result.error;
                        }
                    } catch (const std::exception& e) {
                        reason = std::string("net ") + e.what();
                    }
                    logDebug("player: subtitle dl bytes=" +
                             std::to_string(body.size()) + " reason=" + reason);

                    std::string path;
                    if (!body.empty()) {
                        body = subtitleToUtf8(body);
                        nxkit::ensureDirectory(nxkit::dataPath("subtitles/"));
                        // Baidu uses the full path as the file id, so the id
                        // cannot be dropped into a flat directory verbatim.
                        std::string stem = sub.id;
                        for (char& c : stem) {
                            bool keep = (c >= 'a' && c <= 'z') ||
                                        (c >= 'A' && c <= 'Z') ||
                                        (c >= '0' && c <= '9') || c == '.' ||
                                        c == '-' || c == '_';
                            if (!keep) c = '_';
                        }
                        if (stem.size() > 96) stem = stem.substr(stem.size() - 96);
                        path = nxkit::dataPath("subtitles/" + stem + "." +
                                               (ext.empty() ? "srt" : ext));
                        std::ofstream out(path, std::ios::binary |
                                                    std::ios::trunc);
                        if (out) {
                            out.write(body.data(), (std::streamsize)body.size());
                            if (!out.good()) path.clear();
                        } else {
                            path.clear();
                        }
                        if (path.empty()) reason = "write";
                    } else if (reason.empty()) {
                        reason = "empty body";
                    }

                    brls::sync([this, alive, fileId, sub, index, path,
                                reason] {
                        if (!*alive) return;
                        if (this->file.id != fileId) return;
                        if (path.empty()) {
                            logDebug("player: subtitle save failed: " + reason);
                            this->showPlayerMessage(
                                "cloud/player/subtitle_failed"_i18n);
                            return;
                        }
                        auto& mpv = nxkit::MPVCore::instance();
                        this->subtitleIndex = index;
                        this->activeSubtitlePath = path;
                        if (mpv.isStopped()) {
                            this->pendingSubtitlePath = path;
                            this->showPlayerMessage(
                                "cloud/player/subtitle_loaded"_i18n + " " +
                                sub.name);
                            return;
                        }
                        const int64_t before = mpv.getInt("track-list/count");
                        mpv.command_async("sub-add", path, "select");
                        mpv.command_async("set", "sub-visibility", "yes");
                        this->showOsd();
                        // mpv adds tracks asynchronously: check that the file
                        // really landed instead of failing silently.
                        brls::delay(1500, [this, alive, fileId, before, sub] {
                            if (!*alive) return;
                            if (this->file.id != fileId) return;
                            auto& mpv = nxkit::MPVCore::instance();
                            int64_t tracks = mpv.getInt("track-list/count");
                            logDebug("player: subtitle tracks=" +
                                     std::to_string(tracks) + " before=" +
                                     std::to_string(before));
                            if (tracks > before)
                                this->showPlayerMessage(
                                    "cloud/player/subtitle_loaded"_i18n + " " +
                                    sub.name);
                            else
                                this->showPlayerMessage(
                                    "cloud/player/subtitle_failed"_i18n);
                        });
                    });
                });
            });
        });
#endif
}

/// Stores the current playback position so the next open resumes here.
bool PlayerPage::savePosition() {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.isStopped() || this->file.id.empty()) return false;
    logDebug("player: save position " +
             std::to_string((int64_t)mpv.playback_time) + "/" +
             std::to_string((int64_t)mpv.duration));
    PlaybackStore::instance().update(this->file.id, mpv.playback_time,
                                     (double)mpv.duration);
    return true;
#else
    return false;
#endif
}

#ifdef __SWITCH__
/// 把整张播放列表的直链解析出来交给模块。模块自带解码，要的是直链而不是
/// DriveFile；解析不出来的条目直接丢掉，剩下能放的按原顺序递过去。
///
/// 当前这首排到最前面，模块就不必理解索引 —— 它的播放列表是纯文本，一行一条。
void PlayerPage::handOverMusicToModule() {
    auto provider = this->provider;
    if (!provider) return;

    std::vector<DriveFile> files = this->playlist;
    if (files.empty()) return;

    auto pending = std::make_shared<std::atomic<size_t>>(files.size());
    auto urls = std::make_shared<std::vector<std::string>>(files.size());
    const size_t currentIndex = this->playlistIndex;

    for (size_t i = 0; i < files.size(); i++) {
        provider->downloadInfo(
            files[i].id,
            [pending, urls, i, currentIndex](const std::string& url,
                                             const std::string&,
                                             const std::string& error) {
                if (!error.empty() && !url.empty())
                    (*urls)[i] = url;
                if (--(*pending) != 0)
                    return;

                std::vector<std::string> playable;
                if (currentIndex < urls->size() &&
                    !(*urls)[currentIndex].empty())
                    playable.push_back((*urls)[currentIndex]);
                for (size_t j = 0; j < urls->size(); j++) {
                    if (j == currentIndex || (*urls)[j].empty())
                        continue;
                    playable.push_back((*urls)[j]);
                }
                if (playable.empty()) return;

                cloud::proSetPlaylist(playable);
                cloud::proSendCommand("play");
            });
    }
}
#endif

void PlayerPage::exitWithChoice() {
    bool running = false;
#ifdef NXKIT_WITH_MPV
    running = !this->playbackEnded && !this->stopOnExit &&
              !nxkit::MPVCore::instance().isStopped();
#endif
    // Nothing left to keep: finished, failed or already stopped.
    if (!running) {
        this->stopOnExit = true;
        brls::Application::popActivity();
        return;
    }

    brls::Dialog* dialog = new brls::Dialog("cloud/player/background_ask"_i18n);
    // B in the dialog cancels the exit, which is what "stay" means here.
    dialog->setCancelable(true);
    dialog->addButton("cloud/player/background_yes"_i18n,
                      [] { brls::Application::popActivity(); });
    dialog->addButton("cloud/player/background_no"_i18n, [this] {
        this->stopOnExit = true;
        brls::Application::popActivity();
    });
    dialog->open();
}

void PlayerPage::draw(NVGcontext* vg, float x, float y, float width,
                      float height, brls::Style style,
                      brls::FrameContext* ctx) {
    // The audio page paints its own immersive backdrop inside AudioStageView.
#ifdef NXKIT_WITH_MPV
    if (!this->isAudio) {
        auto& mpv = nxkit::MPVCore::instance();
        // 视频页自己是透明的（底色不透明就会盖住 blit），起播前那一瞬间露出来
        // 的是主题的浅色底 —— 先清黑，加载期才是黑的。
        mpv.clearBlack();
        // Layout coordinates are content (dp) units: hand the whole content
        // area over, not the framebuffer size. Docked mode runs at a 1.5 scale
        // factor, and mixing pixels in here stretched the video quad past the
        // screen so the picture was cropped.
        if (!mpv.isStopped())
            mpv.draw(brls::Rect(0, 0, (float)brls::Application::contentWidth,
                                (float)brls::Application::contentHeight));
        // draw() runs every frame, unlike updateOsd(), so the throttled cache /
        // throughput line keeps flowing while the picture plays without input.
        if (!mpv.isStopped()) this->publishPerfStats();
        this->drawVolume(vg, x, y, width, height);
    }
#endif
    brls::Box::draw(vg, x, y, width, height, style, ctx);
}

}  // namespace cloud
