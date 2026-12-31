#include "app_state/internal.hpp"
#include "core/gpu_deep_idle.hpp"
#include "diagnostics.hpp"
#include "i18n.hpp"
#include "utils/logger.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

namespace upix::gui {

AppState::AppState() {
    initRuntime();
}

AppState::AppState(std::string custom_prefs_path)
    : prefs_path_(std::move(custom_prefs_path)) {
    initRuntime();
}

void AppState::initRuntime() {
#ifdef UPIX_VERSION
    snap_.version = UPIX_VERSION;
#endif
    snap_.models_dir = upix::default_models_dir();
    snap_.logs_dir = defaultLogsDir();
    snap_.model_source = std::string(upix::model_source_id(upix::default_model_source()));
    loadPrefs();
    upix::i18n::set_preference(snap_.language);
    snap_.daemon.label = upix::i18n::tr(upix::i18n::Key::DaemonStopped);
    publishLocked();

    if (!prefs_thread_.joinable()) {
        prefs_thread_ = std::jthread([this](std::stop_token) {
            while (true) {
                std::unique_lock<std::mutex> lk(prefs_mtx_);
                prefs_cv_.wait(lk, [this] { return prefs_stop_ || prefs_dirty_; });
                while (!prefs_stop_ && prefs_dirty_) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= prefs_deadline_) break;
                    prefs_cv_.wait_until(lk, prefs_deadline_);
                }
                if (prefs_dirty_) {
                    prefs_dirty_ = false;
                    auto data = std::move(pending_prefs_);
                    std::string path = std::move(pending_prefs_path_);
                    lk.unlock();
                    if (data) {
                        detail::writePrefsToDisk(*data, path);
                    }
                    lk.lock();
                }
                if (prefs_stop_ && !prefs_dirty_) break;
            }
        });
    }

    const char* fake = std::getenv("UPIX_FAKE");
    if (fake && fake[0] != '\0') {
        fake_mode_ = true;
        applyFixture("empty");
        return;
    }

    refreshModels();
    refreshDaemonStatus();

    const int initPort = snap_.host.port;
    spawnWorker([this, initPort](std::shared_ptr<std::atomic<bool>> alive) {
        try {
            auto id = upix::IdentityKey::load_or_create(upix::default_identity_path());
            auto card = upix::build_connection_card(static_cast<uint16_t>(initPort), id.public_key());
            std::vector<TrustedDeviceItem> trusted;
            {
                std::lock_guard<std::mutex> tlk(trust_file_mtx_);
                trusted = detail::loadTrustedDevicesFromDisk();
            }
            if (!alive->load(std::memory_order_acquire)) return;
            post([this, fp = std::move(card.fingerprint), ips = std::move(card.addresses),
                  trusted = std::move(trusted)]() mutable {
                if (snap_.host.fingerprint.empty()) snap_.host.fingerprint = std::move(fp);
                if (snap_.host.ips.empty()) detail::cowAssign(snap_.host.ips, std::move(ips));
                if (snap_.host.trusted_devices.empty() && !snap_.host.running) {
                    detail::cowAssign(snap_.host.trusted_devices, std::move(trusted));
                }
            });
        } catch (...) {}
    });
}

AppState::~AppState() {
    alive_->store(false, std::memory_order_release);
    shutdown_cancel_->store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (download_cancel_) {
            download_cancel_->store(true, std::memory_order_release);
        }
    }
    job_cancel_.store(true, std::memory_order_release);
    job_thread_.request_stop();
    if (job_thread_.joinable()) job_thread_.join();
    host_worker_.reset();
    std::vector<TrackedWorker> remaining;
    {
        std::lock_guard<std::mutex> lk(workers_mtx_);
        remaining.swap(workers_);
    }
    remaining.clear(); // jthreads join deterministically
    {
        std::lock_guard<std::mutex> lk(prefs_mtx_);
        prefs_stop_ = true;
    }
    prefs_cv_.notify_one();
    if (prefs_thread_.joinable()) prefs_thread_.join();
    setWakeupCallback({});
}

void AppState::setWakeupCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(wakeup_mtx_);
    wakeup_cb_ = std::move(cb);
}

void AppState::notifyWakeup() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(wakeup_mtx_);
        cb = wakeup_cb_;
    }
    if (cb) cb();
}

void AppState::resetJobState(bool preserveOutputs) {
    SharedSlice<std::string> prevOutputs;
    const bool hadOutputs = !snap_.job.outputs.empty();
    const std::uint64_t prevSeq = snap_.job.outputs_seq;
    if (preserveOutputs) {
        prevOutputs = snap_.job.outputs;
    }
    snap_.job = JobState{};
    if (preserveOutputs) {
        snap_.job.outputs = std::move(prevOutputs);
        snap_.job.outputs_seq = prevSeq;
    } else {
        job_outputs_set_.clear();
        snap_.job.outputs_seq = hadOutputs ? ++outputs_seq_ : prevSeq;
    }
}

bool AppState::appendJobOutput(const std::string& path) {
    if (!job_outputs_set_.insert(path).second) {
        return false;
    }
    detail::cowMutate(snap_.job.outputs).push_back(path);
    snap_.job.outputs_seq = ++outputs_seq_;
    return true;
}

void AppState::setJobOutputs(std::vector<std::string> outputs) {
    job_outputs_set_.clear();
    job_outputs_set_.reserve(outputs.size());
    std::vector<std::string> deduped;
    deduped.reserve(outputs.size());
    for (auto& out : outputs) {
        if (job_outputs_set_.insert(out).second) {
            deduped.push_back(std::move(out));
        }
    }
    detail::cowAssign(snap_.job.outputs, std::move(deduped));
    snap_.job.outputs_seq = ++outputs_seq_;
}

void AppState::recomputeInputCountersLocked() {
    std::size_t doneCnt = 0;
    std::size_t failedCnt = 0;
    std::size_t batchCnt = 0;
    for (const auto& it : snap_.inputs) {
        if (it.status_kind == 2 && !it.skipped) ++doneCnt;
        if (it.status_kind == 3) ++failedCnt;
        if (!it.batch_root.empty()) ++batchCnt;
    }
    snap_.done_count = doneCnt;
    snap_.failed_count = failedCnt;
    batch_root_count_ = batchCnt;
    snap_.has_batch_root = (batchCnt > 0);
}

void AppState::resetFailedInputsLocked() {
    for (std::size_t i = 0; i < snap_.inputs.size(); ++i) {
        if (snap_.inputs[i].status_kind == 3) {
            mutateInputItem(i, [](InputItem& inp) {
                inp.status_kind = 0;
                inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
                inp.error_message.clear();
                inp.error_detail.clear();
            });
        }
    }
}

void AppState::publishLocked() {
    updatePresetDirtyLocked();
    published_ = std::make_shared<const Snapshot>(snap_);
    dirty_.store(true, std::memory_order_release);
    notifyWakeup();
}

std::shared_ptr<const Snapshot> AppState::snapshotPtr() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return published_;
}

Snapshot AppState::snapshot() const {
    return *snapshotPtr();
}

std::uint64_t AppState::beginClipboardCopyGeneration() noexcept {
    return clipboard_copy_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

std::uint64_t AppState::clipboardCopyGeneration() const noexcept {
    return clipboard_copy_gen_.load(std::memory_order_acquire);
}

void AppState::post(std::function<void()> fn) {
    if (!alive_->load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        queue_.push_back(std::move(fn));
        dirty_.store(true, std::memory_order_release);
    }
    notifyWakeup();
}

void AppState::reapWorkers() {
    std::vector<TrackedWorker> finished;
    {
        std::lock_guard<std::mutex> lk(workers_mtx_);
        auto it = workers_.begin();
        while (it != workers_.end()) {
            if (it->done->load(std::memory_order_acquire)) {
                finished.push_back(std::move(*it));
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    finished.clear();
}

void AppState::spawnWorker(std::function<void(std::shared_ptr<std::atomic<bool>> alive)> fn) {
    reapWorkers();
    if (!alive_->load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(workers_mtx_);
    TrackedWorker w;
    auto doneFlag = w.done;
    auto aliveFlag = alive_;
    w.thread = std::jthread([aliveFlag, doneFlag, f = std::move(fn)](std::stop_token) {
        try {
            if (aliveFlag->load(std::memory_order_acquire)) {
                f(aliveFlag);
            }
        } catch (...) {}
        doneFlag->store(true, std::memory_order_release);
    });
    workers_.push_back(std::move(w));
}

bool AppState::pollEvents() {
    reapWorkers();
    std::vector<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        local.swap(queue_);
    }
    if (!local.empty()) {
        for (auto& fn : local) {
            fn();
        }
        std::lock_guard<std::mutex> lk(mtx_);
        publishLocked();
    }
    return dirty_.exchange(false, std::memory_order_acq_rel);
}

void AppState::assignNotice(std::string msg, NoticeSeverity severity) {
    snap_.notice = std::move(msg);
    snap_.notice_severity = severity;
    snap_.notice_seq++;
}

void AppState::setNotice(const std::string& msg, NoticeSeverity severity) {
    std::lock_guard<std::mutex> lk(mtx_);
    assignNotice(msg, severity);
    publishLocked();
}

void AppState::clearNotice() {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.notice.clear();
    publishLocked();
}

void AppState::setGpuDeviceProberForTesting(std::function<std::vector<upix::DeviceCapability>()> prober) {
    std::lock_guard<std::mutex> lk(mtx_);
    gpu_device_prober_ = std::move(prober);
}

void AppState::ensureGpuDevicesLoaded() {
    if (gpu_devices_probe_started_.load(std::memory_order_acquire)) {
        return;
    }
    std::function<std::vector<upix::DeviceCapability>()> prober;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fake_mode_ || !snap_.gpu || gpu_devices_probe_started_.load(std::memory_order_relaxed)) {
            return;
        }
        gpu_devices_probe_started_.store(true, std::memory_order_release);
        snap_.gpu_devices_loading = true;
        prober = gpu_device_prober_;
        publishLocked();
    }

    spawnWorker([this, prober = std::move(prober)](std::shared_ptr<std::atomic<bool>> alive) {
        const bool stack_present_before = upix::is_gpu_stack_present();
        auto release_probe_stack_if_needed = [stack_present_before]() {
            if (!stack_present_before && upix::live_engine_count() == 0) {
                upix::deep_idle_release_probe_gpu_stack();
            }
        };
        try {
            std::vector<upix::DeviceCapability> all;
            if (prober) {
                all = prober();
            } else {
                auto engine = upix::create_ncnn_engine();
                all = engine->list_devices();
            }
            release_probe_stack_if_needed();

            std::vector<upix::DeviceCapability> gpus;
            for (auto& d : all) {
                if (d.type == upix::DeviceType::GPU_VULKAN) {
                    gpus.push_back(std::move(d));
                }
            }
            if (!alive->load(std::memory_order_acquire)) return;
            post([this, gpus = std::move(gpus)]() mutable {
                snap_.gpu_devices_loading = false;
                snap_.gpu_devices_probed = true;
                detail::cowAssign(snap_.gpu_devices, std::move(gpus));
                if (snap_.gpu_id >= 0) {
                    const bool found = std::any_of(
                        snap_.gpu_devices.begin(), snap_.gpu_devices.end(),
                        [id = snap_.gpu_id](const upix::DeviceCapability& d) { return d.device_index == id; });
                    if (!found) {
                        snap_.gpu_id = -1;
                        scheduleSavePrefs();
                    }
                }
                if (!snap_.gpu_ids.empty()) {
                    std::vector<int> validIds;
                    validIds.reserve(snap_.gpu_ids.size());
                    for (int id : snap_.gpu_ids) {
                        const bool found = std::any_of(
                            snap_.gpu_devices.begin(), snap_.gpu_devices.end(),
                            [id](const upix::DeviceCapability& d) { return d.device_index == id; });
                        if (found) validIds.push_back(id);
                    }
                    if (validIds.size() != snap_.gpu_ids.size()) {
                        detail::cowAssign(snap_.gpu_ids, std::move(validIds));
                        scheduleSavePrefs();
                    }
                }
            });
        } catch (...) {
            release_probe_stack_if_needed();
            if (alive->load(std::memory_order_acquire)) {
                post([this]() {
                    snap_.gpu_devices_loading = false;
                    snap_.gpu_devices_probed = true;
                });
            }
        }
    });
}

std::string AppState::buildDiagnosticReport() const {
    const auto cur = snapshotPtr();
    DiagnosticInfo info;
    info.version = cur->version;
    info.gpu = cur->gpu;
    info.gpu_id = cur->gpu_id;
    info.auto_multi_gpu = cur->auto_multi_gpu;
    info.gpu_ids = cur->gpu_ids.vec();
    info.gpu_devices_probed = cur->gpu_devices_probed;
    info.bit_depth = cur->bit_depth;
    info.gpu_devices.reserve(cur->gpu_devices.size());
    for (const auto& d : cur->gpu_devices) {
        info.gpu_devices.push_back({d.device_index, d.name, d.memory_mb});
    }
    info.tile_size = cur->tile_size;
    info.models_dir = cur->models_dir;
    info.logs_dir = cur->logs_dir;
    return formatDiagnosticReport(info, upix::Logger::instance().recent_lines());
}

void AppState::applyFixture(const std::string& state) {
    std::lock_guard<std::mutex> lk(mtx_);
    fake_mode_ = true;
    const std::string keepLang = snap_.language;
    snap_ = Snapshot{};
    job_outputs_set_.clear();
    batch_root_count_ = 0;
    snap_.job.outputs_seq = ++outputs_seq_;
    snap_.language = keepLang;
#ifdef UPIX_VERSION
    snap_.version = UPIX_VERSION;
#endif
    snap_.models_dir = "/home/xihale/.local/share/upix/models";
    snap_.logs_dir = "/home/xihale/.config/upix/logs";
    detail::cowAssign(snap_.presets, detail::builtinWorkflowPresets());
    snap_.active_preset_id = "builtin:anime-2x-webp";
    snap_.model = "AnimeSharp-x4";
    detail::cowAssign(snap_.installed,
                      {
                          {"Real-ESRGANv3-anime-x2", "anime-x2", 2, "1.8 MB", "动漫", false, false},
                          {"Real-ESRGANv3-anime-x4", "anime-x4", 4, "31.4 MB", "动漫", true, false},
                          {"Real-ESRGANv3-general-x4", "general-x4", 4, "32.0 MB", "综合", false, false},
                          {"AnimeSharp-x4", "AnimeSharp-x4", 4, "31.2 MB", "动漫", true, false},
                          {"Real-CUGAN-denoise-x2", "Real-CUGAN-denoise-x2", 2, "2.4 MB", "动漫", false, false},
                          {"Remacri-x4", "Remacri-x4", 4, "31.1 MB", "照片", false, false},
                      });
    detail::cowAssign(snap_.remote,
                      {
                          {"Real-CUGAN-pro-conservative-x2", "conservative-x2", 2, "2.4 MB", "动漫", false, true},
                          {"Real-CUGAN-pro-denoise-x3", "denoise-x3", 3, "4.1 MB", "动漫", false, true},
                          {"BSRGAN-x4", "BSRGAN-x4", 4, "32.0 MB", "修复", false, true},
                          {"DeJPG-RealPLKSR-x1", "DeJPG-RealPLKSR-x1", 1, "13.0 MB", "修复", false, true},
                          {"UltraSharp-x4", "UltraSharp-x4", 4, "31.2 MB", "照片", true, true},
                      });
    rebuildModelGroups();
    snap_.daemon = {true, false, 4321, 300, upix::i18n::tr(upix::i18n::Key::DaemonReady), -1};
    snap_.host.fingerprint = "EC61F2B66D4C25C4";
    detail::cowAssign(snap_.host.ips, {"192.168.0.126", "10.210.210.2"});
    snap_.host.port = 9527;
    detail::cowAssign(snap_.host.trusted_devices, {
                                                      {"Pixel 9 Pro", "EC61 · F2B6 · 6D4C · 25C4", true},
                                                      {"Xiaomi 14 Ultra", "89A4 · C012 · 77D1 · 11F0", false},
                                                  });

    if (state == "default" || state == "picked") {
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "scene.png",
                                                   "scene.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "portrait_02.jpg",
                                                   "portrait_02.jpg",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   1280,
                                                   720,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {3,
                                                   "wallpaper_03.webp",
                                                   "wallpaper_03.webp",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   1920,
                                                   1080,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
    } else if (state == "running") {
        snap_.format = "avif";
        snap_.quality = 88;
        snap_.custom_out_dir = "~/Pictures/Exports";
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "shot_01.png",
                                                   "shot_01.png",
                                                   "",
                                                   "shot_01_out.avif",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.8s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "shot_02.png",
                                                   "shot_02.png",
                                                   "",
                                                   "shot_02_out.avif",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.9s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {3,
                                                   "shot_03.png",
                                                   "shot_03.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "75% · 18/24",
                                                   1,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {4,
                                                   "shot_04.png",
                                                   "shot_04.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "640×427",
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {5,
                                                   "shot_05.png",
                                                   "shot_05.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "640×427",
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
        snap_.active_input = 2;
        snap_.job.phase = JobPhase::Running;
        snap_.job.index = 3;
        snap_.job.total = 5;
        snap_.job.percent = 75;
        snap_.job.tiles_done = 18;
        snap_.job.tiles_total = 24;
        snap_.job.eta_sec = 2;
        snap_.job.current_file = "shot_03.png";
    } else if (state == "done") {
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "__fixture_before__",
                                                   "scene.png",
                                                   "",
                                                   "__fixture_after__",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.84s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
        snap_.job.phase = JobPhase::Done;
        snap_.job.index = 1;
        snap_.job.total = 1;
        snap_.job.percent = 100;
        snap_.job.elapsed_sec = 0.84;
        snap_.job.in_w = 640;
        snap_.job.in_h = 427;
        snap_.job.out_w = 2560;
        snap_.job.out_h = 1708;
        snap_.job.out_size_str = "14.2 MB";
        setJobOutputs({"__fixture_after__"});
    } else if (state == "animated" || state == "animated-warn") {
        snap_.format = "png";
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "__fixture_before__",
                                                   "dance_loop.gif",
                                                   "",
                                                   "__fixture_after__",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   true,
                                                   24,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "sticker_anim.webp",
                                                   "sticker_anim.webp",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   512,
                                                   512,
                                                   true,
                                                   16,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {3,
                                                   "scene.png",
                                                   "scene.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   1280,
                                                   720,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
        snap_.active_input = 0;
    } else if (state == "animated-fallback") {
        snap_.format = "png";
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "__fixture_before__",
                                                   "dance_loop.gif",
                                                   "",
                                                   "__fixture_after__",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   true,
                                                   24,
                                                   true,
                                                   1,
                                                   "4× · 1.2s (1st frame)",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "sticker_anim.webp",
                                                   "sticker_anim.webp",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   512,
                                                   512,
                                                   true,
                                                   16,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
        snap_.active_input = 0;
        snap_.job.phase = JobPhase::Done;
        snap_.job.index = 1;
        snap_.job.total = 1;
        snap_.job.percent = 100;
        snap_.job.elapsed_sec = 1.2;
        snap_.job.in_w = 640;
        snap_.job.in_h = 427;
        snap_.job.out_w = 2560;
        snap_.job.out_h = 1708;
        setJobOutputs({"__fixture_after__"});
    } else if (state == "partial-failure" || state == "partial_failure") {
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "__fixture_before__",
                                                   "shot_01.png",
                                                   "",
                                                   "__fixture_after__",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.8s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "shot_02.png",
                                                   "shot_02.png",
                                                   "",
                                                   "shot_02_out.png",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.9s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {3,
                                                   "shot_03.png",
                                                   "shot_03.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusFailed),
                                                   3,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::JobErrInferFailed),
                                                   "Unsupported or corrupted image data"},
                                                  {4,
                                                   "shot_04.png",
                                                   "shot_04.png",
                                                   "",
                                                   "shot_04_out.png",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.7s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {5,
                                                   "shot_05.png",
                                                   "shot_05.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusFailed),
                                                   3,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::JobErrInferFailed),
                                                   "No space left on device while saving output"},
                                              });
        snap_.active_input = 2;
        snap_.job.phase = JobPhase::PartialFailure;
        snap_.job.index = 5;
        snap_.job.total = 5;
        snap_.job.percent = 100;
        snap_.job.elapsed_sec = 2.4;
        snap_.job.in_w = 640;
        snap_.job.in_h = 427;
        snap_.job.out_w = 2560;
        snap_.job.out_h = 1708;
        setJobOutputs({"__fixture_after__", "shot_02_out.png", "shot_04_out.png"});
        snap_.job.message = upix::i18n::fmt(upix::i18n::Key::JobPartialFailureSummaryFmt, 3, 2);
        snap_.job.diag_detail = "No space left on device while saving output";
    } else if (state == "error") {
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "shot_01.png",
                                                   "shot_01.png",
                                                   "",
                                                   "shot_01_out.png",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.8s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {2,
                                                   "shot_02.png",
                                                   "shot_02.png",
                                                   "",
                                                   "shot_02_out.png",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "4× · 0.9s",
                                                   2,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {3,
                                                   "shot_03.png",
                                                   "shot_03.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::FixtureErrOutOfVram),
                                                   3,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::FixtureErrVramAlloc),
                                                   "VK_ERROR_OUT_OF_DEVICE_MEMORY · tile 512px"},
                                                  {4,
                                                   "shot_04.png",
                                                   "shot_04.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "640×427",
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                                  {5,
                                                   "shot_05.png",
                                                   "shot_05.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   "640×427",
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
        snap_.active_input = 2;
        snap_.job.phase = JobPhase::Error;
        snap_.job.index = 3;
        snap_.job.total = 5;
        snap_.job.message = upix::i18n::tr(upix::i18n::Key::FixtureErrVramAlloc);
        snap_.job.diag_detail = "VK_ERROR_OUT_OF_DEVICE_MEMORY · tile 512px";
    } else if (state == "error-missing-model" || state == "error_missing_model") {
        snap_.model = "BSRGAN-x4";
        const std::string missMsg = upix::i18n::fmt(upix::i18n::Key::JobErrMissingModelFmt, std::string_view("BSRGAN-x4"));
        const std::string missDetail = upix::i18n::tr(upix::i18n::Key::FixtureMissingModelHint);
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "shot_01.png",
                                                   "shot_01.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusMissingModel),
                                                   3,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   missMsg,
                                                   missDetail},
                                              });
        snap_.job.phase = JobPhase::Error;
        snap_.job.index = 1;
        snap_.job.total = 1;
        snap_.job.missing_model = "BSRGAN-x4";
        snap_.job.message = missMsg;
        snap_.job.diag_detail = missDetail;
    } else if (state == "models") {
        snap_.downloading = "BSRGAN-x4";
        snap_.download_pct = 60;
        snap_.models_status = upix::i18n::fmt(upix::i18n::Key::ModelsDownloadPctFmt, std::string_view("BSRGAN-x4"), 60);
    } else if (state == "models-error" || state == "models_error") {
        detail::cowClear(snap_.installed);
        detail::cowClear(snap_.remote);
        snap_.model_source = "hf-mirror";
        snap_.remote_error = "Connection timed out while contacting HF-Mirror";
        rebuildModelGroups();
        assignNotice(upix::i18n::tr(upix::i18n::Key::NoticeClipboardEmpty), NoticeSeverity::Warning);
    } else if (state == "models-error-banner" || state == "models_error_banner") {
        detail::cowClear(snap_.remote);
        snap_.model_source = "hf-mirror";
        snap_.remote_error = "Connection timed out while contacting HF-Mirror";
        rebuildModelGroups();
        assignNotice(upix::i18n::fmt(upix::i18n::Key::HostStartFailedFmt, std::string_view("Address already in use")),
                     NoticeSeverity::Error);
    } else if (state == "picker") {
        detail::cowAssignInputs(snap_.inputs, {
                                                  {1,
                                                   "scene.png",
                                                   "scene.png",
                                                   "",
                                                   "",
                                                   false,
                                                   1,
                                                   640,
                                                   427,
                                                   false,
                                                   0,
                                                   false,
                                                   0,
                                                   upix::i18n::tr(upix::i18n::Key::StatusPending),
                                                   0,
                                                   false,
                                                   upix::SkipReason::AlreadySuperResolved,
                                                   "",
                                                   0,
                                                   "",
                                                   ""},
                                              });
    } else if (state == "host" || state == "pairing") {
        snap_.host.running = true;
        snap_.host.qr_payload =
            "{\"v\":2,\"ip\":\"192.168.0.126\",\"port\":9527,\"fp\":\"EC61F2B66D4C25C4\","
            "\"pk\":\"dGVzdCBwdWJsaWMga2V5IDMyIGJ5dGVzISE=\"}";
        snap_.host.task_percent = 78;
        detail::cowAssign(
            snap_.host.logs,
            {
                std::string("12:28:04|HOST|") +
                    upix::i18n::fmt(upix::i18n::Key::HostLogListeningFmt, std::string_view("192.168.0.126:9527")) + "|",
                std::string("12:28:11|CODEC|") + upix::i18n::tr(upix::i18n::Key::FixtureHostLogCodecSummary) + "|" +
                    upix::i18n::tr(upix::i18n::Key::FixtureHostLogCodecDetail),
                std::string("12:28:19|TASK|") + upix::i18n::tr(upix::i18n::Key::FixtureHostLogTaskSummary) + "|" +
                    upix::i18n::tr(upix::i18n::Key::FixtureHostLogTaskDetail),
            });
        if (state == "pairing") {
            snap_.host.pending_device = "Pixel 9 Pro";
            snap_.host.pending_fp = "EC61F2B66D4C25C4";
        }
    } else if (state == "host-idle" || state == "host_idle") {
        snap_.host.running = false;
        detail::cowClear(snap_.host.trusted_devices);
        detail::cowClear(snap_.host.logs);
    } else if (state == "settings") {
        // Base populated state is ideal for settings
    }
    input_paths_.clear();
    input_paths_.reserve(snap_.inputs.size());
    for (const auto& it : snap_.inputs) {
        input_paths_.insert(it.path);
    }
    recomputeInputCountersLocked();
    snap_.models_seq++;
    snap_.host.logs_seq++;
    publishLocked();
}

} // namespace upix::gui
