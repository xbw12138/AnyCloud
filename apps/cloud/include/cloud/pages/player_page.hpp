//
// cloud: video / music playback page (libmpv).
//

#pragma once

#include <borealis.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

namespace cloud {

/// Thin seek bar drawn on the video OSD: dim track, accent fill and a knob.
class SeekBarView : public brls::View {
public:
    void setProgress(float value) {
        this->progress = value < 0 ? 0 : (value > 1 ? 1 : value);
        this->invalidate();
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

private:
    float progress = 0;
    NVGcolor trackColor = nvgRGBA(255, 255, 255, 70);
    NVGcolor thumbColor = nvgRGBA(255, 255, 255, 255);
};

class AudioStageView;
class LiveCaptionView;

/// Plays a video or audio file through the provider's streams.
/// Video mode renders fullscreen with a bottom OSD (title, seek bar, hints)
/// that fades out while playing; audio mode shows a widescreen dashboard with
/// a spinning record on the left and the queue on the right. When the playlist
/// holds more than one file, finishing one starts the next (same directory
/// playback).
class PlayerPage : public brls::Box {
public:
    PlayerPage(std::shared_ptr<DriveProvider> provider,
               std::vector<DriveFile> playlist, size_t index, bool isAudio,
               bool resumeInPlace = false);
    ~PlayerPage() override;

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override;

    /// Live channels list several mirrors and the first one is often dead: on
    /// a load failure the player walks on through `lines` from `index` instead
    /// of stopping on the first broken line.
    void setLiveLines(std::vector<std::string> lines, size_t index = 0);
    /// Shows a short status line while the page loads a stream; public so the
    /// TV page can mark the "probing mirrors" state during a channel switch.
    void setStatus(const std::string& text);
    /// TV mode: L / R switch the channel, wrapping at both ends. `step` is -1
    /// or +1; `onSwitch` starts the new channel from the TV page.
    void setLiveChannels(std::function<void(int)> onSwitch);
    /// TV mode: Y opens the channel list on top of the player instead of the
    /// (single entry) playlist, so a channel can be jumped to without leaving
    /// the picture.
    void setLiveChannelList(std::function<void()> onOpen);
    /// 手动换线路之后回调，参数是新线路的下标。看电视页拿它把这个台「播通的
    /// 线路」记进 config，下次打开就直接用它。
    std::function<void(size_t)> onLiveLinePicked;
    /// The layer an upper page paints over the picture (status bar, channel
    /// panel, …). It joins this page's view tree as its last child, so it is
    /// always drawn above the video — a separately pushed activity would need
    /// isTranslucent() to show the picture through at all.
    void setChromeLayer(brls::View* view);
    void switchLiveChannel(int step);
    /// Name of the channel the page currently shows.
    std::string fileName() const;
    /// Url the page is streaming right now (empty before the first load).
    std::string playingUrl() const { return this->lastUrl; }
    /// Starts a different channel on this page (TV L / R): replaces the
    /// single-entry playlist and restarts the stream, no new page is pushed.
    void playChannelUrl(const std::string& name, const std::string& url);


private:
    enum class LoopMode { Off, One, All };

    void play();
    void playOriginal();
    /// Starts the given playlist entry from the beginning.
    bool playAt(size_t index);
    /// Switches to the next playlist entry and starts it. Returns false when
    /// the current file is the last one.
    bool playNext();
    /// True when another entry follows (wrapping counts in "loop all").
    bool hasNextEntry() const;
    /// Starts the next entry, wrapping in "loop all" mode.
    bool playNextEntry();
    /// Re-reads the season / episode of the entry in `playlistIndex`.
    void updateEpisodeInfo();
    /// "第 3 集" / "第 1 季 第 3 集", empty when the queue has no episode keys.
    std::string episodeLabel() const;
    /// END_OF_FILE: floating "即将播放" card with a 10 second countdown.
    void startNextCountdown();
    /// Hides the card and stops the countdown (B, or a new entry started).
    void cancelNextCountdown();
    /// One second of the countdown; plays the next entry when it reaches zero.
    void tickNextCountdown();
    /// L / R: moves through the playlist, wrapping only in "loop all" mode.
    void playNextManual();
    void playPreviousManual();
    /// Applies a loop mode picked in the X settings menu and reports it.
    void setLoopMode(LoopMode mode);
    /// X -> "循环": picks off / one / all directly instead of cycling.
    void showLoopMenu();
    /// X -> "线路": a live channel lists its mirrors; picking one restarts the
    /// stream on it right away instead of waiting for the player's own fallback.
    void showLineMenu();
    std::string loopLabel() const;
    /// Audio: ↑ / ↓ move the D-pad cursor through the queue, A starts it.
    void moveSelection(int delta);
    /// Y on the audio page: shuffle the queue.
    void toggleShuffle();
    /// Next shuffled entry: each track is played once per round, and a new
    /// round starts only when `wrap` is set (loop all / manual skip). Returns
    /// playlist.size() when the round is over.
    size_t nextShuffled(bool wrap);
    /// PLUS: opens the directory list so any entry can be started directly.
    void showPlaylistMenu();
    /// X: one settings menu that holds speed, aspect, loop mode and the
    /// sleep timer, so those no longer need a key each.
    void showSettingsMenu();
    /// PLUS -> "睡眠定时": 30 / 60 / 90 minutes, off by default.
    void showSleepTimerMenu();
    /// Schedules "pause and leave the player" after `minutes`.
    void startSleepTimer(int minutes);
    void cancelSleepTimer();
    /// Restores volume / speed / aspect / subtitle state from config.json.
    void loadPlaybackSettings();
    /// Writes the settings the user changed in this session to config.json.
    void storePlaybackSettings();
    void startUrl(const std::string& url, const std::string& headers = "");
    /// mpv can sit in front of an unreadable first chunk without emitting any
    /// event at all — no loaded, no error, just a spinner that never stops.
    /// The watchdog turns that silence into either a retry or a visible error.
    void armLoadingWatchdog();
    void cancelLoadingWatchdog();
    void onLoadingTimeout();
    /// Some drive links only answer bounded (<= 4 MB) range requests, which
    /// the demuxer cannot use: pull the file to a local cache in chunks and
    /// play that copy instead.
    void cacheAndPlay();
    void onMpvEvent(int event);
    void updateOsd();
    /// Feeds codec / hardware decoding / dropped frames to the perf HUD.
    void publishPerfStats();
    /// Reads the album / codec / sample rate / bitrate of the file that just
    /// started and hands them to the audio stage once.
    void loadTrackDetails();
    /// Asks the store (iTunes Search) for the album, year and cover, filling
    /// whatever the local tags did not carry.
    void fetchStoreMeta();
    /// Keeps the meta line under the player's control (loading / error).
    bool statusOverride = false;
    /// Reveals the video OSD and schedules it to fade out after a few seconds.
    /// `autoHide=false` keeps it on screen (paused / loading).
    void showOsd(bool autoHide = true);
    /// Replaces the control hint with `text` for a moment. `Application::notify`
    /// is a no-op in this borealis build, so player feedback needs the OSD.
    void showPlayerMessage(const std::string& text);
    int messageToken = 0;
    void seekBy(int64_t seconds);
    /// mpv's own duration, or the transcoded stream's playlist length when mpv
    /// has none (the transport stream carries no duration).
    double mediaDuration() const;
    /// ↑ / ↓: volume, in 5% steps.
    void adjustVolume(int delta);
    /// Video: left-center volume meter, shown for a moment after ↑ / ↓.
    void showVolume(int percent);
    void drawVolume(NVGcontext* vg, float x, float y, float width,
                    float height);
    void showQualityMenu();
    void presentQualityMenu();
    /// X -> settings: playback speed menu (0.5x - 2.0x).
    void showSpeedMenu();
    void applySpeed(double speed);
    /// X -> settings: video aspect ratio menu (default, 16:9, 4:3, 1:1, 21:9,
    /// stretch).
    void showAspectMenu();
    void applyAspect(int index, bool notify);
    /// X -> settings: loudness normalisation menu (off / -23 / -18 / -16 LUFS).
    void showLoudnormMenu();
    /// X -> settings: equalizer preset menu (flat / rock / pop / classical /
    /// bass / vocal).
    void showEqMenu();
    /// X -> settings: subtitle timing / size menu (delay ±1.0s, size 20-80pt).
    void showSubAdjustMenu();
    void showSubDelayMenu();
    void showSubSizeMenu();
    void applySubDelay();
    void applySubSize();
    /// PLUS -> "搜索在线字幕": asks for a name, searches OpenSubtitles and
    /// loads the picked hit as a local subtitle file.
    void showSubSearchMenu();
    void runSubSearch(const std::string& query);
    /// 下载完成后把在线字幕挂到当前文件（复用外挂字幕入口）。
    void loadSubSearchResult(const std::string& path);
    /// 字幕微调菜单条目上的当前值文案（"-0.5s · 55pt"）。
    std::string subText() const;
    /// Looks for subtitle files next to the current video and auto-loads the
    /// one whose name matches the video.
    void requestSubtitles();
    /// Loads one page of the video's directory while collecting subtitles.
    void fetchSubtitlePage();
    /// MINUS: lists the subtitles the container embeds plus the subtitle files
    /// found next to the video, followed by the embedded audio tracks.
    void showTrackMenu();
    /// Downloads and activates subtitles[index], -1 turns subtitles off.
    void selectSubtitle(int index);
    /// Video: toggles the on-device Vosk captions from the X menu.
    void toggleLiveSubtitles();
    /// Starts the audio tap for the current stream, if captions are enabled.
    void startLiveSubtitles();
    void stopLiveSubtitles();
    /// Asks whether to download the speech model, then starts it.
    void ensureAsrModel();

    /// One audio or subtitle track mpv found inside the played stream. Quark
    /// transcodes keep every audio track and the WebVTT subtitles of the
    /// original file in the HLS playlist, so switching them needs no provider
    /// request at all.
    struct MediaTrack {
        int64_t id = 0;
        std::string lang;
        std::string title;
        std::string codec;
        bool selected = false;
    };
    /// Title / language / codec of a track, for the menu and status lines.
    static std::string trackText(const MediaTrack& track);
    /// Re-reads mpv's track-list into audioTracks / embeddedSubtitles.
    void scanTracks();
    /// Activates one of the embedded tracks by its mpv id (-1 disables).
    void selectEmbeddedSubtitle(int64_t trackId);
    void selectAudioTrack(int64_t trackId);
    /// 解码失败后的最后一次重试：用硬件拷贝重新起播，并把 4K 更需要的缓冲
    /// 深度和解码线程数下发下去。
    void retryWithCopyBack();
    /// 重新 setUrl 之前把续播位置带上，避免重载后从头播放。
    void carryResumeForReload();
    bool savePosition();
    /// B on the audio page: the track is still playing, so ask whether it
    /// should keep going in the background or stop before the page closes.
    void exitWithChoice();
#ifdef __SWITCH__
    /// Pro 模块在跑时，把整张播放列表的直链交给模块，让它在 app 被 suspend
    /// 之后接着放。解析是逐条异步的，全部回来后才写文件。
    void handOverMusicToModule();
#endif

    std::shared_ptr<bool> alive = std::make_shared<bool>(true);

    std::shared_ptr<DriveProvider> provider;
    DriveFile file;
    bool isAudio;
    /// Files of the directory the current file was opened from, in list order.
    std::vector<DriveFile> playlist;
    size_t playlistIndex = 0;
    /// Audio page: row the D-pad points at, and whether shuffle is on.
    size_t selectedIndex = 0;
    bool shuffle = false;
    /// Entries of the current shuffle round that have not played yet.
    std::vector<size_t> shuffleBag;
    /// True once a shuffle round has started, so an empty bag can mean
    /// "round finished" instead of "round not started".
    bool shuffleRoundUsed = false;
    /// What happens when the last file ends (X cycles it).
    LoopMode loopMode = LoopMode::Off;
    /// Playback speed picked in the X settings menu; reapplied on every load.
    double playbackSpeed = 1.0;
    /// Aspect ratio picked in the X settings menu; 0 keeps the video's ratio.
    int aspectIndex = 0;
    /// 响度归一档位（kLoudnormValues 的下标）；0 表示关闭。
    int loudnormIndex = 0;
    /// 均衡器 8 个频点增益（dB），全 0 为平直；菜单里按下标选中预设。
    std::vector<int> eqGains = {0, 0, 0, 0, 0, 0, 0, 0};
    /// 字幕时间偏移（秒，正为延后），-1.0 到 +1.0、0.1 一档。
    double subDelay = 0.0;
    /// 字幕字号（pt），20 到 80、5 一档。
    int subFontSize = 45;
    /// Videos start with subtitles on; the track menu can turn them off and
    /// the choice is remembered for the next video.
    bool subtitlesEnabled = true;
    /// "显示底部提示栏" in Settings: hides the persistent key hint under the
    /// video / at the bottom of the audio stage.
    bool showKeyHint = true;
    /// "自动播放下一集" in Settings: off restores the old end-of-file behaviour
    /// (loop / back to the list) without a countdown.
    bool autoplayNext = true;
    /// True when the directory was recognised as an ordered episode queue.
    bool episodeQueue = false;
    /// Season / episode of the entry in `playlistIndex`, 0 when unknown.
    int episodeSeason = 0;
    int episodeNumber = 0;
    /// End-of-file countdown: seconds left, the running timer and the card.
    int nextCountdown = 0;
    size_t nextTimer = 0;
    bool waitingNext = false;
    /// Loading watchdog: how long the spinner may spin before we give up on
    /// the current link. Long enough for a 4K file over a slow CDN to start,
    /// short enough that the user sees an answer instead of a dead picture.
    static constexpr size_t kLoadingWatchdogMs = 20 * 1000;
    size_t loadingTimer = 0;
    /// The transcoded streams live on another set of CDN edges than the raw
    /// link, so one retry against the raw link is worth making.
    bool triedOriginalLink = false;
    brls::Box* nextPanel = nullptr;
    brls::Label* nextNameLabel = nullptr;
    brls::Label* nextCountLabel = nullptr;

    std::vector<VideoStream> streams;
    int streamIndex = -1;
    /// Playlist length of the transcoded stream being played. mpv reports no
    /// duration for the transport stream Baidu serves, so the seek bar uses
    /// this instead.
    double streamDuration = 0;

    /// Subtitle files found in the directory of the current video.
    std::vector<DriveFile> subtitles;
    /// Entry of `subtitles` that is active, -1 when subtitles are off or an
    /// embedded track is playing.
    int subtitleIndex = -1;
    /// Audio and subtitle tracks carried by the stream itself (mpv track-list).
    std::vector<MediaTrack> audioTracks;
    std::vector<MediaTrack> embeddedSubtitles;
    /// Id of the video `subtitles` were collected for, guards late replies.
    std::string subtitleScanId;
    std::string subtitleScanStem;
    int subtitleScanPage = 0;
    /// Local copy of the active subtitle, re-applied after a reload.
    std::string activeSubtitlePath;
    /// Set when a subtitle should be applied as soon as mpv finished loading.
    std::string pendingSubtitlePath;

    std::string lastUrl;
    std::string lastHeaders;
    /// Alternate mirrors of the opened live channel, and the one playing now.
    std::vector<std::string> liveLines;
    size_t liveLineIndex = 0;
    /// TV channel switching callback (set by TvPage); non-null when the page
    /// was opened from the TV grid, which makes L / R switch channels.
    std::function<void(int)> liveChannelSwitch;
    /// TV mode: Y opens the channel list (set by TvPage).
    std::function<void()> liveChannelList;
    /// Throttles the periodic cache / throughput line in the trace log.
    std::chrono::steady_clock::time_point lastPerfTrace{};
    /// Alternate headers (e.g. Baidu's netdisk UA + cookie) tried once when
    /// the initial browser identity is rejected by the CDN.
    std::string fallbackHeaders;
    bool triedFallbackHeaders = false;
    /// Set once the current file was retried with the copy-back decoder.
    bool triedCopyBack = false;
    /// Decoder reported by mpv for the current file, logged once per playback.
    std::string loggedHwdec;
    /// Set once the current url produced a loaded file. Software decoding is
    /// only worth retrying in that case: for a rejected network url the same
    /// link fails the same way and would just reload/teardown mpv again.
    bool loadedOnce = false;
    /// One-shot HTTP probe for a url mpv could not open: mpv only logs
    /// "failed to open", the status code is what tells a 403 from a timeout.
    bool probedUrl = false;
    /// Baidu CDN links are retried over plain http once: ffmpeg's mbedtls
    /// read fails on that host while the same url answers over http.
    bool triedHttpFallback = false;
    /// The url failed everywhere: for audio, download it into the local cache
    /// once and play that copy.
    bool triedLocalCache = false;
    // Seconds to jump to once the stream is loaded (0 = play from start).
    double resumePosition = 0;
    /// 本次续播的目标位置。切换解码方式会重新 setUrl（例如直出失败转 copy-back），
    /// 重载时必须带着它跳回去，否则左上角提示了续播时间却从头开始。
    double resumeTarget = 0;
    /// Audio reopened from the background: the stream is still running and
    /// must be taken over instead of reloaded.
    bool resumeInPlace = false;
    /// 已经为坏帧重启过一次解码器：NVDEC 遇到无法解析的帧会重建解码器，
    /// 重建后的几帧仍带着旧硬件通道回来。整台重启一次就能压住。
    bool triedDecoderRestart = false;
    /// 已经为坏帧重启过解码器的次数，用于日志定位崩溃发生在第几次重载之后。
    int decoderRestarts = 0;
    /// The queue ran out and mpv has nothing left to play: closing the page
    /// must not leave a "now playing" overlay behind.
    bool playbackEnded = false;
    /// "Stop playback" was picked in the exit dialog.
    bool stopOnExit = false;

    brls::Label* titleLabel = nullptr;
    /// Audio page: the whole-screen stage that draws the record and the queue.
    AudioStageView* stage = nullptr;
    /// Title / artist resolved from the file tags (falls back to the file
    /// name), reused by the store lookup so "artist title" matches.
    std::string resolvedTitle;
    std::string resolvedArtist;
    /// Video only: rotating arc shown until the first frame arrives.
    brls::View* spinner = nullptr;
    /// Video OSD: bottom gradient panel.
    brls::Box* osdPanel = nullptr;
    brls::Label* osdName = nullptr;
    brls::Label* metaLabel = nullptr;
    brls::Label* elapsedLabel = nullptr;
    brls::Label* durationLabel = nullptr;
    SeekBarView* seekBar = nullptr;
    brls::Label* hintLabel = nullptr;
    /// Pending `brls::delay` id used to hide the OSD.
    size_t osdTimer = 0;
    /// Pending sleep timer (minutes picked in the play menu), 0 when off.
    size_t sleepTimer = 0;
    /// Minutes the running sleep timer was set to, 0 when off.
    int sleepMinutes = 0;
    /// Video volume meter: percentage to draw and how long it stays visible.
    int volumePercent = -1;
    bool volumeVisible = false;
    size_t volumeTimer = 0;

    /// Video: on-device live captions (Vosk) and the overlay painting them.
    bool liveSubtitles = false;
    LiveCaptionView* captionView = nullptr;
    /// Token used to expire a finished caption line after a moment of silence.
    int captionToken = 0;

    bool mpvAvailable = false;

#ifdef NXKIT_WITH_MPV
    nxkit::MpvEvent::Subscription eventSub;
#endif
};

}  // namespace cloud
