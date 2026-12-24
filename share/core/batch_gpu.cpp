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
#include <utility>
#include <vector>

#include "core/engine.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/gpu_retry.hpp"
#include "utils/logger.hpp"

namespace upix::detail {

auto run_gpu_pipeline(
    BatchRunner& runner,
    std::span<const std::pair<std::string, std::string>> tasks,
    std::span<Engine* const> engines,
    std::vector<GpuTaskStatus>* outcomes,
    std::vector<std::string>* outcome_errors) -> size_t {
    if (engines.empty()) {
        if (outcomes != nullptr) {
            outcomes->assign(tasks.size(), GpuTaskStatus::FailedPermanent);
        }
        if (outcome_errors != nullptr) {
            outcome_errors->assign(tasks.size(), {});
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

    // Pipelined stage structure: decode and encode run on their own thread
    // pools so they no longer stall an engine's GPU between images. Prepare
    // workers read+decode into the prepared queue, each engine thread only
    // runs SR, and save workers encode+write.
    size_t kSaveWorkers = 2;
    if (unsigned int hw_threads = std::thread::hardware_concurrency(); hw_threads > 0) {
        kSaveWorkers = std::clamp(static_cast<size_t>(hw_threads / 8),
                                  static_cast<size_t>(2), static_cast<size_t>(4));
    }
    size_t kPrepareWorkers = 2;
    if (unsigned int hw_threads = std::thread::hardware_concurrency(); hw_threads > 0) {
        kPrepareWorkers = std::clamp(static_cast<size_t>(hw_threads / 4),
                                     static_cast<size_t>(2), static_cast<size_t>(6));
    }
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
    for (Engine* engine_ptr : engines) {
        engine_threads.emplace_back([&, engine_ptr]() {
            Engine& eng = *engine_ptr;
            while (true) {
                if (runner.is_cancelled()) {
                    break;
                }
                std::optional<PreparedTask> prepared;
                {
                    std::unique_lock<std::mutex> lock(prepared_mutex);
                    wait_cancelable(prepared_cv, lock, [&]() {
                        return !prepared_queue.empty() || prepare_done;
                    });
                    if ((prepared_queue.empty() && prepare_done) || runner.is_cancelled()) {
                        break;
                    }
                    // Batch sizing + fill wait were tied to the (now-removed)
                    // UPIX_GPU_SUBMIT_QUEUE* env vars. With submit_budget
                    // pinned to 1 inside the engine, batching gains nothing —
                    // take one prepared task at a time.
                    prepared_queue_bytes -= prepared_queue.front().pixel_bytes;
                    prepared = std::move(prepared_queue.front());
                    prepared_queue.pop_front();
                }
                prepared_cv.notify_all();

                const size_t task_index = prepared.value().task_index;
                InferenceFailure failure;
                auto processed = runner.infer_prepared_task(std::move(prepared.value()), eng,
                                                            &failure);
                if (!processed.has_value()) {
                    if (outcomes != nullptr) {
                        (*outcomes)[task_index] = failure.stalled
                            ? GpuTaskStatus::FailedStalled
                            : failure.retryable ? GpuTaskStatus::FailedRetryable
                                                : GpuTaskStatus::FailedPermanent;
                    }
                    if (outcome_errors != nullptr) {
                        (*outcome_errors)[task_index] = std::move(failure.message);
                    }
                    continue;
                }

                const size_t task_bytes = processed.value().pixel_bytes;
                {
                    std::unique_lock<std::mutex> lock(processed_mutex);
                    wait_cancelable(processed_cv, lock, [&]() {
                        return processed_queue.size() < processed_queue_limit &&
                               (processed_queue_bytes == 0 ||
                                processed_queue_bytes + task_bytes <= kProcessedQueueByteCap);
                    });
                    if (runner.is_cancelled()) {
                        break;
                    }
                    processed_queue_bytes += task_bytes;
                    processed_queue.emplace_back(std::move(processed.value()));
                    lock.unlock();
                    processed_cv.notify_one();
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
    int fallback_scale_factor) -> std::optional<size_t> {
    struct EngineInitResult {
        std::unique_ptr<Engine> engine;
        std::string error;
    };
    auto init_engine = [&](size_t i) -> EngineInitResult {
        auto engine = create_ncnn_engine();
        auto init_result = engine->initialize(DeviceType::GPU_VULKAN, request.config.gpu_id);
        if (!init_result.has_value()) {
            return {nullptr, std::format("Failed to initialize GPU engine #{}: {}",
                                         i, init_result.error().message)};
        }
        auto load_result = engine->load_model(param_path, bin_path);
        if (!load_result.has_value()) {
            return {nullptr, std::format(
                "Failed to load model into GPU engine #{}: {}",
                i, load_result.error().message)};
        }
        if (!engine->scale_factor_detected() && fallback_scale_factor > 0) {
            engine->set_scale_factor(fallback_scale_factor);
        }
        return {std::move(engine), ""};
    };

    // Engine #0 first: it reports the VRAM budget that sizes the
    // default worker count (when -j was not given).
    auto primary = init_engine(0);
    if (!primary.engine) {
        LOG_ERROR("Engine", primary.error);
        return std::nullopt;
    }

    std::optional<int> recommended_tile_size;
    if (request.recommend_tile_size) {
        recommended_tile_size = std::clamp(
            primary.engine->get_recommended_tile_size(),
            config.min_tile_size, config.max_tile_size);
    }

    size_t requested_workers = static_cast<size_t>(std::max(1, request.jobs));
    // Admission control (applies to explicit -j too — an overcommitted worker
    // count exhausts VRAM mid-run when concurrent engines stack model weights,
    // Vulkan pipelines, tile feature working sets, and band/output buffers).
    // Keep fit = 1 as the floor, and cap multi-worker (fit > 1) projected peak
    // at 70% of budget_mb so desktop compositor / driver fragmentation keeps
    // ~30% headroom.
    const size_t budget_mb = primary.engine->get_device_memory_budget_mb();
    const int scale = std::max(1, primary.engine->get_scale_factor());
    const bool banded_queue = primary.engine->supports_gpu_tile_pipeline_u8_queue();
    std::optional<GpuVramProbeResult> vram_probe;
    if (budget_mb > 0 && !(request.jobs_explicit && requested_workers == 1)) {
        constexpr double kMiB = 1024.0 * 1024.0;
        std::error_code bin_ec;
        const auto raw_bin_bytes = std::filesystem::file_size(bin_path, bin_ec);
        const size_t bin_bytes = bin_ec ? runner.model_total_size
                                        : static_cast<size_t>(raw_bin_bytes);
        std::error_code param_ec;
        const auto raw_param_bytes = std::filesystem::file_size(param_path, param_ec);
        const size_t param_bytes = param_ec ? size_t{0}
                                            : static_cast<size_t>(raw_param_bytes);

        const int est_tile_size = std::max(
            1, recommended_tile_size.value_or(config.tile_size));
        const int est_overlap = std::clamp(config.tile_overlap, 0, est_tile_size - 1);
        const int est_batch = std::max(2, config.batch_size);
        const double tile_side = static_cast<double>(est_tile_size) + 2.0 * est_overlap;
        // Mirrors ncnn_gpu_pipeline.cpp tile_working_set_bytes (RRDB 64ch fp16,
        // ~16 live blobs + tile input/output) plus per-engine unpacked weights
        // (~2x .bin) and per-layer Vulkan pipeline/descriptor/cache overhead
        // scaled by .param size.
        const double tile_ws_bytes =
            tile_side * tile_side * (64.0 * 2.0 * 16.0 + 3.0 * 2.0) *
            static_cast<double>(est_batch);
        const double worker_overhead_bytes =
            static_cast<double>(bin_bytes) * 2.0 +
            static_cast<double>(param_bytes) * 5120.0 +
            tile_ws_bytes;
        const size_t worker_overhead_mb = static_cast<size_t>(
            std::ceil(worker_overhead_bytes / kMiB));

        const GpuVramProbeConfig probe_cfg{
            .budget_mb = budget_mb,
            .worker_overhead_mb = worker_overhead_mb,
            .scale = scale,
            .est_tile_size = est_tile_size,
            .est_overlap = est_overlap,
            .banded_queue = banded_queue,
        };
        vram_probe = probe_gpu_vram_admission(tasks, probe_cfg);
        const GpuVramProbeResult& probe = *vram_probe;
        const size_t ceiling_mb = probe.ceiling_mb;
        const size_t peak_mb = probe.peak_mb;
        const size_t fit_peak_mb = probe.fit_peak_mb;
        const auto& peak_by_workers = probe.peak_by_workers;
        const size_t fit = probe.fit;

        if (!request.jobs_explicit) {
            const size_t auto_fit = select_gpu_auto_workers(GpuAutoWorkerConfig{
                .fit = fit,
                .budget_mb = budget_mb,
                .worker_overhead_mb = worker_overhead_mb,
                .param_bytes = param_bytes,
                .banded_queue = banded_queue,
            });
            requested_workers = auto_fit;
            const size_t auto_peak_mb =
                (auto_fit >= 1 && auto_fit <= 4 && peak_by_workers[auto_fit - 1] > 0)
                    ? peak_by_workers[auto_fit - 1]
                    : fit_peak_mb;
            LOG_INFO("Engine",
                     "Auto-selected jobs={} from VRAM budget {}MB (projected peak {}MB, multi-worker ceiling {}MB, per-worker overhead {}MB; use -j to override)",
                     auto_fit, budget_mb, auto_peak_mb, ceiling_mb, worker_overhead_mb);
        } else if (requested_workers > fit &&
                   (fit < tasks.size() || requested_workers > 4)) {
            if (peak_mb > ceiling_mb) {
                LOG_WARNING("Engine",
                            "jobs={} would overcommit VRAM (projected peak {}MB vs ceiling {}MB of {}MB budget), capping to {} workers",
                            requested_workers, peak_mb, ceiling_mb, budget_mb, fit);
            } else {
                LOG_INFO("Engine",
                         "Capping jobs={} to max {} concurrent GPU workers",
                         requested_workers, fit);
            }
            requested_workers = fit;
        }
    }
    size_t worker_count = std::min(requested_workers, tasks.size());

    // Spawns engine #0 plus `count`-1 workers with the existing degrade
    // semantics (VRAM exhaustion on worker N leaves 1..N-1 usable). Used for
    // the initial spawn and for each device-loss rebuild round.
    auto spawn_engines = [&](size_t count,
                             EngineInitResult first) -> std::vector<std::unique_ptr<Engine>> {
        std::vector<std::unique_ptr<Engine>> engines;
        engines.reserve(count);
        engines.push_back(std::move(first.engine));
        if (count > 1) {
            std::vector<EngineInitResult> init_results(count - 1);
            std::exception_ptr first_exc;
            std::mutex exc_mutex;
            {
                std::vector<std::jthread> init_threads;
                init_threads.reserve(count - 1);
                for (size_t i = 1; i < count; ++i) {
                    init_threads.emplace_back([&, i]() {
                        try {
                            init_results[i - 1] = init_engine(i);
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
            // Degrade to the engines that did come up instead of
            // failing the whole run: VRAM exhaustion on init of the
            // Nth engine leaves 1..N-1 perfectly usable.
            for (auto& init_result : init_results) {
                if (!init_result.engine) {
                    LOG_WARNING("Engine", "{}, continuing with {} workers",
                                init_result.error, engines.size());
                    break;
                }
                engines.push_back(std::move(init_result.engine));
            }
        }
        return engines;
    };

    std::vector<std::unique_ptr<Engine>> gpu_engines =
        spawn_engines(worker_count, std::move(primary));
    worker_count = gpu_engines.size();
    LOG_INFO("Engine", "GPU engine workers ready: {}", worker_count);

    // Same auto tile-size selection as the jobs<=1 path, except when 2+
    // concurrent u8_queue workers are active: keep the recommended tile size
    // when VRAM admission confirms headroom under the 70% ceiling, and step
    // down to 128 when budget is unknown or projected multi-worker peak
    // exceeds the ceiling.
    if (recommended_tile_size.has_value()) {
        const size_t ceiling_mb = vram_probe.has_value() ? vram_probe->ceiling_mb : size_t{0};
        const size_t projected_peak_mb =
            (vram_probe.has_value() && worker_count >= 1 &&
             worker_count <= vram_probe->peak_by_workers.size())
                ? vram_probe->peak_by_workers[worker_count - 1]
                : size_t{0};
        config.tile_size = select_gpu_multi_worker_tile_size(GpuMultiWorkerTileConfig{
            .recommended_tile_size = *recommended_tile_size,
            .min_tile_size = config.min_tile_size,
            .max_tile_size = config.max_tile_size,
            .worker_count = worker_count,
            .banded_queue = banded_queue,
            .budget_mb = budget_mb,
            .ceiling_mb = ceiling_mb,
            .projected_peak_mb = projected_peak_mb,
        });
        LOG_INFO("Engine", "Auto-selected tile size: {}", config.tile_size);
    }

    // Run one pipeline round over `pending`, collect the retryable failures,
    // and on device loss (phenotype A) tear down the process-global Vulkan
    // stack, rebuild the engines and re-run just the failed files. Errors
    // marked stalled (phenotype B, the submit watchdog) are final: the
    // engines are deliberately LEAKED (see below) and no retry is attempted.
    const int retry_budget = gpu_retry_budget_from_env();
    std::vector<std::pair<std::string, std::string>> pending(tasks.begin(), tasks.end());
    size_t total_saved = 0;
    bool any_stalled = false;
    for (int attempt = 0;; ++attempt) {
        std::vector<Engine*> engine_ptrs;
        engine_ptrs.reserve(gpu_engines.size());
        for (const auto& eng : gpu_engines) {
            engine_ptrs.push_back(eng.get());
        }
        std::vector<GpuTaskStatus> outcomes;
        std::vector<std::string> outcome_errors;
        total_saved += run_gpu_pipeline(
            runner, pending, engine_ptrs, &outcomes, &outcome_errors);

        std::vector<std::pair<std::string, std::string>> retryable;
        for (size_t i = 0; i < outcomes.size(); ++i) {
            if (outcomes[i] == GpuTaskStatus::FailedRetryable) {
                retryable.push_back(pending[i]);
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

        LOG_WARNING("Engine",
                    "GPU device-loss recovery: {} of {} file(s) failed with a "
                    "transient Vulkan error; attempt {}/{} — rebuilding the "
                    "GPU stack and re-running only those files",
                    retryable.size(), pending.size(), attempt + 1, retry_budget);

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
        auto rebuilt = init_engine(0);
        if (!rebuilt.engine) {
            LOG_WARNING("Engine",
                        "GPU engine rebuild failed ({}); giving up on the "
                        "remaining {} file(s)", rebuilt.error, retryable.size());
            emit_deferred_errors();
            break;
        }
        // Serialize recovery rounds onto a single engine so a freshly reset
        // Vulkan context isn't immediately saturated by concurrent workers.
        gpu_engines = spawn_engines(1, std::move(rebuilt));
        worker_count = gpu_engines.size();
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
        for (auto& eng : gpu_engines) {
            (void)eng.release();
        }
    }
    return total_saved;
}

}  // namespace upix::detail
