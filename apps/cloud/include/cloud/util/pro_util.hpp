//
// cloud: Pro（后台下载）的解锁状态与 sysmodule 安装。
//
// 模块只能随开机加载，所以「解锁」和「安装」是连着做的：解锁即写卡，写完提示
// 重启。
//

#pragma once

#include <functional>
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

/// 配置里记着的授权码；没授权过是空串。授权页把它显示在行上，用户能对着后台
/// 核对自己当初领的是哪个码。
std::string proCodeStored();

/// 记录解锁结果。
void setProActivated(bool value);

/// 授权通过之后的一次性动作：写卡装模块、放好 overlay，再把「要重启才生效」以及
/// 「面板要靠 Tesla」说给用户。授权码页与设置页走的是同一条路。
void activatePro();

/// 授权码验证：ecfun 后台生成，一个码绑一台设备，验证通过才解锁后台下载。
/// onDone 在 worker 线程回来；error 是后台的说法（「授权码不存在」之类），
/// 空串表示连请求都没成功。
void validateProCode(const std::string& code,
                     std::function<void(bool ok, const std::string& error)> onDone);

/// 模块当前状态。
ProModuleState proModuleState();

/// 模块在跑，可以把活交给它。
bool proModuleAvailable();

/// 把内嵌的 anycloud.nsp 写到 atmosphere/contents/<tid>/exefs.nsp，并放好
/// boot2.flag（没有它 Atmosphere 不会在开机时加载）。
/// 返回 false 表示写不进去。
bool proInstallModule();

/// 卸掉：连目录带 boot2.flag 一起删，并记下「未解锁」。同样要重启才生效。
///
/// overlay 不跟着删 —— app 内那条路现在也写 .state，所以没有模块时 overlay 照样
/// 有东西可显示。
void proUninstallModule();

/// 模块没有自己的 romfs，curl 要验服务器证书就得读卡上的 CA 包。第一次把活交给
/// 模块之前补上这一份。
bool ensureModuleCaCert();

/// 把内嵌的 Tesla overlay 写到 switch/.overlays/，Tesla 菜单里就会出现
/// 「AnyCloud 下载」这一项 —— app 挂起之后也能看进度。
bool ensureOverlay();

// --- 下载 -------------------------------------------------------------------

/// 下发一个下载任务。`token` 变化即视为新任务，模块会重下。
void proRequestDownload(const std::string& id, const std::string& url,
                        const std::string& path,
                        const std::vector<std::string>& headers, long token);

/// 读回某个下载任务的进度。
ProDownloadProgress proDownloadProgress(const std::string& id);

/// 把任务状态写成 <id>.state —— 也就是 Tesla overlay 读的那个文件。
///
/// app 内那条路（没装 sysmodule，或者装了还没重启）也得写。不写的话 overlay 会
/// 一直显示「没有进行中的下载」，哪怕 app 正在下 —— 用户只会以为它坏了。
void proWriteTaskState(const std::string& id, const std::string& name,
                       const std::string& state, uint64_t received,
                       uint64_t total, const std::string& error);

/// 让模块停下这一项（写 <id>.cancel，模块在下一次进度回调里看见就收手）。
void proCancelDownload(const std::string& id);

}  // namespace cloud