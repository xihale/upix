#include "core/batch_internal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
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
    std::vector<GpuTaskStatus>* outcomes) -> size_t {
    if (engines.empty()) {
        if (outcomes != nullptr) {
            outcomes->assign(tasks.size(), GpuTaskStatus::FailedPermanent);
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
    std::condition_variable prepared_cv;
    std::condition_variable processed_cv;
    constexpr auto kCancelPoll = std::chrono::milliseconds(50);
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
                if (runner.cancel.load()) {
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
                while ((prepared_queue.size() >= prepared_queue_limit ||
                        (prepared_queue_bytes > 0 &&
                         prepared_queue_bytes + task_bytes > kPreparedQueueByteCap)) &&
                       !runner.cancel.load()) {
                    prepared_cv.wait_for(lock, kCancelPoll);
                }
                if (runner.cancel.load()) {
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
                if (runner.cancel.load()) {
                    break;
                }
                std::optional<PreparedTask> prepared;
                {
                    std::unique_lock<std::mutex> lock(prepared_mutex);
                    while (prepared_queue.empty() && !prepare_done && !runner.cancel.load()) {
                        prepared_cv.wait_for(lock, kCancelPoll);
                    }
                    if ((prepared_queue.empty() && prepare_done) || runner.cancel.load()) {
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
                    continue;
                }

                const size_t task_bytes = processed.value().pixel_bytes;
                {
                    std::unique_lock<std::mutex> lock(processed_mutex);
                    while ((processed_queue.size() >= processed_queue_limit ||
                            (processed_queue_bytes > 0 &&
                             processed_queue_bytes + task_bytes > kProcessedQueueByteCap)) &&
                           !runner.cancel.load()) {
                        processed_cv.wait_for(lock, kCancelPoll);
                    }
                    if (runner.cancel.load()) {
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

    std::vector<std::jthread> save_threads;
    save_threads.reserve(kSaveWorkers);
    for (size_t i = 0; i < kSaveWorkers; ++i) {
        save_threads.emplace_back([&]() {
            while (true) {
                std::optional<ProcessedTask> processed;
                {
                    std::unique_lock<std::mutex> lock(processed_mutex);
                    while (processed_queue.empty() && !process_done && !runner.cancel.load()) {
                        processed_cv.wait_for(lock, kCancelPoll);
                    }
                    if ((processed_queue.empty() && process_done) || runner.cancel.load()) {
                        break;
                    }
                    processed_queue_bytes -= processed_queue.front().pixel_bytes;
                    processed = std::move(processed_queue.front());
                    processed_queue.pop_front();
                }
                processed_cv.notify_one();

                const size_t task_index = processed->task_index;
                if (runner.save_processed_task(std::move(processed.value()))) {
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

auto run_gpu_multi_engine_batch(
    BatchRunner& runner,
    ProcessingConfig& config,
    const BatchRequest& request,
    std::span<const std::pair<std::string, std::string>> tasks,
    const std::string& param_path,
    const std::string& bin_path) -> std::optional<size_t> {
    struct EngineInitResult {
        std::unique_ptr<Engine> engine;
        std::string error;
    };
    auto init_engine = [&](size_t i) -> EngineInitResult {
        auto engine = create_ncnn_engine();
        auto init_result = engine->initialize(DeviceType::GPU_VULKAN);
        if (!init_result.has_value()) {
            return {nullptr, std::format("Failed to initialize GPU engine #{}", i)};
        }
        auto load_result = engine->load_model(param_path, bin_path);
        if (!load_result.has_value()) {
            return {nullptr, std::format(
                "Failed to load model into GPU engine #{}: {}",
                i, load_result.error().message)};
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

    size_t requested_workers = static_cast<size_t>(std::max(1, request.jobs));
    // Admission control (applies to explicit -j too — an
    // overcommitted worker count fails mid-run when concurrent
    // full-output buffers exhaust VRAM, which is far worse than
    // running with fewer workers): with W workers the peak
    // device memory is roughly the sum of the W largest images'
    // full-output buffers (LPT order starts the biggest first).
    // Pick the largest W ≤ 4 whose projected peak fits 90% of
    // the heap budget; the per-image OOM ladder covers estimate
    // errors.
    const size_t budget_mb = primary.engine->get_device_memory_budget_mb();
    const int scale = primary.engine->get_scale_factor();
    if (budget_mb > 0) {
        std::vector<size_t> needs_mb;
        needs_mb.reserve(tasks.size());
        for (const auto& t : tasks) {
            const auto [w, h] = sniff_image_dimensions(t.first);
            if (w == 0 || h == 0) continue;
            // float accumulator + weight map + u8 staging:
            // ~20 B per output pixel (C=3), 5% headroom.
            const double out_px = static_cast<double>(w) * h * scale * scale;
            needs_mb.push_back(static_cast<size_t>(out_px * 21.0 / (1024.0 * 1024.0)));
        }
        std::sort(needs_mb.rbegin(), needs_mb.rend());
        size_t peak_mb = 0;
        size_t fit = 1;
        for (size_t w = 0; w < needs_mb.size() && w < 4; ++w) {
            peak_mb += needs_mb[w];
            if (peak_mb > budget_mb * 9 / 10) break;
            fit = w + 1;
        }
        if (!request.jobs_explicit) {
            requested_workers = fit;
            LOG_INFO("Engine",
                     "Auto-selected jobs={} from VRAM budget {}MB (projected peak {}MB with 4 workers; use -j to override)",
                     fit, budget_mb, peak_mb);
        } else if (requested_workers > fit) {
            LOG_WARNING("Engine",
                        "jobs={} would overcommit VRAM (projected peak {}MB vs budget {}MB), capping to {} workers",
                        requested_workers, peak_mb, budget_mb, fit);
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

    // Same auto tile-size selection as the jobs<=1 path: without
    // this, jobs>1 silently used the CLI default (256) while
    // jobs=1 used the engine recommendation, so the tile grid —
    // and therefore the output — depended on --jobs.
    if (request.recommend_tile_size) {
        config.tile_size = std::clamp(
            gpu_engines[0]->get_recommended_tile_size(),
            config.min_tile_size, config.max_tile_size);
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
        total_saved += run_gpu_pipeline(runner, pending, engine_ptrs, &outcomes);

        std::vector<std::pair<std::string, std::string>> retryable;
        for (size_t i = 0; i < outcomes.size(); ++i) {
            if (outcomes[i] == GpuTaskStatus::FailedRetryable) {
                retryable.push_back(pending[i]);
            } else if (outcomes[i] == GpuTaskStatus::FailedStalled) {
                any_stalled = true;
            }
        }

        if (retryable.empty() || any_stalled || runner.cancel.load() ||
            attempt >= retry_budget) {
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
            break;
        }
        auto rebuilt = init_engine(0);
        if (!rebuilt.engine) {
            LOG_WARNING("Engine",
                        "GPU engine rebuild failed ({}); giving up on the "
                        "remaining {} file(s)", rebuilt.error, retryable.size());
            break;
        }
        gpu_engines = spawn_engines(worker_count, std::move(rebuilt));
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
