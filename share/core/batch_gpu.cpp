#include "core/batch_internal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/engine.hpp"
#include "utils/logger.hpp"

namespace upix::detail {

auto run_gpu_pipeline(
    BatchRunner& runner,
    std::span<const std::pair<std::string, std::string>> tasks,
    std::span<Engine* const> engines) -> size_t {
    if (engines.empty()) {
        return 0;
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
    std::vector<std::thread> prepare_threads;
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
                    // failure (error logged) — never enqueued.
                    continue;
                }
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

    std::vector<std::thread> engine_threads;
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

                auto processed = runner.infer_prepared_task(std::move(prepared.value()), eng);
                if (!processed.has_value()) {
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

    std::vector<std::thread> save_threads;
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

                if (runner.save_processed_task(std::move(processed.value()))) {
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

    std::vector<std::unique_ptr<Engine>> gpu_engines;
    gpu_engines.reserve(worker_count);
    gpu_engines.push_back(std::move(primary.engine));

    if (worker_count > 1) {
        std::vector<std::future<EngineInitResult>> init_futures;
        init_futures.reserve(worker_count - 1);
        for (size_t i = 1; i < worker_count; ++i) {
            init_futures.emplace_back(std::async(std::launch::async,
                                                 [&, i]() { return init_engine(i); }));
        }
        // Degrade to the engines that did come up instead of
        // failing the whole run: VRAM exhaustion on init of the
        // Nth engine leaves 1..N-1 perfectly usable.
        for (auto& init_future : init_futures) {
            auto init_result = init_future.get();
            if (!init_result.engine) {
                LOG_WARNING("Engine", "{}, continuing with {} workers",
                            init_result.error, gpu_engines.size());
                break;
            }
            gpu_engines.push_back(std::move(init_result.engine));
        }
    }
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

    std::vector<Engine*> engine_ptrs;
    engine_ptrs.reserve(gpu_engines.size());
    for (const auto& eng : gpu_engines) {
        engine_ptrs.push_back(eng.get());
    }
    return run_gpu_pipeline(runner, tasks, engine_ptrs);
}

}  // namespace upix::detail
