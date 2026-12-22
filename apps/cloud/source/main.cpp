//
// cloud: entry point of the cloud drive app.
//

#include <borealis.hpp>

#include <cstdlib>
#include <exception>
#include <fstream>
#include <malloc.h>
#include <mutex>

#ifdef __SWITCH__
#include <switch.h>

#include <netdb.h>

// libnx's DNS resolver keeps one request/cancel state per library build, not
// per thread. The app resolves two names at the same time when a share starts:
// libsmb2 looks up the SMB host while mpv looks up the local bridge. That race
// corrupts the resolver's internal buffers and the next free() inside
// getaddrinfo faults (seen in the crash reports while opening SMB videos).
// Serialise every lookup through the linker's --wrap hooks instead.
namespace {
std::recursive_mutex gResolverMutex;
}

extern "C" int __real_getaddrinfo(const char* node, const char* service,
                                  const struct addrinfo* hints,
                                  struct addrinfo** res);
extern "C" struct hostent* __real_gethostbyname(const char* name);

extern "C" int __wrap_getaddrinfo(const char* node, const char* service,
                                  const struct addrinfo* hints,
                                  struct addrinfo** res) {
    std::lock_guard<std::recursive_mutex> lock(gResolverMutex);
    return __real_getaddrinfo(node, service, hints, res);
}

extern "C" struct hostent* __wrap_gethostbyname(const char* name) {
    std::lock_guard<std::recursive_mutex> lock(gResolverMutex);
    return __real_gethostbyname(name);
}
#endif

#include "cloud/drive/drive_manager.hpp"
#include "cloud/drive/smb_bridge.hpp"
#include "cloud/main_activity.hpp"
#include "cloud/pages/login_page.hpp"
#include "cloud/util/error_log.hpp"
#include "cloud/util/sd_share.hpp"
#include "cloud/util/trace_log.hpp"
#include "nxkit/app.hpp"
#include "nxkit/config.hpp"

#ifdef NXKIT_WITH_MPV
#include "nxkit/media/mpv_core.hpp"
#endif

#ifndef NXKIT_APP_VERSION
#define NXKIT_APP_VERSION "unknown"
#endif

#ifdef __SWITCH__
// 把当前版本落盘，供应用商店（updater.nro）按版本号判断是否可更新；
// 手动用 USB 推送、没经过商店安装的 NRO 没有 .version 文件，商店只能退回
// 按文件体积比较，体积相同的两个版本就会被误判为「已是最新」。
static void recordInstalledVersion() {
    std::ofstream file("sdmc:/switch/cloud.nro.version",
                       std::ios::binary | std::ios::trunc);
    if (file) file << NXKIT_APP_VERSION;
}
#else
static void recordInstalledVersion() {}
#endif

#ifdef BUILTIN_NSP
// 1.6.6 起桌面图标改用新的转发器标题号；以新图标启动时删掉旧标题，
// 避免主菜单同时留着旧的快捷方式。以旧标题运行时跳过，避免删除正在运行的标题。
// 注意：这里不能用 mini::GetTitleID()，它读取的是 InstallSD 内部记录的列表，
// 启动时列表为空，越界访问会直接崩溃。
static void removeLegacyDesktopIcon() {
    constexpr u64 kLegacyTitleId = 0x010FF000FFFF0103ULL;
    u64 programId = 0;
    if (R_FAILED(svcGetInfo(&programId, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)))
        return;
    if (programId == kLegacyTitleId) return;
    if (R_FAILED(nsInitialize())) return;
    nsDeleteApplicationCompletely(kLegacyTitleId);
    nsExit();
}
#else
static void removeLegacyDesktopIcon() {}
#endif

int main(int argc, char** argv) {
    // An uncaught exception would otherwise just abort without a trace; keep
    // one line on the card so the next launch can report it.
    std::set_terminate([] {
        std::string reason = "std::terminate";
        try {
            if (std::exception_ptr current = std::current_exception())
                std::rethrow_exception(current);
        } catch (const std::exception& e) {
            reason += std::string(": ") + e.what();
        } catch (...) {
            reason += ": unknown exception";
        }
        cloud::ErrorLog::instance().write(reason);
        cloud::TraceLog::instance().flush("terminate");
        std::abort();
    });

    recordInstalledVersion();
    removeLegacyDesktopIcon();

#ifdef NXKIT_WITH_MPV
    // Mirror mpv's decoder / demuxer / network errors into the crash log so a
    // playback failure can be diagnosed without a PC. URLs and card paths are
    // scrubbed, identical consecutive lines are skipped and the stream is
    // capped, so a failing decoder cannot flood the file.
    nxkit::MPVCore::LOG_CALLBACK = [](const std::string& level,
                                      const std::string& text) {
        static std::mutex mutex;
        static std::string last;
        static int count = 0;

        const std::string line = "mpv[" + level + "] " + text;
        std::lock_guard<std::mutex> lock(mutex);
        if (line == last) return;
        if (++count > 80) return;
        last = line;
        cloud::ErrorLog::instance().writeScrubbed(line);
    };
#endif

    nxkit::AppConfig config;
    config.title = "AnyCloud";
    // Teal accent matching the AnyCloud icon.
    config.lightAccent = nvgRGB(20, 190, 140);
    config.darkAccent = nvgRGB(60, 220, 170);

    // Temporary: CLOUD_DEBUG_LOGIN=1 opens the QR login page directly.
    const bool debugLogin = std::getenv("CLOUD_DEBUG_LOGIN") != nullptr;

    // Created after runApp() has loaded the config, so providers see the
    // credentials saved by a previous session.
    config.createActivity = [debugLogin] -> brls::Activity* {
        // Media options come from the settings page. mpv is lazily initialised
        // on the first playback, so applying them here (after runApp() loaded
        // config.json, before any player exists) is early enough.
#ifdef NXKIT_WITH_MPV
        auto& settings = nxkit::Config::instance();
        nxkit::MPVCore::HARDWARE_DEC = settings.getBool("player.hwdec", true);
        const std::string method =
            settings.getString("player.hwdec_method", "auto");
        // An unknown value would make mpv fail to create the decoder.
        nxkit::MPVCore::PLAYER_HWDEC_METHOD =
            (method == "auto" || method == "nvtegra" ||
             method == "nvtegra-copy" || method == "no")
                ? method
                : "auto";
        nxkit::MPVCore::LOW_QUALITY =
            settings.getBool("player.low_quality", false);
        // Small demuxer cache so large streams do not stutter. The bridge
        // serves from the LAN, so 10 MiB forward is plenty; the 4K copy-back
        // decoder needs the heap more than the cache does.
        nxkit::MPVCore::INMEMORY_CACHE = 10;
#endif
        cloud::ErrorLog::instance().beginSession(NXKIT_APP_VERSION);
        cloud::DriveManager::instance().init();
        {
            // Close the LAN sockets while the platform is still alive: leaving
            // accept()/recv() blocked makes libnx's socketExit hang and the
            // console stops at a black screen after quitting.
            brls::Application::getExitEvent()->subscribe([] {
                cloud::SmbBridge::instance().stop();
                cloud::SdShare::instance().stop();
            });
        }
        {
            // Breadcrumb: how many providers loaded and which one is active.
            // Provider ids only, no account data.
            auto& manager = cloud::DriveManager::instance();
            auto active = manager.current();
            cloud::ErrorLog::instance().write(
                "app: 初始化完成 providers=" +
                std::to_string(manager.providers().size()) + " active=" +
                (active ? active->id() : std::string("none")));
            // A 4K hardware decoder needs a large frame pool, and applet mode
            // caps the heap far below a full-memory launch: keep both numbers
            // in the log so a failed hardware decoder can be told apart from a
            // codec mpv simply cannot handle.
            const struct mallinfo heap = mallinfo();
            u64 totalMemory = 0, usedMemory = 0;
            svcGetInfo(&totalMemory, InfoType_TotalMemorySize,
                       CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&usedMemory, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE,
                       0);
            cloud::ErrorLog::instance().write(
                "app: heap arena=" + std::to_string((long long)heap.arena) +
                " free=" + std::to_string((long long)heap.fordblks) +
                " applet=" + std::to_string((int)appletGetAppletType()) +
                " total=" + std::to_string((long long)totalMemory) +
                " used=" + std::to_string((long long)usedMemory));
        }
        if (debugLogin) return new cloud::LoginPage();
        // 相册启动（Applet 模式）的堆上限远低于正式应用，播放视频会整机崩，
        // 也拦不住所有播放入口，所以在进入主界面之前直接挡住。
        // 这里把这个弹窗当作唯一的 Activity 返回：主界面根本不创建，背后
        // 没有可聚焦的内容，摇杆选不到任何东西。
        // 不加按钮：按钮点击会走 dismiss → popActivity，而这里只有这一个
        // Activity，pop 不掉反而会再弹一次「确定要退出吗」，直接把 A 绑成退出。
        if (appletGetAppletType() != AppletType_Application) {
            auto* dialog =
                new brls::Dialog(brls::getStr("cloud/applet_warning"));
            dialog->setCancelable(false);
            dialog->registerAction(brls::getStr("cloud/applet_exit"),
                                   brls::BUTTON_A, [](brls::View*) -> bool {
                                       brls::Application::quit();
                                       return true;
                                   });
            // B 吞掉，不落到框架的「确定要退出吗」。
            dialog->registerAction("", brls::BUTTON_B,
                                   [](brls::View*) -> bool { return true; });
            return new brls::Activity(dialog);
        }
        return new cloud::MainActivity();
    };

    const int result = nxkit::runApp(config);
    cloud::ErrorLog::instance().endSession();
    return result;
}
