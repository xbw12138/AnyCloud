//
// player.c — 后台播放音乐。
//
// ffmpeg 解出 PCM，重采样到 48 kHz / 立体声 / s16，交给 audout。之所以要在
// sysmodule 里重做一遍解码：app 按 HOME 就被 suspend，音频链跟着停，而用户要的
// 正是「回到主界面还在放」。
//
// 控制只有文件一条路（app 挂起时发不出 IPC），所以命令靠轮询 player.cmd 的
// 内容变化传递。
//
#include "player.h"

#include "common.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#include <stdlib.h>
#include <string.h>

/// audout 要求 buffer 与 buffer_size 都按 0x1000 对齐，所以一块音频取 4096 的
/// 整数倍：24576 采样 × 2 声道 × 2 字节 = 98304 字节 = 24 页，约 0.51 s。
#define CHUNK_SAMPLES 24576
#define CHUNK_BYTES (CHUNK_SAMPLES * 4)

/// 同时挂在 audout 上的缓冲数。半秒一块，四块两秒，够盖住一次解码。
#define POOL 4

#define MAX_TRACKS 64
#define MAX_PATH 512

typedef enum {
    SlotFree = 0,
    SlotQueued,
} SlotState;

typedef struct {
    AudioOutBuffer buffer;
    void* data;
    SlotState state;
} Slot;

typedef struct {
    AVFormatContext* format;
    AVCodecContext* codec;
    SwrContext* resampler;
    int streamIndex;
    bool endOfFile;
} Track;

static Slot g_pool[POOL];
static Mutex g_mutex;
static Thread g_playerThread;
static alignas(0x1000) u8 g_playerStack[0x18000];
static bool g_threadStarted;

static volatile bool g_playRequested;
static volatile int g_startIndex = -1;
static volatile bool g_stopRequested;
static volatile int g_skipRequested;
/// -1 没有请求，0 继续播放，1 暂停。
static volatile int g_pauseRequested = -1;

// ---------------------------------------------------------------------------
// 播放列表
// ---------------------------------------------------------------------------

/// 读出播放列表。相对路径按 sdmc:/media/ 解析，绝对路径原样用。
static int loadPlaylist(char tracks[MAX_TRACKS][MAX_PATH]) {
    char text[8192];
    if (!readTextFile(PLAYLIST_PATH, text, sizeof(text)))
        return 0;

    int count = 0;
    char* line = text;
    while (count < MAX_TRACKS) {
        char* newline = strchr(line, '\n');
        if (newline)
            *newline = '\0';
        char* entry = trimLine(line);
        if (entry[0] != '\0') {
            // 绝对路径、带 scheme 的直链（http / https）与 sdmc: 都原样用；
            // 只有裸文件名才按 sdmc:/media/ 解析。
            if (entry[0] == '/' || strstr(entry, "://") != NULL ||
                strncmp(entry, "sdmc:", 5) == 0) {
                snprintf(tracks[count], MAX_PATH, "%s", entry);
            } else {
                snprintf(tracks[count], MAX_PATH, MEDIA_DIR "/%s", entry);
            }
            count++;
        }
        if (!newline)
            break;
        line = newline + 1;
    }
    return count;
}

// ---------------------------------------------------------------------------
// 解码
// ---------------------------------------------------------------------------

static void trackClose(Track* track) {
    if (track->resampler)
        swr_free(&track->resampler);
    if (track->codec)
        avcodec_free_context(&track->codec);
    if (track->format)
        avformat_close_input(&track->format);
    track->resampler = NULL;
    track->codec = NULL;
    track->format = NULL;
    track->endOfFile = true;
}

#if defined(ANYCLOUD_NO_FFMPEG) || defined(ANYCLOUD_NO_AVFORMAT)
/// 没有 ffmpeg（或没有 libavformat）时整条解码路径都不存在：trackOpen 永远
/// 失败，trackDecodeChunk 永远返回 0，播放线程起了就立刻收工。
static bool trackOpen(Track* track, const char* path) {
    (void)track;
    (void)path;
    return false;
}

static size_t trackDecodeChunk(Track* track, void* out, size_t cap) {
    (void)track;
    (void)out;
    (void)cap;
    return 0;
}
#else
static bool trackOpen(Track* track, const char* path) {
    track->resampler = NULL;
    track->codec = NULL;
    track->format = NULL;
    track->streamIndex = -1;
    track->endOfFile = false;

    // ffmpeg 走 newlib 的 stdio，卡上的路径得带 sdmc: 前缀；直链已经是完整
    // URL，原样交给 ffmpeg 的 http 协议。
    char osPath[MAX_PATH + 8];
    if (strstr(path, "://") != NULL || strncmp(path, "sdmc:", 5) == 0)
        snprintf(osPath, sizeof(osPath), "%s", path);
    else
        snprintf(osPath, sizeof(osPath), "sdmc:%s", path);

    if (avformat_open_input(&track->format, osPath, NULL, NULL) < 0) {
        sdLog("打不开音轨");
        return false;
    }
    if (avformat_find_stream_info(track->format, NULL) < 0) {
        trackClose(track);
        return false;
    }

    int index = av_find_best_stream(track->format, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (index < 0) {
        trackClose(track);
        return false;
    }
    track->streamIndex = index;

    const AVCodec* codec =
        avcodec_find_decoder(track->format->streams[index]->codecpar->codec_id);
    if (!codec) {
        trackClose(track);
        return false;
    }

    track->codec = avcodec_alloc_context3(codec);
    if (!track->codec ||
        avcodec_parameters_to_context(track->codec,
                                      track->format->streams[index]->codecpar) < 0 ||
        avcodec_open2(track->codec, codec, NULL) < 0) {
        trackClose(track);
        return false;
    }

    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&track->resampler, &outLayout, AV_SAMPLE_FMT_S16, 48000,
                            &track->codec->ch_layout, track->codec->sample_fmt,
                            track->codec->sample_rate, 0, NULL) != 0 ||
        !track->resampler || swr_init(track->resampler) < 0) {
        trackClose(track);
        return false;
    }
    return true;
}

/// 解一块 PCM 填进 buffer。返回写入的字节数，0 表示这一曲解完了。
static size_t trackDecodeChunk(Track* track, void* out, size_t cap) {
    uint8_t* dst = (uint8_t*)out;
    size_t written = 0;

    while (written < cap && !track->endOfFile) {
        AVFrame* frame = av_frame_alloc();
        if (!frame)
            break;

        // 一直喂 packet 直到解出一帧属于音频流的结果。
        bool gotFrame = false;
        while (!gotFrame && !track->endOfFile) {
            AVPacket* packet = av_packet_alloc();
            if (!packet)
                break;
            if (av_read_frame(track->format, packet) < 0) {
                track->endOfFile = true;
                av_packet_free(&packet);
                break;
            }
            if (packet->stream_index == track->streamIndex) {
                int rc = avcodec_send_packet(track->codec, packet);
                if (rc >= 0 || rc == AVERROR(EAGAIN)) {
                    while (avcodec_receive_frame(track->codec, frame) == 0) {
                        gotFrame = true;
                        break;
                    }
                } else if (rc != AVERROR_EOF) {
                    track->endOfFile = true;
                }
            }
            av_packet_free(&packet);
        }

        if (!gotFrame) {
            av_frame_free(&frame);
            track->endOfFile = true;
            break;
        }

        uint8_t* converted = NULL;
        int samples = swr_convert(track->resampler, &converted,
                                  (int)((cap - written) / 4),
                                  (const uint8_t**)frame->extended_data,
                                  frame->nb_samples);
        av_frame_free(&frame);

        if (samples <= 0) {
            av_free(converted);
            continue;
        }

        size_t bytes = (size_t)samples * 4;
        if (bytes > cap - written)
            bytes = cap - written;
        memcpy(dst + written, converted, bytes);
        av_free(converted);
        written += bytes;
    }

    return written;
}
#endif  // ANYCLOUD_NO_FFMPEG

// ---------------------------------------------------------------------------
// 播放线程
// ---------------------------------------------------------------------------

static void writeState(const char* state, const char* track, long long positionMs) {
    char buf[768];
    snprintf(buf, sizeof(buf), "state=%s\ntrack=%s\nposition=%lld\n", state,
             track ? track : "", positionMs);
    writeTextFile(PLAYER_STATE_PATH, buf);
}

static int slotOf(const AudioOutBuffer* buffer) {
    for (int i = 0; i < POOL; i++)
        if (&g_pool[i].buffer == buffer)
            return i;
    return -1;
}

/// 把所有空闲槽填满并挂到 audout 上。
static void fillFreeSlots(Track* track) {
    for (int i = 0; i < POOL; i++) {
        if (g_pool[i].state != SlotFree)
            continue;
        size_t bytes = trackDecodeChunk(track, g_pool[i].data, CHUNK_BYTES);
        if (bytes == 0) {
            track->endOfFile = true;
            return;
        }
        g_pool[i].buffer.data_size = bytes;
        g_pool[i].buffer.data_offset = 0;
        g_pool[i].state = SlotQueued;
        audoutAppendAudioOutBuffer(&g_pool[i].buffer);
    }
}

static void playTrack(const char* path) {
    Track track = {0};
    if (!trackOpen(&track, path)) {
        writeState("error", path, 0);
        return;
    }

    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        sdLogRc("audoutInitialize", rc);
        trackClose(&track);
        writeState("error", path, 0);
        return;
    }

    u32 sampleRate = 0;
    u32 channels = 0;
    PcmFormat pcmFormat;
    AudioOutState deviceState;
    rc = audoutOpenAudioOut(NULL, NULL, 48000, 2, &sampleRate, &channels, &pcmFormat,
                            &deviceState);
    if (R_FAILED(rc)) {
        sdLogRc("audoutOpenAudioOut", rc);
        audoutExit();
        trackClose(&track);
        writeState("error", path, 0);
        return;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc))
        sdLogRc("audoutStartAudioOut", rc);

    for (int i = 0; i < POOL; i++)
        g_pool[i].state = SlotFree;
    fillFreeSlots(&track);

    long long playedSamples = 0;
    bool paused = false;

    while (true) {
        if (g_pauseRequested >= 0) {
            paused = (g_pauseRequested == 1);
            g_pauseRequested = -1;
            writeState(paused ? "paused" : "playing", path,
                       playedSamples * 1000 / 48000);
        }
        if (g_skipRequested != 0 || g_stopRequested)
            break;

        // 收走已播完的缓冲，腾出槽位。
        AudioOutBuffer* released = NULL;
        u32 releasedCount = 0;
        if (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &releasedCount)) &&
            released != NULL) {
            AudioOutBuffer* node = released;
            while (node != NULL) {
                int index = slotOf(node);
                if (index >= 0)
                    g_pool[index].state = SlotFree;
                node = node->next;
            }
        }

        bool anyQueued = false;
        for (int i = 0; i < POOL; i++)
            if (g_pool[i].state == SlotQueued)
                anyQueued = true;

        if (!paused && !track.endOfFile) {
            fillFreeSlots(&track);
        } else if (track.endOfFile && !anyQueued) {
            break;  // 整曲放完
        }

        playedSamples += CHUNK_SAMPLES;
        writeState(paused ? "paused" : "playing", path,
                   playedSamples * 1000 / 48000);

        svcSleepThread(20000000ULL);
    }

    audoutStopAudioOut();
    audoutExit();
    trackClose(&track);
}

static void playerThread(void* arg) {
    (void)arg;
#if defined(ANYCLOUD_NO_FFMPEG) || defined(ANYCLOUD_NO_AVFORMAT)
    // 没有解码路径就没有播放线程要跑，整块跳过。
    return;
#endif

    while (true) {
        if (!g_playRequested) {
            svcSleepThread(200000000ULL);
            continue;
        }
        g_playRequested = false;
        int startIndex = g_startIndex;
        g_startIndex = -1;
        g_skipRequested = 0;
        g_pauseRequested = -1;

        char tracks[MAX_TRACKS][MAX_PATH];
        int count = loadPlaylist(tracks);
        if (count == 0) {
            writeState("error", NULL, 0);
            continue;
        }

        int index = (startIndex >= 0 && startIndex < count) ? startIndex : 0;

        while (index >= 0 && index < count) {
            if (g_stopRequested)
                break;
            playTrack(tracks[index]);
            if (g_stopRequested) {
                g_stopRequested = false;
                break;
            }
            if (g_skipRequested > 0)
                index++;
            else if (g_skipRequested < 0)
                index--;
            else
                index++;
            g_skipRequested = 0;
        }

        writeState("stopped", NULL, 0);
    }
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------

void playerInit(void) {
    if (g_threadStarted)
        return;
    g_threadStarted = true;

    mutexInit(&g_mutex);

    for (int i = 0; i < POOL; i++) {
        g_pool[i].data = aligned_alloc(0x1000, CHUNK_BYTES);
        g_pool[i].state = SlotFree;
        g_pool[i].buffer.next = NULL;
        g_pool[i].buffer.buffer = g_pool[i].data;
        g_pool[i].buffer.buffer_size = CHUNK_BYTES;
        g_pool[i].buffer.data_size = 0;
        g_pool[i].buffer.data_offset = 0;
    }

    Result rc = threadCreate(&g_playerThread, playerThread, NULL, g_playerStack,
                             sizeof(g_playerStack), 0x2C, 3);
    if (R_FAILED(rc)) {
        g_threadStarted = false;
        sdLogRc("播放线程", rc);
        return;
    }
    threadStart(&g_playerThread);
    sdLog("播放线程已就绪");
}

void playerStart(int index) {
    mutexLock(&g_mutex);
    g_startIndex = index;
    g_playRequested = true;
    mutexUnlock(&g_mutex);
}

void playerStop(void) {
    mutexLock(&g_mutex);
    g_stopRequested = true;
    g_pauseRequested = -1;
    mutexUnlock(&g_mutex);
}

void playerSkip(int delta) {
    mutexLock(&g_mutex);
    g_skipRequested = delta;
    mutexUnlock(&g_mutex);
}

void playerSetPaused(bool paused) {
    mutexLock(&g_mutex);
    g_pauseRequested = paused ? 1 : 0;
    mutexUnlock(&g_mutex);
}