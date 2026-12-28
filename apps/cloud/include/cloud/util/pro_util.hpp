//
// cloud: Pro（后台播放与后台下载）的解锁状态与 sysmodule 安装。
//
// 这两个能力都要求模块在跑，而模块只能随开机加载 —— 所以「解锁」和「安装」是
// 连着做的：解锁即写卡，写完提示重启。
//

#pragma once

#include <string>
#include <vector>

namespace cloud {

/// Pro 能力相对 app 的三种状态。
enum class ProModuleState {
    /// SD 卡上还没有这个 sysmodule。
    NotInstalled,
    /// 装好了但还没重启过，模块没在跑。
    Installed,
    /// 模块活着（心跳文件在）。
    Running,
};

/// 一个下载任务的进度。`valid` 为 false 表示还没读过状态文件。
struct ProDownloadProgress {
    bool valid = false;
    /// queued / running / done / error / cancelled。
    std::string state;
    long long received = 0;
    long long total = 0;
    std::string error;
};

/// 与 sysmodule/anycloud.json 的 title_id 一致。
constexpr unsigned long long kProModuleTitleId = 0x00FF0000A53B5A58ULL;

/// 是否已解锁。付费在站外完成（Switch 上付不了钱），这里只记结果。
bool proActivated();

/// 记录解锁结果。
void setProActivated(bool value);

/// 模块当前状态。
ProModuleState proModuleState();

/// 模块在跑，可以把活交给它。
bool proModuleAvailable();

/// 把内嵌的 anycloud.nsp 写到 atmosphere/contents/<tid>/exefs.nsp，并放好
/// boot2.flag（没有它 Atmosphere 不会在开机时加载）。
/// 返回 false 表示写不进去。
bool proInstallModule();

// --- 播放 -------------------------------------------------------------------

/// 模块是不是正在放音频（读 player.state）。app 与模块各只有一条音频输出，
/// 所以这是「该谁出声」的唯一判据。
bool proModulePlaysAudio();

/// 写播放列表。每一项是直链或 sdmc: 路径；裸文件名由模块按 /media/ 解析。
void proSetPlaylist(const std::vector<std::string>& entries);

/// 下发播放命令：play / pause / resume / stop / next / prev。
void proSendCommand(const std::string& command);

// --- 下载 -------------------------------------------------------------------

/// 下发一个下载任务。`token` 变化即视为新任务，模块会重下。
void proRequestDownload(const std::string& id, const std::string& url,
                        const std::string& path,
                        const std::vector<std::string>& headers, long token);

/// 读回某个下载任务的进度。
ProDownloadProgress proDownloadProgress(const std::string& id);

/// 让模块停下这一项（写 <id>.cancel，模块在下一次进度回调里看见就收手）。
void proCancelDownload(const std::string& id);

}  // namespace cloud