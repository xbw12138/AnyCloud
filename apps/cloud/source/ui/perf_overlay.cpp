//
// cloud: optional performance HUD (FPS, frame time, CPU and heap usage).
//
// The text is drawn directly with NanoVG instead of relying on brls::Label
// layout: the HUD lives in an absolutely positioned overlay, and labels there
// never received their measured size in time, leaving an empty panel on screen.
//

#include "cloud/ui/perf_overlay.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#ifdef __SWITCH__
#include <malloc.h>
#include <switch.h>
#include <unistd.h>
#endif

#include "nxkit/config.hpp"

#ifdef __SWITCH__
// Set once while libnx loads the NRO; their difference is the heap ceiling.
// Keep these at global scope: GCC 15 mangles extern "C" variables declared
// inside an anonymous namespace, which breaks the link against libnx.
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
#endif

namespace cloud {

namespace {

bool gEnabled = false;
bool gInitialized = false;
PlayerPerfStats gPlayerStats;

std::string upperCopy(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return (char)toupper(c); });
    return out;
}

/// The HUD samples twice a second; faster updates only add text relayouts.
constexpr double kSampleSeconds = 0.5;

class PerfOverlay : public brls::View {
public:
    PerfOverlay(float top, float right) {
        this->setFocusable(false);
        this->setPositionType(brls::PositionType::ABSOLUTE);
        // A single row of values floating on the top edge of the app. No
        // background: only the values themselves are painted.
        this->setPositionTop(top);
        this->setPositionRight(right);
        this->setWidth(520.0f);
        this->setHeight(40.0f);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        if (!gEnabled) {
            // Re-baseline on the next enable so the first window is not
            // polluted by the time the HUD spent hidden.
            this->started = false;
            return;
        }
        this->poll();
        this->sample();
        if (this->text.empty()) return;

        nvgFontFaceId(vg, brls::Application::getDefaultFont());
        nvgFontSize(vg, 13.0f);
        nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_TOP);
        const float right = x + width;

        // A hair of shadow keeps the numbers readable over bright poster art
        // without painting a panel that covers the page underneath.
        nvgFillColor(vg, nvgRGBA(0, 0, 0, 140));
        nvgText(vg, right + 1.0f, y + 1.0f, this->text.c_str(), nullptr);

        nvgFillColor(vg, nvgRGBA(255, 255, 255, 200));
        nvgText(vg, right, y, this->text.c_str(), nullptr);

        if (gPlayerStats.codec.empty() && gPlayerStats.sampleRate <= 0 &&
            gPlayerStats.channels <= 0)
            return;
        char decoder[160];
        int length;
        if (gPlayerStats.audio) {
            // "FLAC 48.0kHz 2ch" — the audio counterpart of the video line.
            std::string text = upperCopy(gPlayerStats.codec);
            if (gPlayerStats.sampleRate > 0) {
                char rate[32];
                snprintf(rate, sizeof(rate), "%.1fkHz",
                         gPlayerStats.sampleRate / 1000.0);
                if (!text.empty()) text += ' ';
                text += rate;
            }
            if (gPlayerStats.channels > 0) {
                if (!text.empty()) text += ' ';
                text += std::to_string(gPlayerStats.channels) + "ch";
            }
            length = snprintf(decoder, sizeof(decoder), "%s", text.c_str());
        } else {
            length = snprintf(
                decoder, sizeof(decoder), "%s %dx%d %.1ffps  %s",
                upperCopy(gPlayerStats.codec).c_str(), gPlayerStats.width,
                gPlayerStats.height, gPlayerStats.fps,
                gPlayerStats.hwdec.c_str());
        }
        if (length < 0) return;
        if (!gPlayerStats.audio && length < (int)sizeof(decoder) &&
            gPlayerStats.droppedFrames > 0)
            length += snprintf(decoder + length, sizeof(decoder) - length,
                               "  drop %lld",
                               (long long)gPlayerStats.droppedFrames);
        if (length >= 0 && length < (int)sizeof(decoder) &&
            gPlayerStats.cacheSeconds > 0.05)
            snprintf(decoder + length, sizeof(decoder) - length, "  buf %.1fs",
                     gPlayerStats.cacheSeconds);

        nvgFillColor(vg, nvgRGBA(0, 0, 0, 140));
        nvgText(vg, right + 1.0f, y + 18.0f, decoder, nullptr);
        nvgFillColor(vg, nvgRGBA(255, 255, 255, 170));
        nvgText(vg, right, y + 17.0f, decoder, nullptr);
    }

private:
    /// Runs every frame: counts frames, tracks frame-time spikes and samples
    /// the CPU of whichever core the render thread is currently on.
    void poll() {
        const auto now = std::chrono::steady_clock::now();
        if (!this->started) {
            this->started = true;
            this->lastFrame = now;
            this->lastSample = now;
            this->frames = 0;
#ifdef __SWITCH__
            for (CoreUsage& core : this->cores) core = CoreUsage();
#endif
            return;
        }

        const double ms =
            std::chrono::duration<double, std::milli>(now - this->lastFrame)
                .count();
        this->lastFrame = now;
        // A multi-second gap is the app being suspended or a debugger pause,
        // not a dropped frame.
        if (ms > 0.0 && ms < 1000.0) {
            ++this->frames;
            this->maxFrameMs = std::max(this->maxFrameMs, ms);
            // One missed 60 Hz deadline: counts stutters, not plain jitter.
            if (ms > 25.0) ++this->slowFrames;
        }
#ifdef __SWITCH__
        this->pollCpu(now);
#endif
    }

    void sample() {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed =
            std::chrono::duration<double>(now - this->lastSample).count();
        if (elapsed < kSampleSeconds || this->frames <= 0) return;

        const double fps = (double)this->frames / elapsed;
        const double drop =
            100.0 * (double)this->slowFrames / (double)this->frames;

        double cpu = -1.0;
        long usedMb = -1;
        long totalMb = -1;
#ifdef __SWITCH__
        cpu = this->averageCpu(now);
        this->readMemory(usedMb, totalMb);
#endif

        char memory[40];
        if (usedMb >= 0 && totalMb > 0)
            snprintf(memory, sizeof(memory), "%ld/%ldMB", usedMb, totalMb);
        else if (usedMb >= 0)
            snprintf(memory, sizeof(memory), "%ldMB", usedMb);
        else
            snprintf(memory, sizeof(memory), "--");

        char load[96];
        if (cpu >= 0)
            snprintf(load, sizeof(load), "CPU %2.0f%%  MEM %s", cpu, memory);
        else
            snprintf(load, sizeof(load), "CPU --%%  MEM %s", memory);

        char line[160];
        snprintf(line, sizeof(line),
                 "FPS %.1f  %.1fms  max %.0fms  drop %.1f%%  %s", fps,
                 fps > 0.01 ? 1000.0 / fps : 0.0, this->maxFrameMs, drop,
                 load);
        this->text = line;

        this->frames = 0;
        this->slowFrames = 0;
        this->maxFrameMs = 0.0;
        this->lastSample = now;
    }

#ifdef __SWITCH__
    struct CoreUsage {
        u64 tick = 0;
        u64 idle = 0;
        float percent = -1.0f;
        std::chrono::steady_clock::time_point at;
    };

    /// Idle-tick deltas are only comparable on the same core, so keep one
    /// history per core; with migration the old "current core only" sample
    /// used to show "--" most of the time.
    void pollCpu(std::chrono::steady_clock::time_point now) {
        const s32 core = (s32)svcGetCurrentProcessorNumber();
        if (core < 0 || core > 3) return;
        u64 idle = 0;
        if (R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount, INVALID_HANDLE,
                                TickCountInfo_Total)))
            return;
        const u64 tick = svcGetSystemTick();
        CoreUsage& usage = this->cores[core];
        if (usage.tick != 0 && tick > usage.tick && idle >= usage.idle) {
            const u64 delta = tick - usage.tick;
            const u64 idleDelta = idle - usage.idle;
            if (delta > 0 && idleDelta <= delta)
                usage.percent =
                    (float)(100.0 * (1.0 - (double)idleDelta / (double)delta));
        }
        usage.tick = tick;
        usage.idle = idle;
        usage.at = now;
    }

    /// Average of the cores we have sampled recently: approximates whole-app
    /// CPU load without needing a per-core worker thread.
    double averageCpu(std::chrono::steady_clock::time_point now) {
        double sum = 0.0;
        int count = 0;
        for (const CoreUsage& usage : this->cores) {
            if (usage.percent < 0.0f) continue;
            if (std::chrono::duration<double>(now - usage.at).count() > 3.0)
                continue;
            sum += usage.percent;
            ++count;
        }
        return count > 0 ? sum / count : -1.0;
    }

    /// Application heap: how far the heap has been committed vs the ceiling
    /// libnx reserved for the process.
    ///
    /// 这里不能用 mallinfo()：newlib 实现会遍历 malloc 的空闲链表，而它没有
    /// 加锁；播放时 mpv 的解码线程正在同时 malloc/free，链表被改到一半时遍历
    /// 就会踩到空指针（真机 Data Abort，栈落在 __malloc_update_mallinfo）。
    /// sbrk(0) 只返回当前堆顶，一次减法，不碰任何共享结构。
    void readMemory(long& usedMb, long& totalMb) {
        const char* begin = fake_heap_start;
        const char* end = fake_heap_end;
        if (!begin || !end || end <= begin) {
            usedMb = -1;
            totalMb = -1;
            return;
        }
        totalMb = (long)((unsigned long long)(end - begin) /
                         (1024ULL * 1024ULL));
        const char* brk = (const char*)sbrk(0);
        usedMb = (brk && brk > begin)
                     ? (long)((unsigned long long)(brk - begin) /
                              (1024ULL * 1024ULL))
                     : 0;
    }
#endif

    std::string text;

    int frames = 0;
    int slowFrames = 0;
    double maxFrameMs = 0.0;
    bool started = false;
    std::chrono::steady_clock::time_point lastFrame;
    std::chrono::steady_clock::time_point lastSample;

#ifdef __SWITCH__
    CoreUsage cores[4];
#endif
};

}  // namespace

void setPlayerPerfStats(const PlayerPerfStats& stats) {
    gPlayerStats = stats;
}

void clearPlayerPerfStats() { gPlayerStats = PlayerPerfStats(); }

bool perfOverlayEnabled() {
    if (!gInitialized) {
        gEnabled =
            nxkit::Config::instance().getBool("ui.perf_overlay", false);
        gInitialized = true;
    }
    return gEnabled;
}

void setPerfOverlayEnabled(bool enabled) {
    gEnabled = enabled;
    gInitialized = true;
}

void attachPerfOverlay(brls::Box* root, float top, float right) {
    if (!root) return;
    // Read the persisted preference now so the HUD is present on first draw.
    perfOverlayEnabled();
    root->addView(new PerfOverlay(top, right));
}

}  // namespace cloud
