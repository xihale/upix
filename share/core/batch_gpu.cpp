#include "core/batch_internal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/engine.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/gpu_retry.hpp"
#include "utils/codec_threads.hpp"
#include "utils/logger.hpp"

namespace upix::detail {

auto plan_gpu_pipeline_thread_budgets(unsigned int hw_threads,
                                      size_t engine_workers) noexcept
    -> GpuPipelineThreadBudgets {
    GpuPipelineThreadBudgets plan;
    if (hw_threads > 0) {
        plan.save_workers = std::clamp(static_cast<size_t>(hw_threads / 8),
                                       static_cast<size_t>(2), static_cast<size_t>(4));
        plan.prepare_workers = std::clamp(static_cast<size_t>(hw_threads / 4),
                                          static_cast<size_t>(2), static_cast<size_t>(6));
    }

    const size_t total_hw = static_cast<size_t>(hw_threads);
    const size_t available =
        total_hw > engine_workers ? (total_hw - engine_workers) : size_t{0};
    const size_t total_workers = plan.prepare_workers + plan.save_workers;
    const size_t prepare_share =
        total_workers > 0 ? std::max(size_t{1}, available / total_workers) : size_t{1};
    const size_t used_by_prepare = plan.prepare_workers * prepare_share;
    const size_t remaining_for_save =
        available > used_by_prepare ? (available - used_by_prepare) : size_t{0};
    const size_t save_share = plan.save_workers > 0
        ? std::max(size_t{1}, remaining_for_save / plan.save_workers)
        : size_t{1};

    plan.prepare_codec_threads = static_cast<int>(prepare_share);
    plan.save_codec_threads = static_cast<int>(save_share);
    return plan;
}

auto run_gpu_pipeline(BatchRunner& runner, std::span<const std::pair<std::string, std::string>> tasks,
                      std::span<Engine* const> engines, std::vector<GpuTaskStatus>* outcomes,
                      std::vector<std::string>* outcome_errors, std::vector<int>* outcome_engine_indices,
                      std::span<const int> engine_tile_sizes) -> size_t {
    if (engines.empty()) {
        if (outcomes != nullptr) {
            outcomes->assign(tasks.size(), GpuTaskStatus::FailedPermanent);
        }
        if (outcome_errors != nullptr) {
            outcome_errors->assign(tasks.size(), {});
        }
        if (outcome_engine_indices != nullptr) {
            outcome_engine_indices->assign(tasks.size(), -1);
        }
        return 0;
    }
    // Every task starts final-failed; the save stage is the only place that
    // flips Saved, and the engine threads may upgrade a failure to the
    // retryable/stall kinds. One writer per task index (a task is prepared,
    // inferred and saved exactly once per round).
    if (outcomes != nullptr) {
        outcomes->assign(tasks.size(), GpuTaskStatus::FailedPermanent);
    }
    if (outcome_errors != nullptr) {
        outcome_errors->assign(tasks.size(), {});
    }
    if (outcome_engine_indices != nullptr) {
        outcome_engine_indices->assign(tasks.size(), -1);
    }

    // Pipelined stage structure: decode and encode run on their own thread
    // pools so they no longer stall an engine's GPU between images. Prepare
    // workers read+decode into the prepared queue, each engine thread only
    // runs SR, and save workers encode+write. Partition host CPU threads
    // across prepare and save workers (reserving headroom for GPU engine
    // threads) so multi-threaded codecs (AVIF/WebP) do not oversubscribe.
    const GpuPipelineThreadBudgets thread_budgets =
        plan_gpu_pipeline_thread_budgets(std::thread::hardware_concurrency(),
                                         engines.size());
    const size_t kSaveWorkers = thread_budgets.save_workers;
    const size_t kPrepareWorkers = thread_budgets.prepare_workers;
    const size_t prepared_queue_limit = std::max(static_cast<size_t>(4), kPrepareWorkers * 2);
    const size_t processed_queue_limit = std::max(static_cast<size_t>(2), kSaveWorkers * 2);
    // Byte caps on top of the count limits: a directory of huge
    // images makes each queued frame worth hundreds of MB, so a
    // count-only bound can pin several GB of decoded inputs /
    // full outputs ahead of the GPU and the encoders. A queue
    // always accepts its first item, so one oversized image that
    // alone exceeds the cap still flows.
    constexpr size_t kPreparedQueueByteCap = 768u << 20;
    constexpr size_t kProcessedQueueByteCap = 1024u << 20;
    size_t prepared_queue_bytes = 0;
    size_t processed_queue_bytes = 0;
    std::deque<PreparedTask> prepared_queue;
    std::deque<ProcessedTask> processed_queue;
    std::mutex prepared_mutex;
    std::mutex processed_mutex;
    std::condition_variable_any prepared_cv;
    std::condition_variable_any processed_cv;
    constexpr auto kCancelPoll = std::chrono::milliseconds(50);
    const bool use_stop_token = runner.stop_token.stop_possible();
    auto wait_cancelable = [&](std::condition_variable_any& cv,
                               std::unique_lock<std::mutex>& lock,
                               auto&& pred) {
        if (use_stop_token) {
            cv.wait(lock, runner.stop_token, [&]() {
                return pred() || runner.is_cancelled();
            });
        } else {
            while (!pred() && !runner.is_cancelled()) {
                cv.wait_for(lock, kCancelPoll);
            }
        }
    };
    bool prepare_done = false;
    bool process_done = false;
    std::atomic<size_t> save_success_count{0};
    std::atomic<size_t> active_preparers{kPrepareWorkers};
    std::atomic<size_t> active_engines{engines.size()};

    std::atomic<size_t> next_prepare{0};
    std::vector<std::jthread> prepare_threads;
    prepare_threads.reserve(kPrepareWorkers);
    for (size_t i = 0; i < kPrepareWorkers; ++i) {
        prepare_threads.emplace_back([&]() {
            const ScopedCodecThreadBudget codec_budget(
                thread_budgets.prepare_codec_threads);
            while (true) {
                if (runner.is_cancelled()) {
                    break;
                }
                size_t idx = next_prepare.fetch_add(1);
                if (idx >= tasks.size()) {
                    break;
                }
                const auto& task = tasks[idx];
                auto prepared = runner.prepare_task(task.first, task.second);
                if (prepared.status != PrepareStatus::Ok) {
                    // Skip (already logged + counted) or load
                    // failure (error logged) — never enqueued, and
                    // neither is retryable (nothing GPU-related went
                    // wrong), so the outcome stays FailedPermanent.
                    continue;
                }
                prepared.task->task_index = idx;
                const size_t task_bytes = prepared.task.value().pixel_bytes;
                std::unique_lock<std::mutex> lock(prepared_mutex);
                wait_cancelable(prepared_cv, lock, [&]() {
                    return prepared_queue.size() < prepared_queue_limit &&
                           (prepared_queue_bytes == 0 ||
                            prepared_queue_bytes + task_bytes <= kPreparedQueueByteCap);
                });
                if (runner.is_cancelled()) {
                    break;
                }
                prepared_queue_bytes += task_bytes;
                prepared_queue.emplace_back(std::move(prepared.task.value()));
                lock.unlock();
                prepared_cv.notify_one();
            }
            if (active_preparers.fetch_sub(1) == 1) {
                std::lock_guard<std::mutex> lock(prepared_mutex);
                prepare_done = true;
                prepared_cv.notify_all();
            }
        });
    }

    std::vector<std::jthread> engine_threads;
    engine_threads.reserve(engines.size());
    for (size_t eng_idx = 0; eng_idx < engines.size(); ++eng_idx) {
        Engine* engine_ptr = engines[eng_idx];
        const std::optional<int> engine_tile_size =
            (eng_idx < engine_tile_sizes.size() && engine_tile_sizes[eng_idx] > 0)
                ? std::optional<int>(engine_tile_sizes[eng_idx])
                : std::nullopt;
        engine_threads.emplace_back([&, engine_ptr, eng_idx, engine_tile_size]() {
            Engine& eng = *engine_ptr;
            const bool can_coalesce_engine = eng.supports_gpu_tile_pipeline_u8_queue();
            constexpr size_t kMaxCoalescedTasks = 16;
            constexpr size_t kMaxCoalescedTiles = 16;

            auto record_failure = [&](size_t task_index, InferenceFailure&& failure) {
                if (outcomes != nullptr) {
                    (*outcomes)[task_index] = failure.stalled
                        ? GpuTaskStatus::FailedStalled
                        : failure.retryable ? GpuTaskStatus::FailedRetryable
                                            : GpuTaskStatus::FailedPermanent;
                }
                if (outcome_errors != nullptr) {
                    (*outcome_errors)[task_index] = std::move(failure.message);
                }
                if (outcome_engine_indices != nullptr) {
                    (*outcome_engine_indices)[task_index] = static_cast<int>(eng_idx);
                }
            };

            auto push_processed = [&](ProcessedTask&& processed) -> bool {
                const size_t task_bytes = processed.pixel_bytes;
                std::unique_lock<std::mutex> lock(processed_mutex);
                wait_cancelable(processed_cv, lock, [&]() {
                    return processed_queue.size() < processed_queue_limit &&
                           (processed_queue_bytes == 0 ||
                            processed_queue_bytes + task_bytes <= kProcessedQueueByteCap);
                });
                if (runner.is_cancelled()) {
                    return false;
                }
                processed_queue_bytes += task_bytes;
                processed_queue.emplace_back(std::move(processed));
                lock.unlock();
                processed_cv.notify_one();
                return true;
            };

            while (true) {
                if (runner.is_cancelled()) {
                    break;
                }
                std::vector<PreparedTask> batch;
                {
                    std::unique_lock<std::mutex> lock(prepared_mutex);
                    wait_cancelable(prepared_cv, lock, [&]() {
                        return !prepared_queue.empty() || prepare_done;
                    });
                    if ((prepared_queue.empty() && prepare_done) || runner.is_cancelled()) {
                        break;
                    }
                    // Pop the first ready task immediately (never add a fill wait
                    // when only 1 item is available). When the engine supports
                    // u8 queue multi-task scheduling and additional eligible small
                    // 8-bit tasks are already queued, coalesce up to submit_budget,
                    // tile, and VRAM preflight caps.
                    prepared_queue_bytes -= prepared_queue.front().pixel_bytes;
                    batch.emplace_back(std::move(prepared_queue.front()));
                    prepared_queue.pop_front();

                    if (can_coalesce_engine &&
                        !prepared_queue.empty() &&
                        runner.can_coalesce_u8_queue_task(batch.front(), eng)) {
                        const size_t budget_mb = eng.get_device_memory_budget_mb();
                        const size_t vram_ceiling_bytes =
                            budget_mb > 0
                                ? (budget_mb * 1024ull * 1024ull * 7ull) / 10ull
                                : size_t{0};
                        const auto first_est =
                            runner.estimate_u8_queue_task_tiles_and_vram(batch.front(), eng, engine_tile_size);
                        size_t batch_tiles = first_est.tiles;
                        size_t batch_resident_bytes = first_est.resident_bytes;
                        size_t batch_working_set_bytes = first_est.working_set_bytes;

                        constexpr size_t kMaxCoalesceScanDepth = 32;
                        size_t scanned = 0;
                        for (auto it = prepared_queue.begin();
                             it != prepared_queue.end() && scanned < kMaxCoalesceScanDepth &&
                             batch.size() < kMaxCoalescedTasks && batch_tiles < kMaxCoalescedTiles;) {
                            ++scanned;
                            const PreparedTask& next = *it;
                            if (!runner.can_coalesce_u8_queue_task(next, eng)) {
                                ++it;
                                continue;
                            }
                            const auto next_est =
                                runner.estimate_u8_queue_task_tiles_and_vram(next, eng, engine_tile_size);
                            if (batch_tiles + next_est.tiles > kMaxCoalescedTiles) {
                                ++it;
                                continue;
                            }
                            const size_t candidate_resident_bytes = batch_resident_bytes + next_est.resident_bytes;
                            const size_t candidate_working_set_bytes =
                                std::max(batch_working_set_bytes, next_est.working_set_bytes);
                            if (vram_ceiling_bytes > 0 &&
                                candidate_resident_bytes + candidate_working_set_bytes > vram_ceiling_bytes) {
                                ++it;
                                continue;
                            }
                            prepared_queue_bytes -= next.pixel_bytes;
                            batch.emplace_back(std::move(*it));
                            it = prepared_queue.erase(it);
                            batch_tiles += next_est.tiles;
                            batch_resident_bytes = candidate_resident_bytes;
                            batch_working_set_bytes = candidate_working_set_bytes;
                        }
                    }
                }
                prepared_cv.notify_all();

                if (batch.size() == 1) {
                    const size_t task_index = batch.front().task_index;
                    InferenceFailure failure;
                    auto processed =
                        runner.infer_prepared_task(std::move(batch.front()), eng, &failure, engine_tile_size);
                    if (!processed.has_value()) {
                        record_failure(task_index, std::move(failure));
                        continue;
                    }
                    if (!push_processed(std::move(processed.value()))) {
                        break;
                    }
                } else {
                    auto batch_results = runner.infer_prepared_batch(std::move(batch), eng, engine_tile_size);
                    bool cancelled_push = false;
                    for (auto& res : batch_results) {
                        if (!res.processed.has_value()) {
                            record_failure(res.task_index, std::move(res.failure));
                            continue;
                        }
                        if (!push_processed(std::move(res.processed.value()))) {
                            cancelled_push = true;
                            break;
                        }
                    }
                    if (cancelled_push) {
                        break;
                    }
                }
            }
            if (active_engines.fetch_sub(1) == 1) {
                std::lock_guard<std::mutex> lock(processed_mutex);
                process_done = true;
                processed_cv.notify_all();
                prepared_cv.notify_all();
            }
        });
    }

    const size_t hw_for_resize =
        static_cast<size_t>(std::max(1u, std::thread::hardware_concurrency()));
    const size_t resize_threads_per_save_worker =
        std::max(size_t{1}, hw_for_resize / kSaveWorkers);

    std::vector<std::jthread> save_threads;
    save_threads.reserve(kSaveWorkers);
    for (size_t i = 0; i < kSaveWorkers; ++i) {
        save_threads.emplace_back([&]() {
            const ScopedCodecThreadBudget codec_budget(
                thread_budgets.save_codec_threads);
            while (true) {
                std::optional<ProcessedTask> processed;
                {
                    std::unique_lock<std::mutex> lock(processed_mutex);
                    wait_cancelable(processed_cv, lock, [&]() {
                        return !processed_queue.empty() || process_done;
                    });
                    if ((processed_queue.empty() && process_done) || runner.is_cancelled()) {
                        break;
                    }
                    processed_queue_bytes -= processed_queue.front().pixel_bytes;
                    processed = std::move(processed_queue.front());
                    processed_queue.pop_front();
                }
                processed_cv.notify_one();

                const size_t task_index = processed->task_index;
                if (runner.save_processed_task(std::move(processed.value()),
                                               resize_threads_per_save_worker)) {
                    if (outcomes != nullptr) {
                        (*outcomes)[task_index] = GpuTaskStatus::Saved;
                    }
                    save_success_count.fetch_add(1);
                }
            }
        });
    }

    for (auto& prepare_thread : prepare_threads) {
        prepare_thread.join();
    }
    for (auto& engine_thread : engine_threads) {
        engine_thread.join();
    }
    for (auto& save_thread : save_threads) {
        save_thread.join();
    }

    return save_success_count.load();
}

auto probe_gpu_vram_admission(
    std::span<const std::pair<std::string, std::string>> tasks,
    const GpuVramProbeConfig& cfg,
    const DimensionSniffer& sniffer) -> GpuVramProbeResult {
    constexpr double kMiB = 1024.0 * 1024.0;
    const int scale = std::max(1, cfg.scale);
    const int est_tile_size = std::max(1, cfg.est_tile_size);
    const int est_overlap = std::clamp(cfg.est_overlap, 0, est_tile_size - 1);
    const int step_rows = std::max(1, est_tile_size - est_overlap);
    const double band_rows = static_cast<double>(
        std::max(scale, scale * step_rows));
    const int max_band_span_cap = std::max(
        1, (est_tile_size + step_rows - 1) / step_rows);

    GpuVramProbeResult result;
    result.ceiling_mb = cfg.budget_mb * 7 / 10;

    std::vector<size_t> needs_mb;
    needs_mb.reserve(std::min(tasks.size(), kMaxProbeTasks));
    const auto& active_sniffer =
        sniffer ? sniffer : DimensionSniffer{sniff_image_dimensions};
    for (const auto& t : tasks) {
        if (result.valid_probes >= kMaxProbeTasks ||
            result.probed_count >= kMaxProbeAttempts) {
            break;
        }
        ++result.probed_count;
        const auto [w, h] = active_sniffer(t.first);
        if (w == 0 || h == 0) continue;
        ++result.valid_probes;
        const double out_w = static_cast<double>(w) * scale;
        const double out_h = static_cast<double>(h) * scale;
        double task_bytes = 0.0;
        if (cfg.banded_queue) {
            const int band_count = static_cast<int>(std::ceil(out_h / band_rows));
            const int ring_slots = std::min(band_count, max_band_span_cap) + 1;
            const double max_band_rows = std::min(band_rows, out_h);
            task_bytes = static_cast<double>(ring_slots) * max_band_rows * out_w * 21.0 +
                         static_cast<double>(w) * static_cast<double>(h) * 4.0;
        } else {
            // Legacy whole-image accumulator: ~20 B per output pixel + 5% headroom.
            task_bytes = out_w * out_h * 21.0;
        }
        needs_mb.push_back(std::max<size_t>(
            1, static_cast<size_t>(std::ceil(task_bytes / kMiB))));
    }
    std::sort(needs_mb.rbegin(), needs_mb.rend());

    if (!needs_mb.empty()) {
        result.largest_task_mb = needs_mb[0];
    }

    for (size_t w = 0; w < needs_mb.size() && w < 4; ++w) {
        result.peak_mb += cfg.worker_overhead_mb + needs_mb[w];
        result.peak_by_workers[w] = result.peak_mb;
        if (w == 0) {
            result.fit_peak_mb = result.peak_mb;
            continue;
        }
        if (result.peak_mb > result.ceiling_mb) break;
        result.fit = w + 1;
        result.fit_peak_mb = result.peak_mb;
    }
    return result;
}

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
    const DimensionSniffer& sniffer) -> std::vector<GpuDeviceWorkerPlan> {
    std::vector<GpuDeviceWorkerPlan> plans;
    if (devices.empty() || tasks.empty()) {
        return plans;
    }

    const size_t requested_per_gpu = static_cast<size_t>(std::max(1, requested_jobs));
    plans.reserve(devices.size());

    for (const auto& dev : devices) {
        const int dev_est_tile_size = std::max(1, dev.est_tile_size > 0 ? dev.est_tile_size : est_tile_size);
        const int dev_est_overlap = std::clamp(est_overlap, 0, dev_est_tile_size - 1);
        const size_t dev_worker_overhead_mb = dev.worker_overhead_mb > 0 ? dev.worker_overhead_mb : worker_overhead_mb;

        GpuDeviceWorkerPlan plan;
        plan.gpu_id = dev.gpu_id;
        plan.budget_mb = dev.budget_mb;
        plan.workers = requested_per_gpu;
        plan.worker_overhead_mb = dev_worker_overhead_mb;

        if (dev.budget_mb > 0 && !(jobs_explicit && requested_per_gpu == 1)) {
            const GpuVramProbeConfig probe_cfg{
                .budget_mb = dev.budget_mb,
                .worker_overhead_mb = dev_worker_overhead_mb,
                .scale = scale,
                .est_tile_size = dev_est_tile_size,
                .est_overlap = dev_est_overlap,
                .banded_queue = dev.banded_queue,
            };
            plan.probe = probe_gpu_vram_admission(tasks, probe_cfg, sniffer);
            const size_t fit = plan.probe.fit;

            if (!jobs_explicit) {
                plan.workers = select_gpu_auto_workers(GpuAutoWorkerConfig{
                    .fit = fit,
                    .budget_mb = dev.budget_mb,
                    .worker_overhead_mb = dev_worker_overhead_mb,
                    .param_bytes = param_bytes,
                    .banded_queue = dev.banded_queue,
                });
            } else if (plan.workers > fit &&
                       (fit < tasks.size() || plan.workers > 4)) {
                plan.capped_by_vram = plan.probe.peak_mb > plan.probe.ceiling_mb;
                plan.capped_by_max_workers = !plan.capped_by_vram;
                plan.workers = fit;
            }
        }
        plans.push_back(plan);
    }

    // Never allocate more total workers across all GPUs than there are tasks.
    // Trim extra workers from GPUs with workers > 1 first so every selected GPU
    // keeps at least 1 worker while tasks remain.
    size_t total_workers = 0;
    for (const auto& plan : plans) {
        total_workers += plan.workers;
    }
    while (total_workers > tasks.size()) {
        bool trimmed = false;
        for (auto it = plans.rbegin(); it != plans.rend() && total_workers > tasks.size(); ++it) {
            if (it->workers > 1) {
                --it->workers;
                --total_workers;
                trimmed = true;
            }
        }
        if (!trimmed) {
            break;
        }
    }
    if (total_workers > tasks.size()) {
        // Fewer tasks than GPUs: trim trailing GPUs to 0 workers.
        for (auto it = plans.rbegin(); it != plans.rend() && total_workers > tasks.size(); ++it) {
            if (it->workers > 0) {
                --it->workers;
                --total_workers;
            }
        }
    }
    return plans;
}

auto plan_multi_gpu_recovery(
    std::span<const int> active_gpu_ids,
    std::span<const int> failed_gpu_ids) -> MultiGpuRecoveryPlan {
    MultiGpuRecoveryPlan plan;
    if (active_gpu_ids.empty()) {
        plan.use_single_engine_fallback = true;
        return plan;
    }

    std::unordered_set<int> failed_set(failed_gpu_ids.begin(), failed_gpu_ids.end());
    std::unordered_set<int> seen_active;
    std::vector<int> unique_active;
    unique_active.reserve(active_gpu_ids.size());
    for (int id : active_gpu_ids) {
        if (seen_active.insert(id).second) {
            unique_active.push_back(id);
            if (failed_set.contains(id)) {
                plan.failed_gpu_ids.push_back(id);
            } else {
                plan.healthy_gpu_ids.push_back(id);
            }
        }
    }

    if (!plan.healthy_gpu_ids.empty()) {
        plan.rebuild_gpu_ids = plan.healthy_gpu_ids;
        plan.use_single_engine_fallback = false;
    } else {
        plan.rebuild_gpu_ids.push_back(unique_active.front());
        plan.use_single_engine_fallback = true;
    }
    return plan;
}

auto select_gpu_auto_workers(const GpuAutoWorkerConfig& cfg) -> size_t {
    const size_t safe_fit = std::max<size_t>(1, cfg.fit);
    if (!cfg.banded_queue) {
        return safe_fit;
    }
    const bool single_worker_saturates =
        (cfg.worker_overhead_mb >= cfg.budget_mb / 4) ||
        (cfg.param_bytes >= kHeavyModelParamBytes);
    return single_worker_saturates ? size_t{1} : std::min<size_t>(safe_fit, 2);
}

auto select_gpu_multi_worker_tile_size(const GpuMultiWorkerTileConfig& cfg) -> int {
    const int min_tile = std::max(1, cfg.min_tile_size);
    const int max_tile = std::max(min_tile, cfg.max_tile_size);
    int selected_tile = std::clamp(cfg.recommended_tile_size, min_tile, max_tile);
    if (cfg.worker_count < 2 || !cfg.banded_queue ||
        selected_tile <= kMultiWorkerTightTileCap) {
        return selected_tile;
    }
    const bool has_headroom =
        cfg.budget_mb > 0 &&
        cfg.ceiling_mb > 0 &&
        cfg.projected_peak_mb > 0 &&
        cfg.projected_peak_mb <= cfg.ceiling_mb;
    if (!has_headroom) {
        selected_tile = std::clamp(kMultiWorkerTightTileCap, min_tile, max_tile);
    }
    return selected_tile;
}

auto run_gpu_multi_engine_batch(
    BatchRunner& runner,
    ProcessingConfig& config,
    const BatchRequest& request,
    std::span<const std::pair<std::string, std::string>> tasks,
    const std::string& param_path,
    const std::string& bin_path,
    int fallback_scale_factor) -> std::expected<size_t, BatchSetupError> {
    struct EngineInitResult {
        int gpu_id = -1;
        std::unique_ptr<Engine> engine;
        std::string error;
    };
    struct BoundGpuEngine {
        int gpu_id = -1;
        std::unique_ptr<Engine> engine;
        int tile_size = 0;
    };

    auto gpu_label = [](int gpu_id) -> std::string {
        return gpu_id >= 0 ? std::format("GPU #{}", gpu_id) : std::string("GPU auto");
    };

    auto init_engine = [&](size_t worker_idx, int target_gpu_id) -> EngineInitResult {
        auto engine = create_ncnn_engine();
        auto init_result = engine->initialize(DeviceType::GPU_VULKAN, target_gpu_id);
        if (!init_result.has_value()) {
            return {target_gpu_id, nullptr,
                    std::format("Failed to initialize {} engine #{}: {}",
                                gpu_label(target_gpu_id), worker_idx,
                                init_result.error().message)};
        }
        auto load_result = engine->load_model(param_path, bin_path);
        if (!load_result.has_value()) {
            return {target_gpu_id, nullptr,
                    std::format("Failed to load model into {} engine #{}: {}",
                                gpu_label(target_gpu_id), worker_idx,
                                load_result.error().message)};
        }
        if (!engine->scale_factor_detected() && fallback_scale_factor > 0) {
            engine->set_scale_factor(fallback_scale_factor);
        }
        return {target_gpu_id, std::move(engine), ""};
    };

    auto init_engines_parallel = [&](std::span<const std::pair<int, size_t>> targets) -> std::vector<EngineInitResult> {
        std::vector<EngineInitResult> results(targets.size());
        if (targets.empty()) {
            return results;
        }
        if (targets.size() == 1) {
            results[0] = init_engine(targets[0].second, targets[0].first);
            return results;
        }
        std::exception_ptr first_exc;
        std::mutex exc_mutex;
        {
            std::vector<std::jthread> init_threads;
            init_threads.reserve(targets.size());
            for (size_t i = 0; i < targets.size(); ++i) {
                init_threads.emplace_back([&, i]() {
                    try {
                        results[i] = init_engine(targets[i].second, targets[i].first);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(exc_mutex);
                        if (!first_exc) {
                            first_exc = std::current_exception();
                        }
                    }
                });
            }
        }
        if (first_exc) {
            std::rethrow_exception(first_exc);
        }
        return results;
    };

    // Resolve target GPU indices: default single-GPU auto (-1) avoids an extra
    // enumeration pass; explicit multi-GPU lists and `-g auto` enumerate Vulkan
    // devices and validate / select eligible GPUs.
    std::vector<int> target_gpu_ids;
    if (request.config.has_explicit_gpu_selection() || request.config.auto_multi_gpu) {
        std::vector<DeviceCapability> devices;
        {
            auto probe = create_ncnn_engine();
            devices = probe->list_devices();
        }
        auto resolved = resolve_batch_gpu_targets(request.config, devices);
        if (!resolved.has_value()) {
            LOG_ERROR("Engine", "{}", resolved.error());
            return std::unexpected(BatchSetupError{
                .kind = BatchSetupErrorKind::InvalidConfig,
                .message = resolved.error(),
            });
        }
        target_gpu_ids = std::move(*resolved);
    } else {
        target_gpu_ids.push_back(-1);
    }

    if (target_gpu_ids.size() > tasks.size()) {
        target_gpu_ids.resize(tasks.size());
    }

    // Initialize one primary engine per selected GPU concurrently so each
    // distinct Vulkan device loads in parallel while preserving deterministic
    // GPU ordering and explicit-selection failure / auto-skip semantics.
    std::vector<std::pair<int, size_t>> primary_targets;
    primary_targets.reserve(target_gpu_ids.size());
    for (int gid : target_gpu_ids) {
        primary_targets.emplace_back(gid, size_t{0});
    }
    std::vector<EngineInitResult> primary_results = init_engines_parallel(primary_targets);
    std::vector<EngineInitResult> primaries;
    primaries.reserve(primary_results.size());
    for (auto& primary : primary_results) {
        if (!primary.engine) {
            if (request.config.has_explicit_gpu_selection() || target_gpu_ids.size() == 1) {
                LOG_ERROR("Engine", "{}", primary.error);
                return std::unexpected(BatchSetupError{
                    .kind = BatchSetupErrorKind::EngineInitFailed,
                    .message = primary.error,
                });
            }
            LOG_WARNING("Engine", "{}, skipping this GPU", primary.error);
            continue;
        }
        primaries.push_back(std::move(primary));
    }
    if (primaries.empty()) {
        LOG_ERROR("Engine", "No usable Vulkan GPU engines could be initialized");
        return std::unexpected(BatchSetupError{
            .kind = BatchSetupErrorKind::EngineInitFailed,
            .message = "No usable Vulkan GPU engines could be initialized",
        });
    }

    // Shared model weight/param footprint; per-GPU tile working set depends on
    // each device's own recommended tile size.
    constexpr double kMiB = 1024.0 * 1024.0;
    std::error_code bin_ec;
    const auto raw_bin_bytes = std::filesystem::file_size(bin_path, bin_ec);
    const size_t bin_bytes = bin_ec ? runner.model_total_size : static_cast<size_t>(raw_bin_bytes);
    std::error_code param_ec;
    const auto raw_param_bytes = std::filesystem::file_size(param_path, param_ec);
    const size_t param_bytes = param_ec ? size_t{0} : static_cast<size_t>(raw_param_bytes);

    auto estimate_worker_overhead_mb = [&](int tile_size) -> size_t {
        const int clamped_tile = std::max(1, tile_size);
        const int overlap = std::clamp(config.tile_overlap, 0, clamped_tile - 1);
        const int est_batch = std::max(2, config.batch_size);
        const double tile_side = static_cast<double>(clamped_tile) + 2.0 * overlap;
        // Mirrors ncnn_gpu_pipeline.cpp tile_working_set_bytes (RRDB 64ch fp16,
        // ~16 live blobs + tile input/output) plus per-engine unpacked weights
        // (~2x .bin) and per-layer Vulkan pipeline/descriptor/cache overhead
        // scaled by .param size.
        const double tile_ws_bytes =
            tile_side * tile_side * (64.0 * 2.0 * 16.0 + 3.0 * 2.0) * static_cast<double>(est_batch);
        const double worker_overhead_bytes =
            static_cast<double>(bin_bytes) * 2.0 + static_cast<double>(param_bytes) * 5120.0 + tile_ws_bytes;
        return static_cast<size_t>(std::ceil(worker_overhead_bytes / kMiB));
    };

    struct PrimaryGpuMetadata {
        int gpu_id = -1;
        int recommended_tile_size = 0;
        bool banded_queue = true;
    };
    std::vector<PrimaryGpuMetadata> primary_meta;
    primary_meta.reserve(primaries.size());

    const int scale = std::max(1, primaries.front().engine->get_scale_factor());
    std::vector<GpuDeviceBudgetInput> budget_inputs;
    budget_inputs.reserve(primaries.size());
    for (const auto& p : primaries) {
        const bool banded = p.engine->supports_gpu_tile_pipeline_u8_queue();
        const int dev_rec_tile = request.recommend_tile_size ? std::clamp(p.engine->get_recommended_tile_size(),
                                                                          config.min_tile_size, config.max_tile_size)
                                                             : 0;
        const int dev_est_tile = std::max(1, request.recommend_tile_size ? dev_rec_tile : config.tile_size);
        const size_t dev_overhead_mb = estimate_worker_overhead_mb(dev_est_tile);
        primary_meta.push_back(PrimaryGpuMetadata{
            .gpu_id = p.gpu_id,
            .recommended_tile_size = dev_rec_tile,
            .banded_queue = banded,
        });
        budget_inputs.push_back(GpuDeviceBudgetInput{
            .gpu_id = p.gpu_id,
            .budget_mb = p.engine->get_device_memory_budget_mb(),
            .banded_queue = banded,
            .est_tile_size = dev_est_tile,
            .worker_overhead_mb = dev_overhead_mb,
        });
    }

    const int fallback_est_tile_size = budget_inputs.front().est_tile_size;
    const int est_overlap = std::clamp(config.tile_overlap, 0, fallback_est_tile_size - 1);
    const size_t fallback_worker_overhead_mb = budget_inputs.front().worker_overhead_mb;

    const std::vector<GpuDeviceWorkerPlan> plans =
        plan_multi_gpu_workers(budget_inputs, tasks, fallback_worker_overhead_mb, param_bytes, scale,
                               fallback_est_tile_size, est_overlap, request.jobs, request.jobs_explicit);

    for (const auto& plan : plans) {
        if (plan.budget_mb == 0) {
            continue;
        }
        if (!request.jobs_explicit) {
            const size_t auto_peak_mb =
                (plan.workers >= 1 && plan.workers <= 4 &&
                 plan.probe.peak_by_workers[plan.workers - 1] > 0)
                    ? plan.probe.peak_by_workers[plan.workers - 1]
                    : plan.probe.fit_peak_mb;
            LOG_INFO("Engine",
                     "{}: auto-selected jobs={} from VRAM budget {}MB (projected peak {}MB, multi-worker ceiling {}MB, "
                     "per-worker overhead {}MB; use -j to override)",
                     gpu_label(plan.gpu_id), plan.workers, plan.budget_mb, auto_peak_mb, plan.probe.ceiling_mb,
                     plan.worker_overhead_mb);
        } else if (plan.capped_by_vram) {
            LOG_WARNING("Engine",
                        "{}: jobs={} would overcommit VRAM (projected peak {}MB vs ceiling {}MB of {}MB budget), capping to {} workers",
                        gpu_label(plan.gpu_id), request.jobs, plan.probe.peak_mb,
                        plan.probe.ceiling_mb, plan.budget_mb, plan.workers);
        } else if (plan.capped_by_max_workers) {
            LOG_INFO("Engine",
                     "{}: capping jobs={} to max {} concurrent GPU workers",
                     gpu_label(plan.gpu_id), request.jobs, plan.workers);
        }
    }

    // Spawn additional workers per GPU in parallel, keeping existing degrade
    // semantics (VRAM exhaustion on worker N leaves 1..N-1 usable).
    std::vector<BoundGpuEngine> gpu_engines;
    std::vector<std::pair<int, size_t>> extra_spawns;
    for (size_t d = 0; d < primaries.size(); ++d) {
        const size_t planned = d < plans.size() ? plans[d].workers : size_t{1};
        if (planned == 0) {
            continue;
        }
        gpu_engines.push_back(BoundGpuEngine{
            .gpu_id = primaries[d].gpu_id,
            .engine = std::move(primaries[d].engine),
            .tile_size = 0,
        });
        for (size_t w = 1; w < planned; ++w) {
            extra_spawns.emplace_back(primaries[d].gpu_id, w);
        }
    }

    if (!extra_spawns.empty()) {
        std::vector<EngineInitResult> init_results = init_engines_parallel(extra_spawns);
        for (auto& init_result : init_results) {
            if (!init_result.engine) {
                LOG_WARNING("Engine", "{}, continuing with {} workers",
                            init_result.error, gpu_engines.size());
                continue;
            }
            gpu_engines.push_back(BoundGpuEngine{
                .gpu_id = init_result.gpu_id,
                .engine = std::move(init_result.engine),
                .tile_size = 0,
            });
        }
    }

    // Log per-GPU worker counts and compute worker count per GPU.
    std::vector<std::pair<int, size_t>> workers_per_gpu;
    for (const auto& bound : gpu_engines) {
        auto it = std::find_if(workers_per_gpu.begin(), workers_per_gpu.end(),
                               [&](const auto& entry) { return entry.first == bound.gpu_id; });
        if (it == workers_per_gpu.end()) {
            workers_per_gpu.emplace_back(bound.gpu_id, 1);
        } else {
            ++it->second;
        }
    }
    if (workers_per_gpu.size() > 1) {
        for (const auto& [gid, count] : workers_per_gpu) {
            LOG_INFO("Engine", "{}: {} worker(s) ready", gpu_label(gid), count);
        }
        LOG_INFO("Engine", "GPU engine workers ready: {} across {} GPU(s)",
                 gpu_engines.size(), workers_per_gpu.size());
    } else {
        LOG_INFO("Engine", "GPU engine workers ready: {}", gpu_engines.size());
    }

    // Per-GPU auto tile-size selection: each GPU keeps its own recommended
    // tile size (and applies the multi-worker tight tile cap independently only
    // when that GPU runs 2+ concurrent u8_queue workers without confirmed 70%
    // VRAM headroom). Single-GPU runs also update config.tile_size to preserve
    // exact prior behavior; multi-GPU runs propagate per-engine tile sizes
    // without mutating shared config.tile_size across heterogeneous devices.
    if (request.recommend_tile_size) {
        std::vector<std::pair<int, int>> tile_size_per_gpu;
        tile_size_per_gpu.reserve(workers_per_gpu.size());
        for (const auto& [gid, count] : workers_per_gpu) {
            auto meta_it =
                std::find_if(primary_meta.begin(), primary_meta.end(), [&](const auto& m) { return m.gpu_id == gid; });
            auto plan_it = std::find_if(plans.begin(), plans.end(),
                                        [&](const auto& p) { return p.gpu_id == gid; });
            const int dev_rec_tile = meta_it != primary_meta.end() ? meta_it->recommended_tile_size : config.tile_size;
            const bool dev_banded = meta_it != primary_meta.end() ? meta_it->banded_queue : true;
            const size_t budget_mb =
                plan_it != plans.end() ? plan_it->budget_mb : size_t{0};
            const size_t ceiling_mb =
                plan_it != plans.end() ? plan_it->probe.ceiling_mb : size_t{0};
            const size_t projected_peak_mb =
                (plan_it != plans.end() && count <= plan_it->probe.peak_by_workers.size())
                    ? plan_it->probe.peak_by_workers[count - 1]
                    : size_t{0};
            const int selected_tile = select_gpu_multi_worker_tile_size(GpuMultiWorkerTileConfig{
                .recommended_tile_size = dev_rec_tile,
                .min_tile_size = config.min_tile_size,
                .max_tile_size = config.max_tile_size,
                .worker_count = count,
                .banded_queue = dev_banded,
                .budget_mb = budget_mb,
                .ceiling_mb = ceiling_mb,
                .projected_peak_mb = projected_peak_mb,
            });
            tile_size_per_gpu.emplace_back(gid, selected_tile);
        }
        for (auto& bound : gpu_engines) {
            auto it = std::find_if(tile_size_per_gpu.begin(), tile_size_per_gpu.end(),
                                   [&](const auto& entry) { return entry.first == bound.gpu_id; });
            if (it != tile_size_per_gpu.end()) {
                bound.tile_size = it->second;
            }
        }
        if (tile_size_per_gpu.size() == 1) {
            config.tile_size = tile_size_per_gpu.front().second;
            LOG_INFO("Engine", "Auto-selected tile size: {}", config.tile_size);
        } else {
            for (const auto& [gid, tile_sz] : tile_size_per_gpu) {
                LOG_INFO("Engine", "{}: auto-selected tile size: {}", gpu_label(gid), tile_sz);
            }
        }
    }

    // Run one pipeline round over `pending`, collect the retryable failures,
    // and on device loss (phenotype A) tear down the process-global Vulkan
    // stack, isolate any failed GPU (when healthy GPUs remain) or fall back to
    // a single engine, and re-run just the failed files. Errors marked stalled
    // (phenotype B, the submit watchdog) are final: the engines are
    // deliberately LEAKED (see below) and no retry is attempted.
    const int retry_budget = gpu_retry_budget_from_env();
    std::vector<std::pair<std::string, std::string>> pending(tasks.begin(), tasks.end());
    size_t total_saved = 0;
    bool any_stalled = false;
    for (int attempt = 0;; ++attempt) {
        std::vector<Engine*> engine_ptrs;
        std::vector<int> engine_tile_sizes;
        engine_ptrs.reserve(gpu_engines.size());
        if (request.recommend_tile_size) {
            engine_tile_sizes.reserve(gpu_engines.size());
        }
        for (const auto& bound : gpu_engines) {
            engine_ptrs.push_back(bound.engine.get());
            if (request.recommend_tile_size) {
                engine_tile_sizes.push_back(bound.tile_size);
            }
        }
        std::vector<GpuTaskStatus> outcomes;
        std::vector<std::string> outcome_errors;
        std::vector<int> outcome_engine_indices;
        total_saved += run_gpu_pipeline(runner, pending, engine_ptrs, &outcomes, &outcome_errors,
                                        &outcome_engine_indices, engine_tile_sizes);

        std::vector<std::pair<std::string, std::string>> retryable;
        std::vector<int> failed_gpu_ids;
        for (size_t i = 0; i < outcomes.size(); ++i) {
            if (outcomes[i] == GpuTaskStatus::FailedRetryable) {
                retryable.push_back(pending[i]);
                const int eng_idx = i < outcome_engine_indices.size()
                    ? outcome_engine_indices[i] : -1;
                if (eng_idx >= 0 && static_cast<size_t>(eng_idx) < gpu_engines.size()) {
                    failed_gpu_ids.push_back(gpu_engines[static_cast<size_t>(eng_idx)].gpu_id);
                }
            } else if (outcomes[i] == GpuTaskStatus::FailedStalled) {
                any_stalled = true;
            }
        }

        auto emit_deferred_errors = [&]() {
            if (runner.is_cancelled() || !runner.callbacks.on_error) {
                return;
            }
            for (size_t i = 0; i < outcomes.size(); ++i) {
                if (outcomes[i] == GpuTaskStatus::FailedRetryable) {
                    runner.callbacks.on_error(pending[i].first, outcome_errors[i]);
                }
            }
        };

        if (retryable.empty() || any_stalled || runner.is_cancelled() ||
            attempt >= retry_budget) {
            emit_deferred_errors();
            break;
        }

        std::vector<int> active_gpu_ids;
        active_gpu_ids.reserve(gpu_engines.size());
        for (const auto& bound : gpu_engines) {
            active_gpu_ids.push_back(bound.gpu_id);
        }
        const MultiGpuRecoveryPlan recovery = plan_multi_gpu_recovery(
            active_gpu_ids, failed_gpu_ids);

        if (!recovery.use_single_engine_fallback) {
            LOG_WARNING("Engine",
                        "GPU device-loss recovery: {} of {} file(s) failed with a "
                        "transient Vulkan error; attempt {}/{} — isolating {} failed "
                        "GPU(s) and rebuilding {} healthy GPU(s)",
                        retryable.size(), pending.size(), attempt + 1, retry_budget,
                        recovery.failed_gpu_ids.size(), recovery.rebuild_gpu_ids.size());
        } else {
            LOG_WARNING("Engine",
                        "GPU device-loss recovery: {} of {} file(s) failed with a "
                        "transient Vulkan error; attempt {}/{} — rebuilding the "
                        "GPU stack and re-running only those files",
                        retryable.size(), pending.size(), attempt + 1, retry_budget);
        }

        // Destroy every engine first (the unique_ptrs here — the hard guard
        // in deep_idle_force_release_gpu counts live engines, so they must
        // all be dead before the teardown).
        gpu_engines.clear();
        if (!deep_idle_force_release_gpu()) {
            LOG_WARNING("Engine",
                        "GPU stack release refused; giving up on the remaining "
                        "{} file(s)", retryable.size());
            emit_deferred_errors();
            break;
        }

        // Rebuild 1 worker per target recovery GPU in parallel so a freshly
        // reset Vulkan context isn't immediately saturated by concurrent
        // workers per device while distinct healthy GPUs rebuild concurrently.
        std::vector<std::pair<int, size_t>> rebuild_targets;
        rebuild_targets.reserve(recovery.rebuild_gpu_ids.size());
        for (int rebuild_id : recovery.rebuild_gpu_ids) {
            rebuild_targets.emplace_back(rebuild_id, size_t{0});
        }
        std::vector<EngineInitResult> rebuilt_results = init_engines_parallel(rebuild_targets);
        for (auto& rebuilt : rebuilt_results) {
            if (!rebuilt.engine) {
                LOG_WARNING("Engine", "GPU engine rebuild failed ({})", rebuilt.error);
                continue;
            }
            gpu_engines.push_back(BoundGpuEngine{
                .gpu_id = rebuilt.gpu_id,
                .engine = std::move(rebuilt.engine),
                .tile_size = 0,
            });
        }
        if (gpu_engines.empty() && !recovery.use_single_engine_fallback &&
            !active_gpu_ids.empty()) {
            // Last-resort single-engine fallback if every healthy GPU failed to rebuild.
            auto rebuilt = init_engine(0, active_gpu_ids.front());
            if (rebuilt.engine) {
                gpu_engines.push_back(BoundGpuEngine{
                    .gpu_id = rebuilt.gpu_id,
                    .engine = std::move(rebuilt.engine),
                    .tile_size = 0,
                });
            }
        }
        if (gpu_engines.empty()) {
            LOG_WARNING("Engine",
                        "GPU engine rebuild failed on all devices; giving up on the "
                        "remaining {} file(s)", retryable.size());
            emit_deferred_errors();
            break;
        }
        // Recompute per-GPU tile sizes for the post-recovery 1-worker-per-GPU
        // configuration so healthy GPUs drop any earlier multi-worker tight cap.
        if (request.recommend_tile_size) {
            for (auto& bound : gpu_engines) {
                const int rec_tile =
                    std::clamp(bound.engine->get_recommended_tile_size(), config.min_tile_size, config.max_tile_size);
                bound.tile_size = select_gpu_multi_worker_tile_size(GpuMultiWorkerTileConfig{
                    .recommended_tile_size = rec_tile,
                    .min_tile_size = config.min_tile_size,
                    .max_tile_size = config.max_tile_size,
                    .worker_count = 1,
                    .banded_queue = bound.engine->supports_gpu_tile_pipeline_u8_queue(),
                    .budget_mb = bound.engine->get_device_memory_budget_mb(),
                    .ceiling_mb = 0,
                    .projected_peak_mb = 0,
                });
            }
            if (gpu_engines.size() == 1) {
                config.tile_size = gpu_engines.front().tile_size;
                LOG_INFO("Engine", "Post-recovery auto-selected tile size: {}", config.tile_size);
            } else {
                for (const auto& bound : gpu_engines) {
                    LOG_INFO("Engine", "{}: post-recovery auto-selected tile size: {}", gpu_label(bound.gpu_id),
                             bound.tile_size);
                }
            }
        }
        pending = std::move(retryable);
    }

    if (any_stalled) {
        // Phenotype B: the submit watchdog abandoned the u8 submit thread,
        // which stays pinned inside submit_and_wait on this context. Freeing
        // the engines (net, pipelines, device refs) — or anything else that
        // still references the old context — is use-after-free against that
        // unjoinable thread, so the unique_ptrs are released on purpose.
        // The leaked engines keep g_engines_alive > 0 forever, which makes
        // both deep_idle_force_release_gpu and the desktop reaper refuse
        // every later teardown — deep idle stays disabled for this process.
        // That is the accepted cost of exiting cleanly instead of wedging.
        for (auto& bound : gpu_engines) {
            (void)bound.engine.release();
        }
    }
    return total_saved;
}

}  // namespace upix::detail
