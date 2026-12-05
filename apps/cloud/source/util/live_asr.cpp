//
// cloud: live speech recognition for video subtitles (Vosk).
//

#include "cloud/util/live_asr.hpp"

#ifdef CLOUD_HAS_VOSK

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <cpr/cpr.h>
#include <dirent.h>
#include <nlohmann/json.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <vosk_api.h>
}

#include "cloud/util/archive_extract.hpp"
#include "nxkit/http_client.hpp"
#include "nxkit/paths.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

namespace cloud {

namespace {

constexpr const char* kModelUrl =
    "https://alphacephei.com/vosk/models/vosk-model-small-cn-0.22.zip";
constexpr int kSampleRate = 16000;
constexpr int kChunkSamples = kSampleRate * 320 / 1000;  // 320 ms
constexpr double kSeekJump = 4.0;    // bigger clock jumps restart the decoder

std::mutex g_modelMutex;
VoskModel* g_model = nullptr;

bool fileExists(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && !S_ISDIR(info.st_mode);
}

bool dirExists(const std::string& path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

/// Removes a file or a directory tree (FatFs keeps no real directory handles,
/// so a recursive walk is the only portable way here).
void removeTree(const std::string& path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0) return;
    if (!S_ISDIR(info.st_mode)) {
        remove(path.c_str());
        return;
    }
    if (DIR* dir = opendir(path.c_str())) {
        while (struct dirent* entry = readdir(dir)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            removeTree(path + "/" + name);
        }
        closedir(dir);
    }
    rmdir(path.c_str());
}

std::string joinPath(const std::string& base, const std::string& name) {
    if (base.empty()) return name;
    if (base.back() == '/') return base + name;
    return base + "/" + name;
}

/// Model root inside the freshly unpacked zip: Vosk archives carry one
/// top-level directory named after the model.
std::string findModelRoot(const std::string& root) {
    const std::string direct = joinPath(root, "am/final.mdl");
    if (fileExists(direct)) return root;
    if (DIR* dir = opendir(root.c_str())) {
        while (struct dirent* entry = readdir(dir)) {
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            std::string candidate = joinPath(root, name);
            if (fileExists(joinPath(candidate, "am/final.mdl"))) {
                closedir(dir);
                return candidate;
            }
        }
        closedir(dir);
    }
    return std::string();
}

bool isCjkCodepoint(uint32_t cp) {
    return (cp >= 0x3040 && cp <= 0x30FF) ||   // kana
           (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK ext A
           (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK unified
           (cp >= 0xAC00 && cp <= 0xD7AF) ||   // hangul
           (cp >= 0xF900 && cp <= 0xFAFF);     // compatibility ideographs
}

/// Vosk separates Chinese tokens with spaces ("今天 的 天气"). Join them so the
/// caption reads like normal text; spaces between Latin words stay.
std::string compactCjk(const std::string& text) {
    struct Glyph {
        uint32_t cp;
        std::string bytes;
    };
    std::vector<Glyph> glyphs;
    for (size_t i = 0; i < text.size();) {
        const unsigned char lead = (unsigned char)text[i];
        size_t length =
            lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
        if (i + length > text.size()) length = 1;
        uint32_t cp = lead;
        if (length == 2)
            cp = ((lead & 0x1F) << 6) | ((unsigned char)text[i + 1] & 0x3F);
        else if (length == 3)
            cp = ((lead & 0x0F) << 12) |
                 (((unsigned char)text[i + 1] & 0x3F) << 6) |
                 ((unsigned char)text[i + 2] & 0x3F);
        else if (length == 4)
            cp = ((lead & 0x07) << 18) |
                 (((unsigned char)text[i + 1] & 0x3F) << 12) |
                 (((unsigned char)text[i + 2] & 0x3F) << 6) |
                 ((unsigned char)text[i + 3] & 0x3F);
        glyphs.push_back({cp, text.substr(i, length)});
        i += length;
    }

    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < glyphs.size(); i++) {
        if (glyphs[i].cp == ' ' && i > 0 && i + 1 < glyphs.size() &&
            isCjkCodepoint(glyphs[i - 1].cp) &&
            isCjkCodepoint(glyphs[i + 1].cp))
            continue;
        out += glyphs[i].bytes;
    }
    return out;
}

std::string jsonText(const char* raw, const char* key) {
    if (!raw) return std::string();
    auto parsed = nlohmann::json::parse(raw, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return std::string();
    auto it = parsed.find(key);
    if (it == parsed.end() || !it->is_string()) return std::string();
    return compactCjk(it->get<std::string>());
}

/// Current playback clock and pause state from mpv. Before the file is loaded
/// the clock reads 0 and is treated as paused, so the tap waits instead of
/// decoding the whole stream up front.
void playbackState(double& clock, bool& paused) {
#ifdef NXKIT_WITH_MPV
    auto& mpv = nxkit::MPVCore::instance();
    if (mpv.isStopped()) {
        clock = 0;
        paused = true;
        return;
    }
    clock = mpv.playback_time;
    paused = mpv.isPaused();
#else
    clock = 0;
    paused = true;
#endif
}

}  // namespace

LiveAsr& LiveAsr::instance() {
    static LiveAsr asr;
    return asr;
}

bool LiveAsr::modelReady() {
    const std::string dir = modelDir();
    return fileExists(joinPath(dir, "am/final.mdl")) &&
           fileExists(joinPath(dir, "graph/HCLr.fst")) &&
           fileExists(joinPath(dir, "ivector/final.ie"));
}

std::string LiveAsr::modelDir() {
    return nxkit::dataPath("asr/model");
}

bool LiveAsr::applyQuality(int mode) {
    static const struct {
        int minActive;
        int maxActive;
        double beam;
        double latticeBeam;
    } kPresets[] = {
        {50, 600, 5.0, 1.0},     // fast
        {100, 1500, 8.0, 2.0},   // balanced
        {200, 5000, 12.0, 4.0},  // accurate
    };
    if (mode < 0 || mode > 2) mode = 1;
    const auto& preset = kPresets[mode];

    const std::string dir = modelDir() + "/conf";
    nxkit::ensureDirectory(dir);
    FILE* file = fopen((dir + "/model.conf").c_str(), "w");
    if (!file) return false;
    fprintf(file,
            "--min-active=%d\n"
            "--max-active=%d\n"
            "--beam=%.1f\n"
            "--lattice-beam=%.1f\n"
            "--acoustic-scale=1.0\n"
            "--frame-subsampling-factor=3\n"
            "--endpoint.silence-phones=1:2:3:4:5:6:7:8:9:10\n"
            "--endpoint.rule2.min-trailing-silence=0.5\n"
            "--endpoint.rule3.min-trailing-silence=1.0\n"
            "--endpoint.rule4.min-trailing-silence=2.0\n",
            preset.minActive, preset.maxActive, preset.beam,
            preset.latticeBeam);
    fclose(file);
    return true;
}

void LiveAsr::unloadModel() {
    std::lock_guard<std::mutex> lock(g_modelMutex);
    if (g_model) {
        vosk_model_free(g_model);
        g_model = nullptr;
    }
}

void LiveAsr::setLookaheadMs(int milliseconds) {
    if (milliseconds < 100) milliseconds = 100;
    if (milliseconds > 2000) milliseconds = 2000;
    this->lookaheadMs.store(milliseconds);
}

void LiveAsr::setTextCallback(TextCallback callback) {
    this->onText = std::move(callback);
}

void LiveAsr::setStatusCallback(StatusCallback callback) {
    this->onStatus = std::move(callback);
}

LiveAsr::~LiveAsr() {
    this->stop();
}

void LiveAsr::emit(const std::string& text, bool final) {
    if (this->onText) this->onText(text, final);
}

void LiveAsr::stop() {
    this->stopRequested.store(true);
    if (this->worker.joinable()) this->worker.join();
    this->active.store(false);
}

bool LiveAsr::start(const std::string& url, const std::string& headers) {
    this->stop();
    if (url.empty() || !modelReady()) return false;
    this->stopRequested.store(false);
    this->active.store(true);
    this->worker = std::thread(&LiveAsr::run, this, url, headers);
    return true;
}

void LiveAsr::run(std::string url, std::string headers) {
    VoskModel* model = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_modelMutex);
        if (!g_model) {
            if (this->onStatus) this->onStatus("loading");
            g_model = vosk_model_new(modelDir().c_str());
        }
        model = g_model;
    }
    if (!model) {
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }

    AVFormatContext* format = nullptr;
    AVDictionary* options = nullptr;
    if (!headers.empty())
        av_dict_set(&options, "headers", headers.c_str(), 0);
    if (avformat_open_input(&format, url.c_str(), nullptr, &options) < 0) {
        av_dict_free(&options);
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }
    av_dict_free(&options);

    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format);
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }

    const AVCodec* decoder = nullptr;
    const int streamIndex = av_find_best_stream(
        format, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (streamIndex < 0 || !decoder) {
        avformat_close_input(&format);
        if (this->onStatus) this->onStatus("no-audio");
        this->active.store(false);
        return;
    }

    AVStream* stream = format->streams[streamIndex];
    AVCodecContext* codec = avcodec_alloc_context3(decoder);
    if (!codec ||
        avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
        if (codec) avcodec_free_context(&codec);
        avformat_close_input(&format);
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }
    if (codec->ch_layout.nb_channels <= 0)
        av_channel_layout_default(&codec->ch_layout, 2);
    else if (codec->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_default(&codec->ch_layout,
                                  codec->ch_layout.nb_channels);
    if (avcodec_open2(codec, decoder, nullptr) < 0) {
        avcodec_free_context(&codec);
        avformat_close_input(&format);
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }

    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, 1);
    SwrContext* swr = nullptr;
    if (swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_S16, kSampleRate,
                            &codec->ch_layout, codec->sample_fmt,
                            codec->sample_rate, 0, nullptr) < 0 ||
        !swr || swr_init(swr) < 0) {
        if (swr) swr_free(&swr);
        av_channel_layout_uninit(&outLayout);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
        if (this->onStatus) this->onStatus("error");
        this->active.store(false);
        return;
    }

    VoskRecognizer* recognizer =
        vosk_recognizer_new(model, static_cast<float>(kSampleRate));

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<int16_t> pending;
    double pendingStart = 0;   // media time of pending[0]
    double lastPts = -1;       // last decoded frame PTS
    double lastPartial = 0;    // wall clock of the last partial query
    std::string lastText;

    if (this->onStatus) this->onStatus("");

    auto feedPending = [&](double clock) {
        while (pending.size() >= (size_t)kChunkSamples) {
            if (this->stopRequested.load()) return;
            if (pendingStart > clock + this->lookaheadMs.load() / 1000.0)
                return;
            if (vosk_recognizer_accept_waveform(
                    recognizer, reinterpret_cast<const char*>(pending.data()),
                    kChunkSamples * 2)) {
                std::string text =
                    jsonText(vosk_recognizer_result(recognizer), "text");
                lastText = text;
                this->emit(text, true);
            } else {
                const auto now = std::chrono::steady_clock::now();
                const double seconds =
                    std::chrono::duration<double>(now.time_since_epoch())
                        .count();
                if (seconds - lastPartial > 0.3) {
                    lastPartial = seconds;
                    std::string text = jsonText(
                        vosk_recognizer_partial_result(recognizer), "partial");
                    if (!text.empty() && text != lastText) {
                        lastText = text;
                        this->emit(text, false);
                    }
                }
            }
            pending.erase(pending.begin(),
                          pending.begin() + kChunkSamples);
            pendingStart += (double)kChunkSamples / kSampleRate;
        }
    };

    while (!this->stopRequested.load()) {
        double clock = 0;
        bool paused = false;
        playbackState(clock, paused);

        // A large gap between the clock and the decoder means the user seeked:
        // drop the decoder backlog and restart recognition there.
        if (clock > 0.5 && lastPts >= 0 && std::fabs(clock - lastPts) > kSeekJump) {
            const int64_t target = av_rescale_q(
                (int64_t)(clock * AV_TIME_BASE), AV_TIME_BASE_Q,
                stream->time_base);
            if (av_seek_frame(format, streamIndex, target,
                              AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(codec);
                pending.clear();
                pendingStart = clock;
                lastPts = clock;
                lastText.clear();
                if (recognizer) vosk_recognizer_free(recognizer);
                recognizer = vosk_recognizer_new(model,
                                                 (float)kSampleRate);
                continue;
            }
        }

        if (paused) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }
        if (lastPts >= 0 && lastPts > clock + 1.2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }

        if (av_read_frame(format, packet) < 0) break;
        if (packet->stream_index != streamIndex) {
            av_packet_unref(packet);
            continue;
        }
        if (avcodec_send_packet(codec, packet) < 0) {
            av_packet_unref(packet);
            continue;
        }
        av_packet_unref(packet);

        while (avcodec_receive_frame(codec, frame) == 0) {
            const int64_t stamp = frame->best_effort_timestamp != AV_NOPTS_VALUE
                                      ? frame->best_effort_timestamp
                                      : frame->pts;
            double pts = lastPts;
            if (stamp != AV_NOPTS_VALUE)
                pts = (double)stamp * av_q2d(stream->time_base);
            if (pts < 0) pts = lastPts < 0 ? 0 : lastPts;
            lastPts = pts;

            const int maxOut = (int)av_rescale_rnd(
                swr_get_delay(swr, codec->sample_rate) + frame->nb_samples,
                kSampleRate, codec->sample_rate, AV_ROUND_UP);
            if (maxOut <= 0) continue;
            const size_t oldSize = pending.size();
            pending.resize(oldSize + (size_t)maxOut);
            uint8_t* out[1] = {
                reinterpret_cast<uint8_t*>(pending.data() + oldSize)};
            const uint8_t* const* in = frame->extended_data;
            const int got = swr_convert(swr, out, maxOut, in,
                                        frame->nb_samples);
            if (got <= 0) {
                pending.resize(oldSize);
                continue;
            }
            pending.resize(oldSize + (size_t)got);
            if (oldSize == 0) pendingStart = pts;

            double clockNow = 0;
            bool pausedNow = false;
            playbackState(clockNow, pausedNow);
            feedPending(clockNow);
        }
        av_frame_unref(frame);
    }

    if (recognizer) {
        std::string text = jsonText(vosk_recognizer_final_result(recognizer),
                                    "text");
        if (!text.empty()) this->emit(text, true);
        vosk_recognizer_free(recognizer);
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    swr_free(&swr);
    av_channel_layout_uninit(&outLayout);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    this->active.store(false);
}

void downloadAsrModel(
    std::function<void(int percent, const std::string& status)> progress,
    std::function<void(bool ok, const std::string& error)> done) {
    std::thread([progress = std::move(progress),
                 done = std::move(done)] {
        auto report = [&](int percent, const std::string& status) {
            if (progress) progress(percent, status);
        };
        auto fail = [&](const std::string& error) {
            if (done) done(false, error);
        };

        const std::string root = nxkit::dataPath("asr/");
        nxkit::ensureDirectory(root);
        const std::string zipPath = root + "model.zip";
        const std::string unpackDir = root + "unpack/";
        removeTree(unpackDir);
        removeTree(zipPath);
        nxkit::ensureDirectory(unpackDir);

        report(0, "downloading");
        FILE* out = fopen(zipPath.c_str(), "wb");
        if (!out) {
            fail("cannot create model archive");
            return;
        }

        cpr::Session session;
        session.SetUrl(cpr::Url{kModelUrl});
        session.SetOption(cpr::ConnectTimeout{20000});
        session.SetOption(cpr::Redirect{true});
        nxkit::HttpClient::applyCaBundle(session);
#ifdef __SWITCH__
        session.SetOption(cpr::VerifySsl{false});
#endif
        session.SetWriteCallback(cpr::WriteCallback(
            [out](std::string data, intptr_t) -> bool {
                if (data.empty()) return true;
                return fwrite(data.data(), 1, data.size(), out) == data.size();
            }));
        session.SetProgressCallback(cpr::ProgressCallback(
            [report](cpr::cpr_pf_arg_t total, cpr::cpr_pf_arg_t now,
                     cpr::cpr_pf_arg_t, cpr::cpr_pf_arg_t, intptr_t) -> bool {
                if (total > 0)
                    report((int)(now * 100 / total), "downloading");
                return true;
            }));

        cpr::Response response = session.Get();
        const bool writeOk = fflush(out) == 0;
        fclose(out);
        if (!writeOk || !response.error.message.empty() ||
            response.status_code != 200) {
            removeTree(zipPath);
            fail(response.error.message.empty()
                     ? "http " + std::to_string(response.status_code)
                     : response.error.message);
            return;
        }

        report(100, "extracting");
        ArchiveExtractResult extracted = extractArchive(zipPath, unpackDir);
        if (!extracted.ok) {
            removeTree(zipPath);
            removeTree(unpackDir);
            fail(extracted.error.empty() ? "unpack failed" : extracted.error);
            return;
        }

        const std::string modelRoot = findModelRoot(unpackDir);
        if (modelRoot.empty()) {
            removeTree(zipPath);
            removeTree(unpackDir);
            fail("model files missing in archive");
            return;
        }

        const std::string target = LiveAsr::modelDir();
        removeTree(target);
        nxkit::ensureDirectory(root);
        if (rename(modelRoot.c_str(), target.c_str()) != 0) {
            removeTree(zipPath);
            removeTree(unpackDir);
            fail("cannot move model into place");
            return;
        }
        removeTree(zipPath);
        removeTree(unpackDir);
        report(100, "done");
        if (done) done(true, std::string());
    }).detach();
}

}  // namespace cloud

#else  // CLOUD_HAS_VOSK

namespace cloud {

LiveAsr& LiveAsr::instance() {
    static LiveAsr asr;
    return asr;
}

LiveAsr::~LiveAsr() {
    if (this->worker.joinable()) this->worker.join();
}

bool LiveAsr::modelReady() { return false; }

std::string LiveAsr::modelDir() { return std::string(); }

void LiveAsr::setTextCallback(TextCallback callback) {
    this->onText = std::move(callback);
}

void LiveAsr::setStatusCallback(StatusCallback callback) {
    this->onStatus = std::move(callback);
}

bool LiveAsr::start(const std::string&, const std::string&) { return false; }

void LiveAsr::stop() {}

void LiveAsr::emit(const std::string&, bool) {}

void LiveAsr::run(std::string, std::string) {}

bool LiveAsr::applyQuality(int) { return false; }

void LiveAsr::unloadModel() {}

void LiveAsr::setLookaheadMs(int) {}

void downloadAsrModel(
    std::function<void(int, const std::string&)>,
    std::function<void(bool, const std::string&)> done) {
    if (done) done(false, "speech recognition is not available");
}

}  // namespace cloud

#endif  // CLOUD_HAS_VOSK
