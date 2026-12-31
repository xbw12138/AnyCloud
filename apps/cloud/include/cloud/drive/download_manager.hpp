//
// cloud: background file downloads to the local filesystem.
//

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cloud/drive/drive_provider.hpp"

namespace cloud {

enum class DownloadState { Queued, Running, Done, Failed, Cancelled };

/// Direction of a transfer shown by the download manager.
enum class TransferKind { Download, Upload };

struct DownloadTask {
    uint64_t id = 0;
    std::string name;
    /// Display name of the drive the file came from, e.g. "115网盘".
    std::string provider;
    std::string path;
    uint64_t received = 0;
    uint64_t total = 0;
    DownloadState state = DownloadState::Queued;
    std::string error;
    TransferKind kind = TransferKind::Download;
    /// Which route this task took: the sysmodule (keeps going after the app is
    /// suspended or closed) or inside the app. Shown as a badge so the choice
    /// is visible on the transfer page.
    bool viaModule = false;
    /// False for records restored from disk: their download url is gone, so
    /// they can only be deleted, not retried.
    bool retryable = true;
};

class DownloadManager {
public:
    static DownloadManager& instance();

    /// Queues `file` into `directory` (created when missing). `viaModule` picks
    /// the route: the sysmodule keeps going after the app is suspended or
    /// closed, while an in-app transfer stops with the app. Chosen once, at the
    /// moment the download starts — a task in the list never changes route.
    uint64_t start(std::shared_ptr<DriveProvider> provider, const DriveFile& file,
                   const std::string& directory, bool viaModule);

    /// Queues `localPath` for upload into the drive folder `parentId`.
    uint64_t upload(std::shared_ptr<DriveProvider> provider,
                    const std::string& parentId, const std::string& localPath,
                    const std::string& name,
                    std::function<void(bool ok)> onDone = {});

    void cancel(uint64_t id);
    /// Re-queues a failed/cancelled task, resolving a fresh download url.
    void retry(uint64_t id);
    /// Drops a task from the list, cancelling it first when still running.
    void remove(uint64_t id);
    /// Drops finished (done/failed/cancelled) tasks from the list.
    void clearFinished();
    std::vector<DownloadTask> snapshot() const;

    /// Number of tasks. The download page's refresh timer polls this instead of
    /// taking a snapshot just to compare sizes.
    size_t taskCount() const;

    /// True while at least one task is queued or transferring. Nothing on the
    /// download page changes on its own when this is false.
    bool hasActiveTransfer() const;

    /// What a task for this exact file (same drive) already is, if anything.
    /// The caller asks before starting one so it can decide between "go look at
    /// it", "ask whether to download another copy" and "just start".
    enum class ExistingTask { None, InFlight, Done };
    ExistingTask existingTaskFor(const std::string& providerId,
                                 const std::string& fileId) const;

private:
    DownloadManager();

    struct TaskState {
        uint64_t id = 0;
        std::string name;
        std::string provider;
        /// Id of the drive the task belongs to; survives renames and tells
        /// SMB shares with the same display name apart.
        std::string providerId;
        std::string directory;
        std::string path;
        uint64_t received = 0;
        uint64_t total = 0;
        DownloadState state = DownloadState::Queued;
        std::string error;
        TransferKind kind = TransferKind::Download;
        /// This task's route, picked when it was started. Retry follows it.
        bool viaModule = false;
        /// Upload source file and target drive folder (uploads only).
        std::string localPath;
        std::string parentId;
        /// Called on the UI thread when an upload started from a page ends.
        std::function<void(bool ok)> onUploadDone;
        std::atomic<bool> cancelled{false};
        // Kept so a failed task can be retried later.
        std::shared_ptr<DriveProvider> providerRef;
        DriveFile file;
    };

    void launch(const std::shared_ptr<TaskState>& state);
    void launchUpload(const std::shared_ptr<TaskState>& state);
    /// Pro 模块在跑时的下载：写成 .req 交给模块，再轮询 .state 把进度搬回来。
    /// 模块不在 app 的生命周期里，所以 app 按 HOME 被 suspend 之后它照下。
    void launchInModule(const std::shared_ptr<TaskState>& state,
                        const std::string& url, const std::string& headers,
                        const std::string& path);
    void pollModuleTask(const std::shared_ptr<TaskState>& state);

    void update(const std::shared_ptr<TaskState>& state,
                std::function<void(TaskState&)> mutate);

    /// Keeps the console from sleeping while any transfer is queued or running,
    /// and releases it once the queue is idle. The Switch's automatic screen
    /// dimming / sleep timer would otherwise suspend the download thread mid-
    /// transfer and the connection times out.
    void syncScreenDimming();

    void loadHistory();
    void saveHistory();

    mutable std::mutex mutex;
    std::vector<std::shared_ptr<TaskState>> tasks;
    uint64_t nextId = 1;
    /// Whether the download hold is currently taken, so repeated sync calls
    /// only touch the keep-awake count on a real idle <-> active transition.
    std::atomic<bool> screenHoldActive{false};
};

}  // namespace cloud
