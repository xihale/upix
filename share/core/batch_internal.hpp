#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/batch.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "utils/image.hpp"
#include "utils/streaming_encoder.hpp"

namespace upix::detail {

struct PreparedTask {
    std::string in_path;
    std::string out_path;
    std::string template_stem;
    int width = 0;
    int height = 0;
    int channels = 0;
    size_t pixel_bytes = 0;  // decoded frame bytes, for queue byte caps
    Image input_image;
    // Multi-frame animation payload (populated only for animated GIF/WebP;
    // static images leave these empty and stay on the zero-copy single-frame path).
    bool is_animated = false;
    std::string animated_input_format{};
    std::vector<uint8_t> animated_raw_bytes{};
    // Index into the caller's task list: lets run_gpu_pipeline's save stage
    // report per-task outcomes (for the device-loss retry) without another
    // path lookup.
    size_t task_index = 0;
};

// Tri-state outcome: a marker skip is neither a success nor a
// failure, so plain optional<PreparedTask> cannot represent it.
enum class PrepareStatus { Ok, Skipped, Failed };

struct PrepareOutcome {
    PrepareStatus status = PrepareStatus::Failed;
    std::optional<PreparedTask> task;
};

struct ProcessedTask {
    std::string in_path;
    std::string out_path;
    int out_width = 0;
    int out_height = 0;
    int channels = 0;
    int scale = 0;           // engine scale factor, for the SR marker
    bool needs_resize = false;
    size_t pixel_bytes = 0;  // encoded-ready frame bytes, for queue byte caps;
                             // 0 when streamed (no whole-frame buffer is held,
                             // so the processed-queue byte cap sees it as free)
    Image output_image;
    ImageMetadata metadata;
    size_t task_index = 0;   // see PreparedTask::task_index

    // Streaming save state (PNG/JPEG, non-alpha-bypass): when set, the bands
    // were already encoded into a staged file next to final_out_path during
    // inference, and save_processed_task degenerates to finish() + on_saved.
    // The destructor deletes the staged file, so a task that never reaches
    // save (inference failure / cancellation) cleans up after itself.
    std::unique_ptr<StreamingImageEncoder> stream_encoder;
    std::string final_out_path;  // resolved output path, valid when stream_encoder

    // Pre-encoded output payload (used by animated GIF/WebP incremental encode
    // so save_processed_task only needs to atomically publish the bytes).
    bool has_pre_encoded = false;
    std::vector<uint8_t> pre_encoded_bytes{};
    bool wrote_static_fallback = false;
    int frame_count = 1;
};

enum class TaskResult { Success, Failure, Skipped };

// Per-task outcome of one run_gpu_pipeline round, index-aligned with the
// round's task list; the device-loss retry layer (batch_gpu.cpp) merges
// rounds from these. Saved is only set by the save stage — a task is never
// double-counted across rounds.
enum class GpuTaskStatus { Saved, FailedRetryable, FailedStalled, FailedPermanent };

// Why infer_prepared_task failed, from the TileProcessorError's structured
// markers (core/gpu_retry.hpp). retryable = device-lost aftermath, worth a
// stack rebuild; stalled = the submit watchdog fired, engines must be LEAKED
// and the failure is final.
struct InferenceFailure {
    bool retryable = false;
    bool stalled = false;
    std::string message;
};

struct BatchInferItemResult {
    size_t task_index = 0;
    std::optional<ProcessedTask> processed;
    InferenceFailure failure;
};

struct U8QueueTaskEstimate {
    size_t tiles = 0;
    size_t resident_bytes = 0;
    size_t working_set_bytes = 0;
};

struct BatchRunner {
    const ProcessingConfig& config;
    const BatchCallbacks& callbacks;
    const std::atomic<bool>& cancel;
    std::stop_token stop_token{};
    const std::string& model_name_used;
    size_t model_total_size = 0;
    int model_input_channels = 3;
    int model_scale_factor = 1;
    bool force = false;
    bool overwrite_original = false;
    bool backup_original = true;
    OverwritePolicy overwrite_policy = OverwritePolicy::Overwrite;
    std::chrono::steady_clock::time_point batch_start_time{};
    std::atomic<size_t> skip_count{0};
    std::atomic<size_t> skip_output_exists_count{0};
    std::atomic<size_t> skip_sr_marker_count{0};
    mutable std::mutex out_path_mtx{};
    mutable std::unordered_set<std::string> claimed_out_paths{};

    auto claim_unique_output_path(const std::filesystem::path& path) const
        -> std::filesystem::path;

    auto is_cancelled() const -> bool {
        return cancel.load(std::memory_order_acquire) || stop_token.stop_requested();
    }

    auto prepare_task(const std::string& in_path,
                      const std::string& out_path) -> PrepareOutcome;

    auto can_coalesce_u8_queue_task(const PreparedTask& prepared,
                                    const Engine& eng) const -> bool;

    auto estimate_u8_queue_task_tiles_and_vram(const PreparedTask& prepared, const Engine& eng,
                                               std::optional<int> tile_size_override = std::nullopt) const
        -> U8QueueTaskEstimate;

    auto
    infer_prepared_task(PreparedTask&& prepared, Engine& eng, InferenceFailure* failure = nullptr,
                        std::optional<int> tile_size_override = std::nullopt) const -> std::optional<ProcessedTask>;

    auto infer_prepared_batch(std::vector<PreparedTask>&& batch, Engine& eng,
                              std::optional<int> tile_size_override = std::nullopt) const
        -> std::vector<BatchInferItemResult>;

    auto save_processed_task(ProcessedTask&& processed,
                             size_t resize_max_threads = 0) const -> bool;

    auto process_one(const std::string& in_path,
                     const std::string& out_path,
                     Engine& eng,
                     size_t resize_max_threads = 0) -> TaskResult;
};

auto sniff_image_dimensions(const std::filesystem::path& path)
    -> std::pair<uint32_t, uint32_t>;

// Largest-first (LPT) task ordering: queries fs::file_size once per task
// (mapping errors to 0) and sorts by (size, in_path) descending.
void sort_tasks_largest_first(
    std::vector<std::pair<std::string, std::string>>& tasks);

inline constexpr size_t kMaxProbeTasks = 32;
inline constexpr size_t kMaxProbeAttempts = 64;

struct GpuVramProbeConfig {
    size_t budget_mb = 0;
    size_t worker_overhead_mb = 0;
    int scale = 1;
    int est_tile_size = 256;
    int est_overlap = 16;
    bool banded_queue = true;
};

struct GpuVramProbeResult {
    size_t fit = 1;
    size_t ceiling_mb = 0;
    size_t peak_mb = 0;
    size_t fit_peak_mb = 0;
    std::array<size_t, 4> peak_by_workers{};
    size_t largest_task_mb = 0;
    size_t probed_count = 0;
    size_t valid_probes = 0;
};

using DimensionSniffer =
    std::function<std::pair<uint32_t, uint32_t>(const std::filesystem::path&)>;

// Bounded GPU VRAM admission probe over tasks (assumed sorted largest-first).
// Collects at most kMaxProbeTasks valid probes while inspecting at most
// kMaxProbeAttempts leading entries, then sizes the 1..4 worker pool against
// 70% of budget_mb using the top 4 task footprints.
auto probe_gpu_vram_admission(
    std::span<const std::pair<std::string, std::string>> tasks,
    const GpuVramProbeConfig& cfg,
    const DimensionSniffer& sniffer = sniff_image_dimensions)
    -> GpuVramProbeResult;

// Per-GPU VRAM admission input and planned worker allocation.
struct GpuDeviceBudgetInput {
    int gpu_id = -1;
    size_t budget_mb = 0;
    bool banded_queue = true;
    int est_tile_size = 0;
    size_t worker_overhead_mb = 0;
};

struct GpuDeviceWorkerPlan {
    int gpu_id = -1;
    size_t budget_mb = 0;
    size_t workers = 1;
    size_t worker_overhead_mb = 0;
    GpuVramProbeResult probe{};
    bool capped_by_vram = false;
    bool capped_by_max_workers = false;
};

// Plan independent worker counts for each selected GPU from its own VRAM budget
// and clamp total workers across all GPUs to tasks.size().
auto plan_multi_gpu_workers(
    std::span<const GpuDeviceBudgetInput> devices,
    std::span<const std::pair<std::string, std::string>> tasks,
    size_t worker_overhead_mb,
    size_t param_bytes,
    int scale,
    int est_tile_size,
    int est_overlap,
    int requested_jobs,
    bool jobs_explicit,
    const DimensionSniffer& sniffer = sniff_image_dimensions)
    -> std::vector<GpuDeviceWorkerPlan>;

// Recovery plan after a pipeline round reports transient Vulkan failures.
struct MultiGpuRecoveryPlan {
    std::vector<int> healthy_gpu_ids;
    std::vector<int> failed_gpu_ids;
    std::vector<int> rebuild_gpu_ids;
    bool use_single_engine_fallback = false;
};

// Partition active GPUs into failed vs healthy devices. When healthy devices
// remain, isolate the failed GPU(s) and rebuild 1 engine per healthy GPU; when
// only one GPU was active or every GPU failed, preserve single-engine fallback.
auto plan_multi_gpu_recovery(
    std::span<const int> active_gpu_ids,
    std::span<const int> failed_gpu_ids) -> MultiGpuRecoveryPlan;

inline constexpr size_t kHeavyModelParamBytes = size_t{64} * 1024;
inline constexpr int kMultiWorkerTightTileCap = 128;

struct GpuAutoWorkerConfig {
    size_t fit = 1;
    size_t budget_mb = 0;
    size_t worker_overhead_mb = 0;
    size_t param_bytes = 0;
    bool banded_queue = true;
};

// Pure auto-worker selection rule for GPU batch execution when `-j` is omitted.
// Keeps heavy models (>= 64 KiB .param) and high per-worker overhead setups
// (>= 25% of VRAM budget) on 1 worker; otherwise allows up to 2 banded-queue
// workers when VRAM admission (`fit`) permits.
auto select_gpu_auto_workers(const GpuAutoWorkerConfig& cfg) -> size_t;

struct GpuMultiWorkerTileConfig {
    int recommended_tile_size = kDefaultTileSize;
    int min_tile_size = kDefaultMinTileSize;
    int max_tile_size = kDefaultMaxTileSize;
    size_t worker_count = 1;
    bool banded_queue = true;
    size_t budget_mb = 0;
    size_t ceiling_mb = 0;
    size_t projected_peak_mb = 0;
};

// Pure multi-worker tile-sizing rule for GPU batch execution. Keeps the
// recommended tile size when `worker_count >= 2` has confirmed VRAM headroom
// under the 70% ceiling; steps down to kMultiWorkerTightTileCap (clamped to
// [min_tile_size, max_tile_size]) when budget_mb == 0 or projected peak exceeds
// ceiling_mb.
auto select_gpu_multi_worker_tile_size(const GpuMultiWorkerTileConfig& cfg) -> int;

// Per-worker pool sizing and codec thread budgets for run_gpu_pipeline.
struct GpuPipelineThreadBudgets {
    size_t prepare_workers = 2;
    size_t save_workers = 2;
    int prepare_codec_threads = 1;
    int save_codec_threads = 1;
};

// Pure deterministic sizing and CPU thread partitioning for run_gpu_pipeline:
// reserves `engine_workers` threads of headroom for GPU engine threads and
// divides the remaining host threads across prepare and save workers with a
// floor of 1 thread per worker.
auto plan_gpu_pipeline_thread_budgets(unsigned int hw_threads,
                                      size_t engine_workers) noexcept
    -> GpuPipelineThreadBudgets;

// Per-worker resize and codec thread budgets for multi-worker CPU batch runs.
struct CpuBatchThreadBudgets {
    size_t resize_threads_per_worker = 1;
    int codec_threads_per_worker = 1;
};

// Pure deterministic CPU thread partitioning for multi-worker run_batch():
// divides `hw_threads` across `worker_count` with a floor of 1 thread per
// worker so resize and AVIF/WebP codec stages do not oversubscribe the host.
auto plan_cpu_batch_thread_budgets(unsigned int hw_threads, size_t worker_count) noexcept -> CpuBatchThreadBudgets;

// Multi-worker CPU batch loop: spawns `worker_count` jthreads, binds
// ScopedCodecThreadBudget on each worker thread, and processes `tasks` via
// `runner.process_one()` using engines supplied by acquire/release callbacks.
auto run_cpu_batch_workers(BatchRunner& runner, std::span<const std::pair<std::string, std::string>> tasks,
                           size_t worker_count, const std::function<Engine*()>& acquire_engine,
                           const std::function<void(Engine*)>& release_engine,
                           unsigned int hw_threads = std::thread::hardware_concurrency()) -> size_t;

// Unified prepare/SR/save bounded-queue pipeline used by both single-engine
// (1 engine) and multi-engine (N engines) GPU batch execution. Returns the
// number of tasks successfully saved. When `outcomes` is given it is resized
// to tasks.size() and reports each task's fate (the retry layer decides from
// it; stages that cannot report — prepare skip/failure, save failure,
// cancellation — stay FailedPermanent). When `outcome_engine_indices` is given,
// it records the 0-based index into `engines` for each failed inference (-1
// otherwise) so multi-GPU recovery can identify which device failed.
auto run_gpu_pipeline(BatchRunner& runner, std::span<const std::pair<std::string, std::string>> tasks,
                      std::span<Engine* const> engines, std::vector<GpuTaskStatus>* outcomes = nullptr,
                      std::vector<std::string>* outcome_errors = nullptr,
                      std::vector<int>* outcome_engine_indices = nullptr,
                      std::span<const int> engine_tile_sizes = {}) -> size_t;

// Multi-engine GPU branch: initializes primary engine #0, runs VRAM admission
// control, initializes remaining workers, applies optional tile-size
// recommendation, and executes run_gpu_pipeline. Returns a typed setup error
// if target GPU resolution or primary engine #0 initialization fails.
auto run_gpu_multi_engine_batch(
    BatchRunner& runner,
    ProcessingConfig& config,
    const BatchRequest& request,
    std::span<const std::pair<std::string, std::string>> tasks,
    const std::string& param_path,
    const std::string& bin_path,
    int fallback_scale_factor = 0) -> std::expected<size_t, BatchSetupError>;

}  // namespace upix::detail
