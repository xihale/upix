#pragma once
#include "app/job_phase.hpp"
#include "core/batch.hpp"
#include "core/config.hpp"
#include "core/distributed/connection_card.hpp"
#include "core/distributed/coordinator.hpp"
#include "core/distributed/identity.hpp"
#include "core/distributed/protocol.hpp"
#include "core/model_downloader.hpp"
#include "core/model_families.hpp"
#include "core/model_install.hpp"
#include "core/model_manager.hpp"
#include "core/model_metadata.hpp"
#include "core/serve/daemon.hpp"
#include "core/serve/daemon_control.hpp"
#include "utils/encoder_options.hpp"
#include "utils/image.hpp"
#include "utils/local_socket.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace upix::gui {

namespace detail {
struct PrefsData;
} // namespace detail

struct InputItem {
    std::uint64_t id = 0;
    std::string path;
    std::string name;
    std::string batch_root;
    std::string output_path;
    bool is_dir = false;
    int count = 1;
    int width = 0;
    int height = 0;
    bool is_animated = false;
    int frame_count = 0;
    bool wrote_static_fallback = false;
    int output_frame_count = 0;
    std::string status_text;
    int status_kind = 0; // 0=pending, 1=running, 2=done, 3=error
    bool skipped = false;
    upix::SkipReason skip_reason = upix::SkipReason::AlreadySuperResolved;
    std::string sr_model;
    int sr_scale = 0;
    std::string error_message;
    std::string error_detail;
};

struct ModelItem {
    std::string name;
    std::string short_name;
    int scale = 4;
    std::string size;
    std::string scene;
    bool recommended = false;
    bool remote = false;
};

struct ModelFamily {
    std::string label;
    std::vector<ModelItem> items;
};

enum class NoticeSeverity { Info, Warning, Error };

struct JobState {
    JobPhase phase = JobPhase::Idle;
    std::string message;
    std::string diag_detail;
    std::string missing_model;
    int index = 0;
    int total = 0;
    int percent = 0;
    int tiles_done = 0;
    int tiles_total = 0;
    int eta_sec = 0;
    double elapsed_sec = 0.0;
    std::string current_file;
    std::vector<std::string> outputs;
    int in_w = 0, in_h = 0;
    int out_w = 0, out_h = 0;
    std::string out_size_str;
    int active_gpu_workers = 0;
};

struct TrustedDeviceItem {
    std::string name;
    std::string fingerprint;
    bool online = false;
};

struct HostState {
    bool running = false;
    std::string qr_payload;
    std::string fingerprint;
    std::vector<std::string> ips;
    int selected_ip_idx = 0;
    int port = 9527;
    int task_percent = -1;
    std::vector<std::string> logs;
    std::uint64_t logs_seq = 0;
    std::string pending_device;
    std::string pending_fp;
    std::vector<TrustedDeviceItem> trusted_devices;
};

struct DaemonState {
    bool running = false;
    bool loading = false;
    int pid = 0;
    int idle_secs = 300;
    std::string label;
    int gpu_id = -1;
};

struct WorkflowSettings {
    std::string model = "Real-ESRGANv3-anime-x2";
    std::string format = "";
    int quality = 90;
    int jpeg_subsampling = 420;
    int avif_subsampling = 420;
    int avif_speed = 6;
    bool webp_lossless = false;
    int webp_method = -1;
    int png_level = -1;
    upix::BitDepth bit_depth = upix::BitDepth::Auto;
    std::string output_size_mode = "native";
    double output_scale = 2.0;
    int output_width = 0;
    int output_height = 0;
    bool lock_aspect = true;
    std::string custom_out_dir = "";
    std::string filename_template = "";
    upix::OverwritePolicy overwrite_policy = upix::OverwritePolicy::Overwrite;
    bool overwrite_original = false;
    bool backup_original = true;
    bool recursive = false;
    bool tta_mode = false;
    bool double_upscale = false;
    bool force = false;

    bool equals(const WorkflowSettings& other) const noexcept;
};

struct WorkflowPreset {
    std::string id;
    std::string name;
    bool builtin = false;
    WorkflowSettings settings;
};

struct Snapshot {
    static constexpr const char* kDefaultModel = "Real-ESRGANv3-anime-x2";

    std::string version = "0.2.0";
    std::vector<InputItem> inputs;
    int active_input = 0;
    std::string model = kDefaultModel;
    std::string format = ""; // "" (跟随), "png", "jpg", "webp", "gif", "avif", "tiff", "bmp"
    int quality = 90;
    int jpeg_subsampling = 420;       // 420 / 422 / 444
    int avif_subsampling = 420;       // 420 / 444
    int avif_speed = 6;               // 4 (精细), 6 (均衡), 8 (快速)
    bool webp_lossless = false;
    int webp_method = -1;             // -1 (auto) or 0..6
    int png_level = -1;               // -1 (auto) or 0..9
    upix::BitDepth bit_depth = upix::BitDepth::Auto; // auto / 8 / 16 (PNG, TIFF)
    std::string output_size_mode = "native"; // "native" | "scale" | "custom"
    double output_scale = 2.0;               // used when output_size_mode == "scale"
    int output_width = 0;                    // used when output_size_mode == "custom" (0 = auto)
    int output_height = 0;                   // used when output_size_mode == "custom" (0 = auto)
    bool lock_aspect = true;
    std::string custom_out_dir = "";  // "" = 原图同目录
    std::string filename_template = "";
    upix::OverwritePolicy overwrite_policy = upix::OverwritePolicy::Overwrite;
    bool overwrite_original = false;
    bool backup_original = true;
    bool recursive = false;
    bool gpu = true;
    int gpu_id = -1;                  // -1 = auto, >= 0 = explicit Vulkan GPU index
    bool auto_multi_gpu = false;      // true = automatic multi-GPU across eligible discrete GPUs
    std::vector<int> gpu_ids;         // explicit multi-GPU device indices
    std::vector<upix::DeviceCapability> gpu_devices;
    int tile_size = 0;                // 0 = 自动, 512, 256, 128
    bool tta_mode = false;
    bool double_upscale = false;
    bool force = false;
    bool dark_mode = true;
    bool reduce_motion = false;
    std::string language = "auto";    // "auto" | "zh-CN" | "en"

    std::vector<WorkflowPreset> presets;
    std::string active_preset_id;
    bool preset_modified = false;

    std::string models_dir;
    std::string logs_dir;
    std::string model_source;         // "hf-mirror", "hf", "github"
    std::vector<ModelItem> installed;
    std::vector<ModelFamily> installed_groups;
    std::vector<ModelItem> remote;
    std::vector<ModelFamily> remote_groups;
    std::string remote_error;
    std::string models_status;
    std::string downloading;
    int download_pct = -1;
    bool download_cancelling = false;

    JobState job;
    HostState host;
    DaemonState daemon;

    std::string notice;
    NoticeSeverity notice_severity = NoticeSeverity::Info;
    int notice_seq = 0;

    std::uint64_t models_seq = 0;
    std::size_t done_count = 0;
    std::size_t failed_count = 0;
    bool has_batch_root = false;
};

struct ClipboardImageBuffer {
    std::string format; // "png", "webp", "jpeg", "avif", "bmp"
    std::vector<std::uint8_t> bytes;
};

using ClipboardBmpFallback = std::function<std::optional<upix::Image>(std::span<const std::uint8_t>)>;

// Resolve the default desktop diagnostic logs directory (adjacent to gui-prefs.json).
std::string defaultLogsDir();

class AppState {
public:
    AppState();
    explicit AppState(std::string custom_prefs_path);
    ~AppState();

    AppState(const AppState&) = delete;
    AppState& operator=(const AppState&) = delete;

    // Thread-safe snapshot copy / CoW shared pointer for rendering on the main thread
    Snapshot snapshot() const;
    std::shared_ptr<const Snapshot> snapshotPtr() const;

    // Register a thread-safe wakeup callback (e.g. SDL_PushEvent) fired on post/publish
    void setWakeupCallback(std::function<void()> cb);

    // Drain queued main-thread tasks; returns true if state changed
    bool pollEvents();

    // Post a callback to run on the main thread during pollEvents()
    void post(std::function<void()> fn);

    // Spawn a lifecycle-managed background worker joined cleanly on AppState shutdown
    void spawnWorker(std::function<void(std::shared_ptr<std::atomic<bool>> alive)> fn);

    // Monotonic generation token for coalescing rapid clipboard copy requests
    std::uint64_t beginClipboardCopyGeneration() noexcept;
    std::uint64_t clipboardCopyGeneration() const noexcept;

    // Fixture states for --shot / preview
    void applyFixture(const std::string& state);

    // Commands
    void addPaths(const std::vector<std::string>& paths);
    void addPathsAsync(const std::vector<std::string>& paths);
    void addFolder(const std::string& path, bool recursive);
    void addFolderAsync(const std::string& path, bool recursive);
    bool addFromClipboardText(const std::string& text);
    bool addFromClipboardRgba(int width, int height, const std::uint8_t* rgba, std::size_t bytes);
    void pasteFromClipboardAsync(std::string text, std::vector<ClipboardImageBuffer> images = {},
                                 ClipboardBmpFallback bmpFallback = {});
    void clearInputs();
    void removeInput(const std::string& path);
    void setActiveInput(int idx);
    void startJob(bool forceOverride = false,
                  std::optional<upix::OverwritePolicy> overwritePolicyOverride = std::nullopt);
    void retryFailedItems(bool forceOverride = false);
    void retryItem(std::uint64_t id, bool forceOverride = false);
    void cancelJob();
    void dismissError();

    void setModel(const std::string& m);
    void setFormat(const std::string& f);
    void setQuality(int q);
    void setPngLevel(int level);
    void setJpegSubsampling(int subsampling);
    void setAvifSubsampling(int subsampling);
    void setAvifSpeed(int s);
    void setWebpLossless(bool lossless);
    void setWebpMethod(int method);
    void setBitDepth(upix::BitDepth depth);
    void setOutputSizeMode(const std::string& mode);
    void setOutputScale(double scale);
    void setOutputWidth(int width);
    void setOutputHeight(int height);
    void setLockAspect(bool lock);
    void setTileSize(int ts);
    void setGpu(bool g);
    void setGpuId(int id);
    void setAutoMultiGpu(bool enabled);
    void setGpuIds(std::vector<int> ids);
    void ensureGpuDevicesLoaded();
    void setGpuDeviceProberForTesting(std::function<std::vector<upix::DeviceCapability>()> prober);
    void setTtaMode(bool enabled);
    void setDoubleUpscale(bool enabled);
    void setForce(bool f);
    void setOverwriteOriginal(bool ov);
    void setBackupOriginal(bool b);
    void setRecursive(bool r);
    void setCustomOutDir(const std::string& dir);
    void setFilenameTemplate(const std::string& tmpl);
    void setOverwritePolicy(upix::OverwritePolicy policy);
    void setDarkMode(bool dark, bool persist = true);
    void setReduceMotion(bool reduce);
    void setLanguage(const std::string& lang, bool persist = true);

    bool applyPreset(const std::string& presetId);
    bool detachPreset();
    bool saveActivePreset();
    bool savePresetAs(const std::string& name, std::string* errorOut = nullptr);
    bool renamePreset(const std::string& presetId, const std::string& name, std::string* errorOut = nullptr);
    bool resetActivePreset();
    bool deletePreset(const std::string& presetId);

    void setModelSource(const std::string& src);
    void refreshModels();
    void importModels(const std::vector<std::string>& paths);
    void downloadModel(const std::string& name);
    void cancelModelDownload();
    void removeModel(const std::string& name);
    void clearModelsStatus();

    void toggleDaemon();
    void refreshDaemonStatus();
    void setDaemonIdleSecs(int secs);

    void hostStart();
    void hostStop();
    void setHostPort(int port);
    void selectHostIp(int idx);
    void hostDecide(bool allow);
    void removeTrustedDevice(const std::string& fingerprint);
    void clearTrustedDevices();

    void setNotice(const std::string& msg, NoticeSeverity severity = NoticeSeverity::Info);
    void clearNotice();
    std::string buildDiagnosticReport() const;

private:
    struct TrackedWorker {
        std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
        std::jthread thread;
    };

    enum class JobRunMode { All, FailedOnly, SingleItem };

    void initRuntime();
    void launchJob(JobRunMode mode, std::uint64_t targetItemId, bool forceOverride,
                   std::optional<upix::OverwritePolicy> overwritePolicyOverride = std::nullopt);
    void reapWorkers();
    void rebuildModelGroups();
    void startModelDownload(const std::string& name, std::optional<upix::RemoteModel> prefetched);
    void loadPrefs();
    void scheduleSavePrefs();
    void updatePresetDirtyLocked();
    bool isJobBusy() const;
    std::optional<bool> beginPathAdd();
    bool prepareFolderAdd(bool recursive);
    void assignScanNotice(int skipped, bool emptyDir);
    void mergeScannedItems(std::vector<InputItem>& items, int skipped, bool emptyDir);
    void assignNotice(std::string msg, NoticeSeverity severity);
    void publishLocked();
    void notifyWakeup();
    std::string resolvePrefsPath() const;

    mutable std::mutex mtx_;
    Snapshot snap_;
    std::unordered_set<std::string> input_paths_;
    std::shared_ptr<const Snapshot> published_ = std::make_shared<const Snapshot>();
    std::vector<std::function<void()>> queue_;
    std::atomic<bool> dirty_{true};
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> shutdown_cancel_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> download_cancel_;
    std::uint64_t next_input_id_ = 1;
    std::string prefs_path_;
    bool auto_dl_default_attempted_ = false;
    bool fake_mode_ = false;
    std::atomic<bool> gpu_devices_probe_started_{false};
    std::atomic<std::uint64_t> clipboard_copy_gen_{0};
    std::function<std::vector<upix::DeviceCapability>()> gpu_device_prober_;

    std::mutex wakeup_mtx_;
    std::function<void()> wakeup_cb_;

    std::mutex prefs_mtx_;
    std::condition_variable prefs_cv_;
    bool prefs_dirty_ = false;
    bool prefs_stop_ = false;
    std::chrono::steady_clock::time_point prefs_deadline_{};
    std::unique_ptr<detail::PrefsData> pending_prefs_;
    std::string pending_prefs_path_;
    std::jthread prefs_thread_;

    std::mutex trust_file_mtx_;

    // Background job / worker / host coordination
    std::atomic<bool> job_cancel_{false};
    std::jthread job_thread_;

    std::mutex workers_mtx_;
    std::vector<TrackedWorker> workers_;

    struct HostWorker;
    std::unique_ptr<HostWorker> host_worker_;
    std::shared_future<void> host_stop_future_;
};

} // namespace upix::gui
