//
// nxkit: libmpv wrapper (OpenGL), trimmed port of wiliwili's MPVCore.
//

#pragma once

#include <borealis.hpp>
#include <borealis/core/singleton.hpp>
#include <fmt/format.h>

#include <functional>
#include <string>
#include <vector>

#ifdef NXKIT_WITH_MPV

#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

#include <glad/glad.h>

// nxkit's borealis always uses the OpenGL driver; render the video into an
// offscreen framebuffer and blit it on demand.
#define MPV_USE_FB
// VAOs are core in GL3, which all nxkit targets provide.
#define MPV_USE_VAO

struct GLShader {
    GLuint prog;
    GLuint vbo;
    GLuint ebo;
    GLuint vao;
};

namespace nxkit {

/// 唯一的解码方式：硬件解码 + 一帧拷贝回内存。这台机器建不出直出（nvtegra）
/// 设备，失败重建会把 4K 的解码线程带崩；纯 CPU 解码又扛不住 4K，两者都不再
/// 提供选项，只保留这一条路。
inline constexpr const char* kHwdecMethod = "nvtegra-copy";

enum class MpvEventEnum {
    MPV_LOADED,
    MPV_RESUME,
    MPV_PAUSE,
    MPV_STOP,
    MPV_FILE_ERROR,
    MPV_IDLE,
    START_FILE,
    LOADING_START,
    LOADING_END,
    END_OF_FILE,
    UPDATE_DURATION,
    UPDATE_PROGRESS,
    CACHE_SPEED_CHANGE,
    VIDEO_SPEED_CHANGE,
    VIDEO_VOLUME_CHANGE,
    VIDEO_MUTE,
    VIDEO_UNMUTE,
    RESTART,
    RESET,
};

using MpvEvent = brls::Event<MpvEventEnum>;

/// Singleton wrapper around libmpv. Rendering targets an offscreen
/// framebuffer (OpenGL) which is blitted inside draw().
class MPVCore : public brls::Singleton<MPVCore> {
public:
    MPVCore();
    ~MPVCore();

    bool isStopped() const;
    bool isPlaying() const;
    bool isPaused() const;
    double getSpeed() const;
    double getPlaybackTime() const;
    std::string getCacheSpeed() const;
    int64_t getVolume() const;
    bool isValid();

    std::string getString(const std::string& key);
    double getDouble(const std::string& key);
    int64_t getInt(const std::string& key);

    /// Loads a url, `extra` holds additional per-file mpv options
    /// (e.g. "http-header-fields=..."), see the mpv manual.
    void setUrl(const std::string& url, const std::string& extra = "",
                const std::string& method = "replace");

    /// Sets the extra HTTP headers sent by the built-in http stream
    /// ("Name: value" entries joined with ','). Must be called before
    /// setUrl(); passing them as loadfile options does not work because mpv
    /// parses those as option=value pairs.
    void setHttpHeaders(const std::string& headers);

    void setVolume(int64_t value);
    /// Applies the audio filter chain built from the static settings below.
    /// Must be called before setUrl(); mpv only reads `audio-filter` when the
    /// decoder starts, so every stream start has to apply the current choice
    /// again (same reason as hwdec in startMpvStream).
    void applyAudioFilter();
    void resume();
    void pause();
    void stop();
    void seek(int64_t seconds);
    void seekRelative(int64_t seconds);
    void seekPercent(double value);
    void setSpeed(double value);
    void showOsdText(const std::string& value, int duration = 2000);

    /// Blits the video into the given rect (content coordinates).
    void draw(brls::Rect rect, float alpha = 1.0);
    /// Clears the default framebuffer to black. A video page hosts the picture
    /// through a raw GL blit while NanoVG only lands at the end of the frame,
    /// so anything the page paints as its background would cover the video —
    /// the page therefore stays transparent and clears to black itself. Without
    /// this the seconds before the first decoded frame show the theme's light
    /// background instead of black.
    void clearBlack();

    mpv_render_context* getContext();
    mpv_handle* getHandle();
    MpvEvent* getEvent();

    void restart();
    void reset();

    template <typename... Args>
    void command_async(Args&&... args) {
        if (!mpv) return;
        std::vector<std::string> commands = {
            fmt::format("{}", std::forward<Args>(args))...};
        _command_async(commands);
    }

    void _command_async(const std::vector<std::string>& commands);

    // core states
    int64_t duration = 0;      // second
    int64_t cache_speed = 0;   // Bps
    int64_t volume = 100;
    double video_speed = 0;
    bool video_paused = false;
    bool video_stopped = true;
    bool video_seeking = false;
    bool video_playing = false;
    bool video_eof = false;
    double playback_time = 0;
    double percent_pos = 0;
    int64_t video_progress = 0;
    int mpv_error_code = 0;
    std::string filepath;

    // 视频内存缓存大小（MB），0 表示关闭缓存
    inline static int INMEMORY_CACHE = 0;
    inline static bool TERMINAL = false;
    inline static bool AUTO_PLAY = true;
    inline static int VIDEO_VOLUME = 100;
    // 音频滤镜链（响度归一 / 均衡器），由设置页写入，每次起播时下发。
    inline static std::vector<int> EQ_GAINS = {0, 0, 0, 0, 0, 0, 0, 0};
    // firequalizer 的频点（Hz）与条数，改这里即可换预设曲线。
    inline static const int EQ_BANDS[] = {32, 64, 125, 250, 500, 1000, 2000,
                                          4000};
    inline static const int EQ_BAND_COUNT = 8;
    // loudnorm 目标响度（LUFS），空串表示关闭响度归一。
    inline static std::string LOUDNORM_NORM = "";
    /// 按 EQ_GAINS / LOUDNORM_NORM 拼出 mpv `audio-filter` 的值。
    static std::string buildAudioFilter();

    /// Optional sink for mpv's own error messages (decoder / demuxer / network
    /// failures) and for fatal END_FILE errors. Runs on mpv's event thread.
    inline static std::function<void(const std::string& level,
                                     const std::string& text)>
        LOG_CALLBACK;

private:
    mpv_handle* mpv = nullptr;
    mpv_render_context* mpv_context = nullptr;
    brls::Rect rect = {0, 0, 1920, 1080};

#ifdef MPV_USE_FB
    GLint default_framebuffer = 0;
    GLuint media_framebuffer = 0;
    GLuint media_texture = 0;
    GLShader shader{0};
    mpv_opengl_fbo mpv_fbo{0, 1920, 1080};
    int flip_y{1};
    bool redraw = false;
    mpv_render_param mpv_params[3] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &mpv_fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    float vertices[20] = {1.0f,  1.0f,  0.0f, 1.0f, 1.0f, 1.0f,  -1.0f,
                          0.0f,  1.0f,  0.0f, -1.0f, -1.0f, 0.0f, 0.0f,
                          0.0f,  -1.0f, 1.0f, 0.0f, 0.0f,  1.0f};
#else
    GLint default_framebuffer = 0;
    mpv_opengl_fbo mpv_fbo{0, 1920, 1080};
    int flip_y{1};
    mpv_render_param mpv_params[3] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &mpv_fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
#endif

    MpvEvent mpvCoreEvent;
    brls::Event<bool>::Subscription focusSubscription;

    void eventMainLoop();
    void initializeVideo();
    void uninitializeVideo();
    void init();
    void clean();
    void setFrameSize(brls::Rect rect);

    static void on_update(void* self);
    static void on_wakeup(void* self);
};

}  // namespace nxkit

#endif  // NXKIT_WITH_MPV
