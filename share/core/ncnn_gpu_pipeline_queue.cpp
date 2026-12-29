// GPU u8-queue tile-processing pipeline (multi-task concurrent scheduling).
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "band_geometry.hpp"
#include "tta.hpp"
#include "utils/logger.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>
#include <expected>

namespace upix {

#if NCNN_VULKAN
namespace detail {

// Bands flushed per chunk: either a direct-staging VkMat (integrated UMA GPUs)
// or a host download scratch Mat (discrete GPUs) + where they land.
// Whole-frame tasks memcpy into their output buffer; streaming tasks hand the
// finalized band to their row-band sink.
struct BandFlushCopy {
    ncnn::VkMat staging;                       // direct-staging path (integrated UMA GPUs)
    ncnn::Mat scratch;                         // DMA download path (discrete GPUs)
    uint8_t* dst = nullptr;                    // whole-frame path
    const GPUTileTaskU8* sink_task = nullptr;  // streaming path
    int sink_row0 = 0;
    int sink_rows = 0;
    size_t bytes = 0;
};

struct PublishJob {
    std::vector<BandFlushCopy> band_flush_copies;
    std::vector<int> submitted_tiles;
    std::vector<std::pair<uint32_t, uint32_t>> last_tile_xy;
};

static auto publish_band_copies(std::vector<BandFlushCopy>& copies) -> std::expected<void, EngineError> {
    for (auto& copy : copies) {
        const uint8_t* src_bytes = nullptr;
        const bool is_direct_staging = !copy.staging.empty();
        if (is_direct_staging) {
            if (copy.staging.data == nullptr || copy.staging.mapped_ptr() == nullptr) {
                return std::unexpected(EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 queue band staging"});
            }
            copy.staging.allocator->invalidate(copy.staging.data);
            src_bytes = static_cast<const uint8_t*>(copy.staging.mapped_ptr());
        } else {
            if (copy.scratch.data == nullptr) {
                return std::unexpected(EngineError{kErrOutOfMemory, "out of host memory for u8 queue band scratch"});
            }
            src_bytes = static_cast<const uint8_t*>(copy.scratch.data);
        }
        if (copy.dst != nullptr) {
            std::memcpy(copy.dst, src_bytes, copy.bytes);
        } else if (copy.sink_task != nullptr) {
            try {
                copy.sink_task->row_band_sink(copy.sink_row0, copy.sink_rows, src_bytes);
            } catch (const std::exception& e) {
                return std::unexpected(EngineError{1,
                    std::format("output sink failed: {}", e.what())});
            } catch (...) {
                return std::unexpected(EngineError{1,
                    "output sink failed (unknown exception)"});
            }
        }
        if (is_direct_staging) {
            copy.staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
            copy.staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
        }
    }
    return {};
}

// Reusable ordered host publisher pooled per NCNNEngineImpl: offloads memcpy /
// row_band_sink and progress_callback off the Vulkan recording thread while
// preserving strict band order, synchronizing at the end of every queue call
// without tearing down and respawning the worker thread between images.
class PooledHostPublisher {
public:
    PooledHostPublisher() = default;
    ~PooledHostPublisher() { shutdown(); }

    PooledHostPublisher(const PooledHostPublisher&) = delete;
    PooledHostPublisher& operator=(const PooledHostPublisher&) = delete;

    void begin_call(std::function<void(const PublishJob&)> progress_fn) {
        std::lock_guard<std::mutex> lock(mutex_);
        progress_fn_ = std::move(progress_fn);
        call_cancelled_ = false;
        error_.reset();
        uncaught_exc_ = nullptr;
        has_error_.store(false, std::memory_order_release);
    }

    void enqueue(PublishJob job) {
        ensure_started();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

    auto check_error() -> std::optional<EngineError> {
        if (!has_error_.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        return error_;
    }

    // Reclaim completed staging VkMats on the main thread so
    // VkStagingAllocator::fastFree() never races with fastMalloc().
    void reclaim_retired_staging() {
        std::vector<ncnn::VkMat> to_release;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            to_release.swap(retired_staging_);
        }
    }

    std::vector<ncnn::VkMat> take_retired_staging() {
        std::vector<ncnn::VkMat> out;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            out.swap(retired_staging_);
        }
        return out;
    }

    auto finish_call() -> std::optional<EngineError> {
        std::optional<EngineError> err;
        std::exception_ptr exc;
        std::vector<ncnn::VkMat> to_release;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            done_cv_.wait(lock, [&] { return queue_.empty() && !worker_busy_; });
            to_release.swap(retired_staging_);
            progress_fn_ = {};
            err = std::move(error_);
            error_.reset();
            exc = uncaught_exc_;
            uncaught_exc_ = nullptr;
            has_error_.store(false, std::memory_order_release);
        }
        to_release.clear();
        if (err.has_value()) {
            return err;
        }
        if (exc) {
            std::rethrow_exception(exc);
        }
        return std::nullopt;
    }

    void cancel_call() {
        std::deque<PublishJob> cancelled_jobs;
        std::vector<ncnn::VkMat> to_release;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            call_cancelled_ = true;
            cancelled_jobs.swap(queue_);
            done_cv_.wait(lock, [&] { return queue_.empty() && !worker_busy_; });
            to_release.swap(retired_staging_);
            progress_fn_ = {};
            error_.reset();
            uncaught_exc_ = nullptr;
            has_error_.store(false, std::memory_order_release);
        }
        cancelled_jobs.clear();
        to_release.clear();
    }

    void detach_for_leak() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            call_cancelled_ = true;
            shutdown_requested_ = true;
            queue_.clear();
            progress_fn_ = {};
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.detach();
        }
    }

    void shutdown() {
        if (worker_.joinable()) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                call_cancelled_ = true;
                shutdown_requested_ = true;
                queue_.clear();
            }
            cv_.notify_all();
            worker_.join();
        }
    }

private:
    void ensure_started() {
        if (worker_.joinable()) {
            return;
        }
        worker_ = std::jthread([this]() { run(); });
    }

    void run() {
        while (true) {
            PublishJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&] { return shutdown_requested_ || !queue_.empty(); });
                if (shutdown_requested_) {
                    queue_.clear();
                    done_cv_.notify_all();
                    return;
                }
                if (queue_.empty()) {
                    continue;
                }
                job = std::move(queue_.front());
                queue_.pop_front();
                worker_busy_ = true;
            }
            if (!has_error_.load(std::memory_order_acquire)) {
                bool cancelled = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    cancelled = call_cancelled_;
                }
                if (!cancelled) {
                    if (!job.band_flush_copies.empty()) {
                        if (auto published = publish_band_copies(job.band_flush_copies);
                            !published.has_value()) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (!error_.has_value()) {
                                error_ = published.error();
                            }
                            has_error_.store(true, std::memory_order_release);
                        }
                    }
                    if (!has_error_.load(std::memory_order_acquire)) {
                        try {
                            if (progress_fn_) {
                                progress_fn_(job);
                            }
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (!uncaught_exc_) {
                                uncaught_exc_ = std::current_exception();
                            }
                            has_error_.store(true, std::memory_order_release);
                        }
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& copy : job.band_flush_copies) {
                    if (!copy.staging.empty()) {
                        retired_staging_.push_back(std::move(copy.staging));
                    }
                }
                worker_busy_ = false;
                if (queue_.empty()) {
                    done_cv_.notify_all();
                }
            }
        }
    }

    std::function<void(const PublishJob&)> progress_fn_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::deque<PublishJob> queue_;
    std::vector<ncnn::VkMat> retired_staging_;
    bool worker_busy_ = false;
    bool call_cancelled_ = false;
    bool shutdown_requested_ = false;
    std::atomic<bool> has_error_{false};
    std::optional<EngineError> error_;
    std::exception_ptr uncaught_exc_;
    std::jthread worker_;
};

struct U8QueueRuntimeState {
    // Command buffers are declared BEFORE watchdog_submitter so
    // ~WatchdogSubmitter() always joins its FIFO worker thread before any
    // VkCompute is destroyed.
    std::unique_ptr<ncnn::VkCompute> init_cmd;
    std::array<std::unique_ptr<ncnn::VkCompute>, 2> chunk_cmds;
    WatchdogSubmitter watchdog_submitter;
    PooledHostPublisher host_publisher;

    U8QueueRuntimeState() : watchdog_submitter(1) {}
};

void U8QueueRuntimeStateDeleter::operator()(U8QueueRuntimeState* ptr) const noexcept {
    delete ptr;
}

} // namespace detail

void NCNNEngineImpl::teardown_u8_queue_runtime_state() {
    u8_queue_runtime_.reset();
}
#endif

auto NCNNEngineImpl::process_tiles_gpu_u8_queue(
    const std::vector<GPUTileTaskU8>& tasks, const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
#if NCNN_VULKAN
        if (tasks.empty()) {
            return {};
        }
        if (!supports_gpu_tile_pipeline_u8_queue()) {
            return Engine::process_tiles_gpu_u8_queue(tasks, cancel_flag);
        }
        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        // TEST-ONLY (UPIX_TEST_INJECT_SUBMIT_STALL=1, default off): fail at
        // dispatch so the caller falls back to the legacy whole-image u8
        // tier, where the submit-thread stall injection lives (see
        // ncnn_gpu_pipeline_u8.cpp). Deliberately not marked transient/OOM:
        // the fallback must look like an ordinary capability failure.
        if (const char* inject = std::getenv("UPIX_TEST_INJECT_SUBMIT_STALL");
            inject != nullptr && inject[0] == '1') {
            return std::unexpected(EngineError{206,
                "injected queue dispatch failure (test-only "
                "UPIX_TEST_INJECT_SUBMIT_STALL)"});
        }

        struct QueueTaskState {
            const GPUTileTaskU8* task = nullptr;
            size_t task_index = 0;
            int out_width = 0;
            int out_height = 0;
            size_t out_total = 0;
            size_t out_total_pixels = 0;
            // Row-band state (same scheme as the float pipeline): bands
            // complete in layout order per task; slots cycle clear -> blend ->
            // quantize -> download and are then reused.
            struct BandSlot {
                int band = -1;
                bool needs_clear = false;  // set after flush; cleared in the next claiming chunk
                uint8_t inflight_slot_mask = 0;  // 2-bit bitmask of chunk slots (bit 0 / bit 1) touching this slot
                ncnn::VkMat acc;
                ncnn::VkMat weight;
                ncnn::VkMat u8; // quantized words for the band (device-local when !direct_staging)
            };
            int band_rows = 0;
            int band_count = 0;
            int max_band_span = 1;
            int band_acc_elems = 0;
            int band_weight_elems = 0;
            int band_u8_words = 0;
            size_t band_ring_slots = 1;
            int next_band_to_flush = 0;
            std::vector<int> band_last_region;
            std::vector<BandSlot> band_slots;
            ncnn::VkMat in_gpu_full;
            size_t region_cursor = 0;
            ProcessingProgress progress;
        };

        std::vector<QueueTaskState> states;
        states.reserve(tasks.size());
        std::vector<std::vector<detail::TilePadInfo>> task_pad_infos;
        task_pad_infos.reserve(tasks.size());
        size_t total_tiles = 0;
        for (const auto& task : tasks) {
            if (task.input_data == nullptr ||
                (task.output_data == nullptr && !task.row_band_sink) ||
                task.regions == nullptr) {
                return std::unexpected(EngineError{205, "GPU queue task has null buffers"});
            }
            if (task.channels <= 0 || task.input_width <= 0 || task.input_height <= 0) {
                return std::unexpected(EngineError{202, "Invalid input dimensions"});
            }

            QueueTaskState state;
            state.task = &task;
            state.task_index = states.size();
            state.out_width = task.input_width * scale_factor_;
            state.out_height = task.input_height * scale_factor_;
            state.out_total = static_cast<size_t>(state.out_width) *
                              static_cast<size_t>(state.out_height) *
                              static_cast<size_t>(task.channels);
            state.out_total_pixels =
                static_cast<size_t>(state.out_width) * static_cast<size_t>(state.out_height);
            if (state.out_total > static_cast<size_t>(std::numeric_limits<int>::max()) ||
                state.out_total_pixels > static_cast<size_t>(std::numeric_limits<int>::max())) {
                return std::unexpected(EngineError{203, "Output image too large for Vulkan tile pipeline"});
            }

            // Band metadata (from band_geometry.hpp, shared with the host
            // pipeline and the float GPU pipeline).
            const auto band_geo = band_geometry::compute(*task.regions, scale_factor_,
                                                         task.config, state.out_height);
            state.band_rows = band_geo.band_rows;
            state.band_count = band_geo.band_count;
            state.band_last_region = band_geo.last_region;
            state.max_band_span = band_geo.max_band_span;
            // Chunks submit through a single FIFO WatchdogSubmitter worker, so
            // cross-chunk band-slot overlap cannot occur and 1x band_geo.ring_slots
            // suffices for both single-task and multi-task runs. Accounted for in
            // the OOM preflight below.
            state.band_ring_slots = detail::u8_queue_band_ring_slots(
                tasks.size(), band_geo.ring_slots, state.band_count);
            state.next_band_to_flush = 0;

            state.progress.total_tiles = static_cast<int>(task.regions->size());
            state.progress.completed_tiles = 0;
            states.emplace_back(std::move(state));

            total_tiles += task.regions->size();
            std::vector<detail::TilePadInfo> pad_infos;
            pad_infos.reserve(task.regions->size());
            for (const auto& region : *task.regions) {
                pad_infos.emplace_back(detail::compute_tile_pad(
                    region, task.input_width, task.input_height,
                    task.config.overlap, scale_factor_, model_prepadding_));
            }
            task_pad_infos.emplace_back(std::move(pad_infos));
        }
        if (total_tiles == 0) {
            // Nothing to process: the other tile pipelines normalize an empty
            // accumulator, so they hand back a black frame. Returning success
            // with the caller's output buffer untouched published uninitialized
            // memory as a valid image instead.
            for (const auto& state : states) {
                if (state.task->output_data != nullptr) {
                    std::memset(state.task->output_data, 0, state.out_total);
                } else if (state.task->row_band_sink) {
                    // Streaming task: no region touched any band, so every
                    // row is unweighted — hand the sink the zeroed bands the
                    // frame buffer would have received.
                    const size_t row_bytes =
                        static_cast<size_t>(state.out_width) *
                        static_cast<size_t>(state.task->channels);
                    const int rows_per_band = std::min(state.band_rows, state.out_height);
                    std::vector<uint8_t> zeros(row_bytes * static_cast<size_t>(rows_per_band), 0);
                    for (int y = 0; y < state.out_height; y += rows_per_band) {
                        try {
                            state.task->row_band_sink(
                                y, std::min(rows_per_band, state.out_height - y), zeros.data());
                        } catch (const std::exception& e) {
                            return std::unexpected(EngineError{1,
                                std::format("output sink failed: {}", e.what())});
                        } catch (...) {
                            return std::unexpected(EngineError{1,
                                "output sink failed (unknown exception)"});
                        }
                    }
                }
            }
            return {};
        }

        const bool direct_staging = detail::use_direct_staging(vkdev_);

        // OOM preflight: band accumulator ring + weight maps + u8 staging +
        // the u8 input upload summed over tasks, plus the shared per-tile
        // working set counted once (max across tasks).
        // Nothing has been allocated yet — a refusal here is free.
        size_t staging_pass_bytes = 0;
        detail::U8QueueVramBudget preflight_vram;
        for (size_t i = 0; i < tasks.size(); ++i) {
            const auto& task = tasks[i];
            auto& state = states[i];
            const int max_band_rows = std::min(state.band_rows, state.out_height);
            state.band_acc_elems = max_band_rows * state.out_width * task.channels;
            state.band_weight_elems = max_band_rows * state.out_width;
            state.band_u8_words = (state.band_acc_elems + 3) / 4;
            const size_t in_total =
                static_cast<size_t>(task.input_width) * static_cast<size_t>(task.input_height) *
                static_cast<size_t>(task.channels);
            staging_pass_bytes +=
                ((in_total + 3u) & ~size_t(3u)) +
                static_cast<size_t>(state.band_u8_words) * 4u;
            const size_t band_u8_resident_words = direct_staging ? 0u : static_cast<size_t>(state.band_u8_words);
            const size_t task_resident_bytes =
                state.band_ring_slots *
                    (static_cast<size_t>(state.band_acc_elems) + static_cast<size_t>(state.band_weight_elems) +
                     band_u8_resident_words) *
                    4 +
                in_total;
            preflight_vram.add_task(task_resident_bytes,
                                    detail::tile_working_set_bytes(task.config, task.channels, model_prepadding_));
        }
        const size_t total_need_bytes = preflight_vram.total_bytes();
        if (auto oom = detail::check_gpu_memory_budget(*this, total_need_bytes, "u8 queue pipeline")) {
            return std::unexpected(*oom);
        }

        detail::VkPipelineContext vk_ctx{vkdev_, net_->opt, staging_pass_bytes};
        detail::VkPipelineContext slot_vk_ctx[2]{
            {vkdev_, net_->opt, staging_pass_bytes},
            {vkdev_, net_->opt, staging_pass_bytes},
        };
        struct StagingErrorGuard {
            detail::VkAllocGuard& guard;
            detail::VkAllocGuard& slot0_guard;
            detail::VkAllocGuard& slot1_guard;
            std::unique_ptr<detail::U8QueueRuntimeState, detail::U8QueueRuntimeStateDeleter>& runtime;
            bool committed = false;
            ~StagingErrorGuard() {
                if (!committed) {
                    guard.force_clear_staging = true;
                    slot0_guard.force_clear_staging = true;
                    slot1_guard.force_clear_staging = true;
                    // Discard any partially recorded / unsubmitted command buffers
                    // on abnormal exit (PendingSlotsGuard has already drained all
                    // in-flight submits or leaked the runtime on watchdog stall).
                    if (runtime) {
                        runtime->init_cmd.reset();
                        runtime->chunk_cmds[0].reset();
                        runtime->chunk_cmds[1].reset();
                    }
                }
            }
        } staging_error_guard{vk_ctx.alloc_guard, slot_vk_ctx[0].alloc_guard, slot_vk_ctx[1].alloc_guard,
                              u8_queue_runtime_};
        ncnn::VkAllocator* blob_vkallocator = vk_ctx.blob;
        ncnn::VkAllocator* staging_vkallocator = vk_ctx.staging;
        ncnn::Option& opt = vk_ctx.opt;

        if (!u8_queue_runtime_) {
            u8_queue_runtime_.reset(new detail::U8QueueRuntimeState());
        }
        detail::U8QueueRuntimeState* runtime = u8_queue_runtime_.get();

        for (auto& state : states) {
            state.band_slots.resize(state.band_ring_slots);
            for (auto& slot : state.band_slots) {
                slot.acc.create(state.band_acc_elems, 4u, blob_vkallocator);
                slot.weight.create(state.band_weight_elems, 4u, blob_vkallocator);
                if (!direct_staging) {
                    // u8 band staging as uint32 words: whole-word stores in the
                    // quantize kernel never cross the allocation or the
                    // descriptor range.
                    slot.u8.create(state.band_u8_words, 4u, blob_vkallocator);
                }
                if (auto oom = detail::check_vkmat_allocated(slot.acc, "u8 queue band output accumulator")) {
                    return std::unexpected(*oom);
                }
                if (auto oom = detail::check_vkmat_allocated(slot.weight, "u8 queue band weight map")) {
                    return std::unexpected(*oom);
                }
                if (!direct_staging) {
                    if (auto oom = detail::check_vkmat_allocated(slot.u8, "u8 queue band output staging")) {
                        return std::unexpected(*oom);
                    }
                }
            }
        }

        // Double-buffered per-call chunk slot state; command buffers,
        // WatchdogSubmitter, and PooledHostPublisher live in u8_queue_runtime_.
        struct ChunkSlot {
            std::vector<ncnn::VkMat> keepalive;
            std::vector<ncnn::VkMat> in_chw_pool;
            std::vector<ncnn::VkMat> in_chw_used;
            std::vector<detail::BandFlushCopy> band_flush_copies;
            std::vector<int> submitted_tiles;
            std::vector<std::pair<uint32_t, uint32_t>> last_tile_xy;
            bool all_tiles_scheduled = false;
            bool pending = false;
            std::future<int> pending_future;
        };
        std::vector<ncnn::VkMat> u8_upload_staging;
        bool init_pending = false;
        std::future<int> init_future;

        ChunkSlot chunk_slots[2];

        runtime->host_publisher.begin_call([&states](const detail::PublishJob& job) {
            const size_t n = std::min(states.size(), job.submitted_tiles.size());
            for (size_t i = 0; i < n; ++i) {
                const int completed = job.submitted_tiles[i];
                if (completed <= 0) {
                    continue;
                }
                auto& state = states[i];
                state.progress.completed_tiles += completed;
                if (state.progress.completed_tiles > state.progress.total_tiles) {
                    state.progress.completed_tiles = state.progress.total_tiles;
                }
                state.progress.current_tile_x = job.last_tile_xy[i].first;
                state.progress.current_tile_y = job.last_tile_xy[i].second;
                if (state.task->progress_callback) {
                    state.task->progress_callback(state.progress);
                }
            }
        });

        struct HostPublisherCallGuard {
            detail::U8QueueRuntimeState*& runtime_ref;
            bool finished = false;
            ~HostPublisherCallGuard() {
                if (!finished && runtime_ref != nullptr) {
                    runtime_ref->host_publisher.cancel_call();
                }
            }
        } host_publisher_guard{runtime};

        auto leak_queue_resources = [&](std::unique_ptr<ncnn::VkCompute> hung_cmd,
                                        std::vector<ncnn::VkMat> extra_mats) {
            struct StalledQueueContext {
                std::unique_ptr<detail::U8QueueRuntimeState, detail::U8QueueRuntimeStateDeleter> runtime;
                std::vector<std::unique_ptr<ncnn::VkCompute>> cmds;
                std::vector<ncnn::VkMat> mats;
            };
            auto* leaked = new StalledQueueContext();
            if (hung_cmd) {
                leaked->cmds.push_back(std::move(hung_cmd));
            }
            leaked->mats = std::move(extra_mats);
            init_pending = false;
            for (auto& m : u8_upload_staging) {
                leaked->mats.push_back(std::move(m));
            }
            u8_upload_staging.clear();
            for (auto& cs : chunk_slots) {
                cs.pending = false;
                for (auto& m : cs.keepalive) leaked->mats.push_back(std::move(m));
                for (auto& m : cs.in_chw_pool) leaked->mats.push_back(std::move(m));
                for (auto& m : cs.in_chw_used) leaked->mats.push_back(std::move(m));
                for (auto& copy : cs.band_flush_copies) {
                    if (!copy.staging.empty()) {
                        leaked->mats.push_back(std::move(copy.staging));
                    }
                }
                cs.keepalive.clear();
                cs.in_chw_pool.clear();
                cs.in_chw_used.clear();
                cs.band_flush_copies.clear();
            }
            for (auto& st : states) {
                leaked->mats.push_back(std::move(st.in_gpu_full));
                for (auto& slot : st.band_slots) {
                    leaked->mats.push_back(std::move(slot.acc));
                    leaked->mats.push_back(std::move(slot.weight));
                    if (!slot.u8.empty()) {
                        leaked->mats.push_back(std::move(slot.u8));
                    }
                }
            }
            if (u8_queue_runtime_) {
                // Drain/cancel any in-flight host publish job before stack-local
                // states unwind, then detach and leak the entire pooled runtime
                // (WatchdogSubmitter, PooledHostPublisher, init_cmd, chunk_cmds),
                // leaving the engine slot empty.
                u8_queue_runtime_->host_publisher.cancel_call();
                for (auto& m : u8_queue_runtime_->host_publisher.take_retired_staging()) {
                    leaked->mats.push_back(std::move(m));
                }
                u8_queue_runtime_->host_publisher.detach_for_leak();
                leaked->runtime = std::move(u8_queue_runtime_);
            }
            runtime = nullptr;
            host_publisher_guard.finished = true;
            vk_ctx.disarm();
            slot_vk_ctx[0].disarm();
            slot_vk_ctx[1].disarm();
        };

        size_t last_submitted_slot = 1;
        auto drain_pending_slots = [&]() -> std::optional<EngineError> {
            if (runtime == nullptr) {
                return std::nullopt;
            }
            if (init_pending) {
                auto wait_res = runtime->watchdog_submitter.wait_inflight(init_future);
                if (!wait_res.has_value()) {
                    leak_queue_resources({}, {});
                    return wait_res.error();
                }
                init_pending = false;
                u8_upload_staging.clear();
                if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
                    runtime->init_cmd.reset();
                }
            }
            // Drain older submitted slot first so watchdog timeout applies per-slot.
            for (size_t offset = 1; offset <= 2; ++offset) {
                ChunkSlot& slot = chunk_slots[(last_submitted_slot + offset) & 1];
                if (!slot.pending) {
                    continue;
                }
                auto wait_res = runtime->watchdog_submitter.wait_inflight(slot.pending_future);
                if (!wait_res.has_value()) {
                    leak_queue_resources({}, {});
                    return wait_res.error();
                }
                slot.pending = false;
            }
            return std::nullopt;
        };

        // Declared AFTER chunk_slots and host_publisher_guard so any unwinding
        // exit drains every pending GPU submit via bounded wait_inflight()
        // (+ leak on timeout) before host_publisher_guard cancels or any VkMat
        // is destroyed.
        struct PendingSlotsGuard {
            decltype(drain_pending_slots)& drain;
            ~PendingSlotsGuard() { (void)drain(); }
        } pending_slots_guard{drain_pending_slots};

        auto fail_with_drain = [&](EngineError err) -> std::expected<void, EngineError> {
            auto stall = drain_pending_slots();
            if (runtime != nullptr) {
                runtime->host_publisher.cancel_call();
                host_publisher_guard.finished = true;
            }
            if (stall) {
                return std::unexpected(*stall);
            }
            return std::unexpected(std::move(err));
        };

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        // ---- TEMP PERF INSTRUMENTATION (remove after measuring) ----
        const bool cs_perf = std::getenv("UPIX_PIPELINE_TIMER") != nullptr;
        double perf_record_ms = 0.0, perf_submit_ms = 0.0;
        long perf_submits = 0;
        long perf_tiles_total = static_cast<long>(total_tiles);
        auto perf_t0 = std::chrono::steady_clock::now();
        // ---- END TEMP ----

        // Coalesce initial band-slot clears and whole-image u8 input uploads
        // into an async init_cmd that overlaps with Chunk 0 CPU recording and
        // is awaited before Chunk 0 submits so in_gpu_full is ready before any
        // tile chunk executes.
        {
            if (!runtime->init_cmd) {
                runtime->init_cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& init_cmd = *runtime->init_cmd;
            for (auto& state : states) {
                for (auto& slot : state.band_slots) {
                    detail::record_clear_acc_weight(
                        init_cmd, clear_output_pipeline_.get(),
                        slot.acc, state.band_acc_elems,
                        slot.weight, state.band_weight_elems);
                    slot.needs_clear = false;
                }
            }

            for (auto& state : states) {
                const size_t in_total = static_cast<size_t>(state.task->input_width) *
                                        static_cast<size_t>(state.task->input_height) *
                                        static_cast<size_t>(state.task->channels);
                if (in_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
                    return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
                }
                if (!detail::stage_u8_input(init_cmd, staging_vkallocator,
                                            state.task->input_data, in_total,
                                            opt, state.in_gpu_full, u8_upload_staging)) {
                    return std::unexpected(EngineError{212, "Vulkan u8 input upload failed (staging)"});
                }
            }

            init_future = runtime->watchdog_submitter.submit_async(init_cmd);
            init_pending = true;
            if (cs_perf) {
                perf_submits++;
            }
        }

        // Decouple per-submit tile batch size from states.size() while keeping
        // per-VkCompute command buffers lean (~1400 layer dispatches, ~512K input
        // pixels, and <=25% of VRAM budget) so deep-graph models (x4plus,
        // RealPLKSR) and large tiles (>=256) submit Chunk 0 promptly and avoid
        // command-buffer bloat while preserving full double-buffered overlap.
        size_t max_keepalive_per_tile = 1;
        size_t max_tile_in_pixels = 1;
        bool any_tta = false;
        for (const auto& task : tasks) {
            if (task.config.tta_mode) {
                any_tta = true;
            }
            const size_t t_in = static_cast<size_t>(task.config.tile_size) +
                                2u * static_cast<size_t>(std::max(0, task.config.overlap)) +
                                2u * static_cast<size_t>(std::max(0, model_prepadding_));
            const size_t t_out = t_in * static_cast<size_t>(std::max(1, scale_factor_));
            const size_t in_px = t_in * t_in;
            const size_t in_buf_mult = task.config.tta_mode ? size_t{2} : size_t{1};
            // Under TTA, each tile retains only one per-tile scratch accumulator
            // (tta_tile_acc) instead of 8 out_gpu outputs.
            const size_t tile_bytes =
                (in_px * in_buf_mult + t_out * t_out) * static_cast<size_t>(task.channels) * in_elemsize;
            const size_t pixel_scale = task.config.tta_mode ? size_t{2} : size_t{1};
            max_keepalive_per_tile = std::max(max_keepalive_per_tile, tile_bytes);
            max_tile_in_pixels = std::max(max_tile_in_pixels, in_px * pixel_scale);
        }
        const size_t avail_mb = get_device_memory_budget_mb();
        const size_t layer_count = std::max<size_t>(1, net_->layers().size());
        const size_t adaptive_cap =
            detail::compute_gpu_chunk_submit_budget(max_keepalive_per_tile, max_tile_in_pixels, avail_mb, layer_count,
                                                    any_tta, static_cast<size_t>(tta::kNumTransforms));
        const size_t submit_budget = any_tta
            ? adaptive_cap
            : std::max<size_t>(adaptive_cap, std::min<size_t>(states.size(), 16));

        const detail::NetIoIndexes net_io = detail::resolve_net_io_indexes(*net_);

        auto blend_tile_into_bands = [&](ncnn::VkCompute& cmd, QueueTaskState& state, const TileRegion& region,
                                         const ncnn::VkMat& src_gpu,
                                         detail::BlendTileParams blend_params) -> std::expected<void, EngineError> {
            // Blend into every band the tile's output rect intersects. The
            // shader's out_x/out_y/out_w/out_h stay absolute (they drive the
            // weight ramps); dst_row0/y_start/clipped_h clip to the band window.
            const int first_band =
                band_geometry::first_band(region.y, scale_factor_, state.band_rows);
            const int last_band =
                band_geometry::last_band(region.y, region.height, scale_factor_, state.band_rows);
            for (int b = first_band; b <= last_band; ++b) {
                QueueTaskState::BandSlot& slot =
                    state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                if (slot.band != b) {
                    return std::unexpected(
                        EngineError{206, "u8 queue band slot not claimed before blend"});
                }

                const int clip_y0 = b * state.band_rows;
                blend_params.dst_row0 = clip_y0;
                blend_params.clip_y0 = clip_y0;
                blend_params.clip_y1 = std::min((b + 1) * state.band_rows, state.out_height);
                detail::record_blend_tile(cmd, blend_tile_pipeline_.get(), src_gpu, slot.acc, slot.weight,
                                          blend_params);
            }
            return {};
        };

        auto record_tile_outputs = [&](ncnn::VkCompute& cmd, const detail::VkPipelineContext& slot_ctx,
                                       QueueTaskState& state, const TileRegion& region,
                                       const detail::TilePadInfo& pad_info, ncnn::VkMat& in_gpu_chw,
                                       std::vector<ncnn::VkMat>& batch_output_keepalive, int transform_id = 0,
                                       float weight_scale = 1.0f) -> std::expected<void, EngineError> {
            auto extracted = detail::extract_tile_for_blend(*net_, vkdev_, cmd, slot_ctx, net_io, in_gpu_chw, region,
                                                            pad_info, state.task->channels, state.out_width,
                                                            state.out_height, state.task->config.overlap, scale_factor_,
                                                            transform_id, weight_scale, &batch_output_keepalive);
            if (!extracted.has_value()) {
                return std::unexpected(extracted.error());
            }
            ncnn::VkMat out_gpu = std::move(extracted->out_gpu);
            if (auto blended = blend_tile_into_bands(cmd, state, region, out_gpu, extracted->blend_params);
                !blended.has_value()) {
                return std::unexpected(blended.error());
            }

            batch_output_keepalive.emplace_back(std::move(out_gpu));
            return {};
        };

        size_t rr_cursor = 0;
        bool outputs_downloaded = false;
        std::vector<ncnn::VkMat> normalize_quantize_bindings(3);
        std::vector<ncnn::vk_constant_type> normalize_quantize_constants(2);

        auto flush_queue_band = [&](ncnn::VkCompute& cmd, ncnn::Option& dl_opt, QueueTaskState& state, int b,
                                    std::vector<detail::BandFlushCopy>& copies, int owner_chunk_slot,
                                    const char* mismatch_msg) -> std::expected<void, EngineError> {
            QueueTaskState::BandSlot& slot =
                state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
            if (slot.band != b) {
                return std::unexpected(EngineError{206, mismatch_msg});
            }
            if (owner_chunk_slot >= 0) {
                const uint8_t owner_bit = static_cast<uint8_t>(1u << owner_chunk_slot);
                slot.inflight_slot_mask |= owner_bit;
            }
            const int row0 = b * state.band_rows;
            const int rows = std::min(state.band_rows, state.out_height - row0);
            const int band_pixels = rows * state.out_width;
            const size_t band_bytes = static_cast<size_t>(rows) * static_cast<size_t>(state.out_width) *
                                      static_cast<size_t>(state.task->channels);
            const size_t active_u8_words = (band_bytes + 3u) / 4u;

            detail::BandFlushCopy copy;
            if (direct_staging) {
                // Reclaim any staging buffers already copied by HostPublisher so
                // VkStagingAllocator can reuse them on the main thread.
                runtime->host_publisher.reclaim_retired_staging();

                // Allocate a word-padded direct-staging VkMat for the quantize
                // shader so kNormalizeQuantizeByWeightComp writes directly to
                // host-visible memory without a device-local u8 copy or host scratch.
                ncnn::VkMat out_staging;
                out_staging.create(static_cast<int>(active_u8_words), 4u, 1, dl_opt.staging_vkallocator);
                if (auto oom = detail::check_vkmat_allocated(out_staging, "u8 queue band output staging")) {
                    return std::unexpected(*oom);
                }
                if (out_staging.mapped_ptr() == nullptr) {
                    return std::unexpected(
                        EngineError{kErrOutOfMemory, "out of GPU memory mapping u8 queue band output staging"});
                }
                normalize_quantize_bindings[2] = out_staging;
                copy.staging = std::move(out_staging);
            } else {
                normalize_quantize_bindings[2] = slot.u8;
            }

            normalize_quantize_bindings[0] = slot.acc;
            normalize_quantize_bindings[1] = slot.weight;

            normalize_quantize_constants[0].i = band_pixels;
            normalize_quantize_constants[1].i = state.task->channels;

            ncnn::VkMat normalize_quantize_dispatcher;
            normalize_quantize_dispatcher.w =
                (state.task->channels == 3)
                    ? ((band_pixels + 3) / 4)
                    : ((band_pixels * state.task->channels + 3) / 4);
            normalize_quantize_dispatcher.h = 1;
            normalize_quantize_dispatcher.c = 1;
            cmd.record_pipeline(normalize_quantize_output_pipeline_.get(),
                                normalize_quantize_bindings,
                                normalize_quantize_constants,
                                normalize_quantize_dispatcher);
            normalize_quantize_bindings[2] = ncnn::VkMat();

            if (!direct_staging) {
                const ncnn::VkMat download_src = (active_u8_words < static_cast<size_t>(state.band_u8_words))
                                                     ? detail::flat_1d_vkmat_prefix(slot.u8, active_u8_words)
                                                     : slot.u8;
                ncnn::Mat band_scratch = detail::record_u8_download(cmd, download_src, dl_opt);
                if (band_scratch.data == nullptr) {
                    return std::unexpected(EngineError{kErrOutOfMemory, "out of host memory for u8 download scratch"});
                }
                copy.scratch = std::move(band_scratch);
            }
            if (state.task->row_band_sink) {
                copy.sink_task = state.task;
                copy.sink_row0 = row0;
                copy.sink_rows = rows;
            } else {
                copy.dst = state.task->output_data +
                           static_cast<size_t>(row0) * static_cast<size_t>(state.out_width) *
                               static_cast<size_t>(state.task->channels);
            }
            copy.bytes = band_bytes;
            copies.push_back(std::move(copy));
            slot.band = -1;  // released: the ring may reuse it
            slot.needs_clear = true;
            return {};
        };

        for (auto& cs : chunk_slots) {
            cs.keepalive.reserve(submit_budget);
            cs.submitted_tiles.assign(states.size(), 0);
            cs.last_tile_xy.assign(states.size(), {0u, 0u});
        }

        auto acquire_slot_in_chw = [&](ChunkSlot& cs, ncnn::VkAllocator* slot_blob, int w, int h,
                                       int c) -> std::expected<ncnn::VkMat, EngineError> {
            for (size_t i = 0; i < cs.in_chw_pool.size(); ++i) {
                ncnn::VkMat& cand = cs.in_chw_pool[i];
                if (cand.w == w && cand.h == h && cand.c == c &&
                    cand.elemsize == in_elemsize && cand.elempack == 1) {
                    ncnn::VkMat reused = std::move(cand);
                    if (i + 1 < cs.in_chw_pool.size()) {
                        cand = std::move(cs.in_chw_pool.back());
                    }
                    cs.in_chw_pool.pop_back();
                    return reused;
                }
            }
            ncnn::VkMat fresh;
            fresh.create(w, h, c, in_elemsize, 1, slot_blob);
            if (auto oom = detail::check_vkmat_allocated(fresh, "tile net input")) {
                return std::unexpected(*oom);
            }
            return fresh;
        };

        auto flush_chunk_slot = [&](size_t s) -> std::expected<void, EngineError> {
            ChunkSlot& cs = chunk_slots[s];
            if (!cs.pending) {
                return {};
            }
            auto perf_t_sub_start = std::chrono::steady_clock::now();
            auto wait_res = runtime->watchdog_submitter.wait_inflight(cs.pending_future);
            if (cs_perf) {
                perf_submit_ms += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - perf_t_sub_start).count();
            }
            if (!wait_res.has_value()) {
                leak_queue_resources({}, {});
                return std::unexpected(wait_res.error());
            }
            cs.pending = false;
            const uint8_t completed_bit = static_cast<uint8_t>(1u << s);
            for (auto& st : states) {
                for (auto& bslot : st.band_slots) {
                    bslot.inflight_slot_mask &= static_cast<uint8_t>(~completed_bit);
                }
            }
            const int submit_ret = wait_res.value();
            if (submit_ret != 0) {
                if (cs.all_tiles_scheduled) {
                    // Device-lost aftermath (phenotype A): retryable after a
                    // stack rebuild (see core/gpu_retry.hpp).
                    return std::unexpected(EngineError{214,
                        std::format("Vulkan queue normalize+quantize/download failed (error {})", submit_ret),
                        /*transient_gpu=*/true});
                }
                return std::unexpected(EngineError{210,
                    std::format("Vulkan submit failed (error {})", submit_ret),
                    /*transient_gpu=*/true});
            }
            if (auto pub_err = runtime->host_publisher.check_error()) {
                return std::unexpected(*pub_err);
            }
            runtime->host_publisher.reclaim_retired_staging();
            detail::PublishJob pub_job;
            pub_job.band_flush_copies = std::move(cs.band_flush_copies);
            cs.band_flush_copies.clear();
            pub_job.submitted_tiles = cs.submitted_tiles;
            pub_job.last_tile_xy = cs.last_tile_xy;
            runtime->host_publisher.enqueue(std::move(pub_job));

            // Fence signaled: return in_chw_used back to this slot's scratch pool
            // and release out_gpu keepalives before resetting the command buffer.
            const size_t pool_cap = submit_budget * (any_tta ? size_t{2} : size_t{1});
            for (auto& m : cs.in_chw_used) {
                if (cs.in_chw_pool.size() < pool_cap) {
                    cs.in_chw_pool.push_back(std::move(m));
                }
            }
            cs.in_chw_used.clear();
            cs.keepalive.clear();
            if (runtime->chunk_cmds[s]) {
                const int reset_ret = runtime->chunk_cmds[s]->reset();
                if (reset_ret != 0) {
                    runtime->chunk_cmds[s].reset();
                    return std::unexpected(EngineError{210,
                        std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                        /*transient_gpu=*/true});
                }
            }
            return {};
        };

        size_t chunk_counter = 0;
        while (true) {
            if (cancel_flag) {
                return fail_with_drain(EngineError{3, "Processing cancelled"});
            }
            if (auto pub_err = runtime->host_publisher.check_error()) {
                return fail_with_drain(*pub_err);
            }

            const size_t slot_idx = chunk_counter & 1;
            chunk_counter++;
            if (auto flushed = flush_chunk_slot(slot_idx); !flushed.has_value()) {
                return fail_with_drain(flushed.error());
            }

            ChunkSlot& cs = chunk_slots[slot_idx];
            if (!runtime->chunk_cmds[slot_idx]) {
                runtime->chunk_cmds[slot_idx] = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& cmd = *runtime->chunk_cmds[slot_idx];
            cs.keepalive.clear();
            cs.in_chw_used.clear();
            cs.band_flush_copies.clear();
            std::fill(cs.submitted_tiles.begin(), cs.submitted_tiles.end(), 0);
            cs.all_tiles_scheduled = false;

            auto perf_t_rec_start = std::chrono::steady_clock::now();
            size_t scheduled_tiles = 0;
            const uint8_t slot_bit = static_cast<uint8_t>(1u << slot_idx);

            size_t idle_rounds = 0;
            while (scheduled_tiles < submit_budget && idle_rounds < states.size()) {
                QueueTaskState& state = states[rr_cursor];
                const auto& regions = *state.task->regions;
                bool did_work = false;
                size_t local_budget = (states.size() == 1)
                    ? submit_budget
                    : static_cast<size_t>(std::max(1, state.task->config.batch_size));
                while (local_budget > 0 &&
                       state.region_cursor < regions.size() &&
                       scheduled_tiles < submit_budget) {
                    const auto& region = regions[state.region_cursor];
                    const auto& pad_info = task_pad_infos[state.task_index][state.region_cursor];
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(state.task->channels);
                    if (tile_in_total == 0) {
                        return fail_with_drain(EngineError{206, "Invalid tile dimensions"});
                    }

                    // Check logical ring-slot availability before touching the
                    // command buffer so a chunk never overwrites an un-flushed band
                    // or a band slot whose u8 download is still deferred in this
                    // same VkCompute command buffer (on mappable/ReBAR VRAM,
                    // record_clone reads slot.u8 on CPU after submit_and_wait).
                    const int first_band =
                        band_geometry::first_band(region.y, scale_factor_, state.band_rows);
                    const int last_band = band_geometry::last_band(
                        region.y, region.height, scale_factor_, state.band_rows);
                    bool band_conflict = false;
                    for (int b = first_band; b <= last_band; ++b) {
                        const QueueTaskState::BandSlot& bslot =
                            state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                        if (bslot.band != b &&
                            (bslot.band >= 0 || (bslot.inflight_slot_mask & slot_bit) != 0)) {
                            band_conflict = true;
                            break;
                        }
                    }
                    if (band_conflict) {
                        if (scheduled_tiles == 0) {
                            return fail_with_drain(
                                EngineError{206, "u8 queue band slot reuse before flush"});
                        }
                        break;
                    }

                    // Claim bands and batch any pending recycle clears into this
                    // chunk's command buffer before the tile executes/blends.
                    // Cross-chunk ordering on shared band slots is guaranteed by
                    // the single FIFO WatchdogSubmitter worker.
                    for (int b = first_band; b <= last_band; ++b) {
                        QueueTaskState::BandSlot& bslot =
                            state.band_slots[static_cast<size_t>(b) % state.band_ring_slots];
                        if (bslot.band != b) {
                            if (bslot.needs_clear) {
                                detail::record_clear_acc_weight(
                                    cmd, clear_output_pipeline_.get(),
                                    bslot.acc, state.band_acc_elems,
                                    bslot.weight, state.band_weight_elems);
                                bslot.needs_clear = false;
                            }
                            bslot.band = b;
                        }
                        bslot.inflight_slot_mask |= slot_bit;
                    }

                    if (!state.task->config.tta_mode) {
                        auto in_chw_res = acquire_slot_in_chw(cs, slot_vk_ctx[slot_idx].blob, pad_info.net_in_w,
                                                              pad_info.net_in_h, state.task->channels);
                        if (!in_chw_res.has_value()) {
                            return fail_with_drain(in_chw_res.error());
                        }
                        ncnn::VkMat in_gpu_chw = std::move(in_chw_res.value());

                        detail::record_crop_to_chw(
                            cmd, preproc_hwc_crop_u8_to_chw_.get(),
                            state.in_gpu_full, in_gpu_chw,
                            state.task->input_width, state.task->input_height,
                            state.task->channels, pad_info, model_prepadding_ > 0, 0);

                        auto record_result = record_tile_outputs(cmd, slot_vk_ctx[slot_idx], state, region, pad_info,
                                                                 in_gpu_chw, cs.keepalive, 0, 1.0f);
                        if (!record_result.has_value()) {
                            return fail_with_drain(record_result.error());
                        }
                        cs.in_chw_used.emplace_back(std::move(in_gpu_chw));
                    } else {
                        // Group even-shape {0,2,4,6} then odd-shape {1,3,5,7} so
                        // orientations share at most two scratch in_gpu_chw buffers
                        // (one when square) and accumulate all 8 passes into one
                        // per-tile scratch buffer before a single global blend.
                        constexpr std::array<int, tta::kNumTransforms> kTtaOrder{
                            0, 2, 4, 6, 1, 3, 5, 7};
                        constexpr float kTtaWeightScale =
                            1.0f / static_cast<float>(tta::kNumTransforms);
                        const detail::BlendTileParams base_blend_params =
                            detail::make_blend_tile_params(region, pad_info, state.task->channels, state.out_width,
                                                           state.out_height, state.task->config.overlap, scale_factor_);
                        auto acc_res = detail::allocate_tta_tile_acc(base_blend_params.tile_out_inner_w,
                                                                     base_blend_params.tile_out_inner_h,
                                                                     state.task->channels, slot_vk_ctx[slot_idx].blob);
                        if (!acc_res.has_value()) {
                            return fail_with_drain(acc_res.error());
                        }
                        ncnn::VkMat tta_tile_acc = std::move(acc_res.value());

                        const bool is_square = (pad_info.net_in_w == pad_info.net_in_h);
                        ncnn::VkMat in_gpu_chw_even;
                        ncnn::VkMat in_gpu_chw_odd;
                        for (size_t pass = 0; pass < kTtaOrder.size(); ++pass) {
                            const int t = kTtaOrder[pass];
                            const bool use_odd = tta::swaps_dimensions(t) && !is_square;
                            ncnn::VkMat& in_chw = use_odd ? in_gpu_chw_odd : in_gpu_chw_even;
                            if (in_chw.empty()) {
                                const auto [net_w, net_h] =
                                    tta::transformed_dims(t, pad_info.net_in_w, pad_info.net_in_h);
                                auto in_chw_res = acquire_slot_in_chw(cs, slot_vk_ctx[slot_idx].blob, net_w, net_h,
                                                                      state.task->channels);
                                if (!in_chw_res.has_value()) {
                                    return fail_with_drain(in_chw_res.error());
                                }
                                in_chw = std::move(in_chw_res.value());
                            }
                            detail::record_crop_to_chw(
                                cmd, preproc_hwc_crop_u8_to_chw_.get(),
                                state.in_gpu_full, in_chw,
                                state.task->input_width, state.task->input_height,
                                state.task->channels, pad_info, model_prepadding_ > 0, t);
                            auto extracted = detail::extract_tile_for_blend(
                                *net_, vkdev_, cmd, slot_vk_ctx[slot_idx], net_io, in_chw, region, pad_info,
                                state.task->channels, state.out_width, state.out_height, state.task->config.overlap,
                                scale_factor_, t, kTtaWeightScale);
                            if (!extracted.has_value()) {
                                return fail_with_drain(extracted.error());
                            }
                            detail::record_accumulate_tta_tile(cmd, accumulate_tta_tile_pipeline_.get(),
                                                               extracted->out_gpu, tta_tile_acc,
                                                               extracted->blend_params, t, pass > 0, kTtaWeightScale);
                            // extracted->out_gpu releases back to slot_vk_ctx[slot_idx].blob here
                            // after the compute barrier recorded by record_accumulate_tta_tile.
                        }
                        if (auto blended = blend_tile_into_bands(
                                cmd, state, region, tta_tile_acc,
                                detail::make_tta_blend_params(base_blend_params, tta_tile_acc.w, tta_tile_acc.h));
                            !blended.has_value()) {
                            return fail_with_drain(blended.error());
                        }
                        cs.keepalive.emplace_back(std::move(tta_tile_acc));
                        if (!in_gpu_chw_even.empty()) {
                            cs.in_chw_used.emplace_back(std::move(in_gpu_chw_even));
                        }
                        if (!in_gpu_chw_odd.empty()) {
                            cs.in_chw_used.emplace_back(std::move(in_gpu_chw_odd));
                        }
                    }

                    state.region_cursor++;
                    cs.submitted_tiles[rr_cursor]++;
                    cs.last_tile_xy[rr_cursor] = {region.x, region.y};
                    scheduled_tiles++;
                    local_budget--;
                    did_work = true;

                    // Flush bands that became final immediately so their ring
                    // slots are released within this chunk without truncating
                    // the chunk on band_conflict.
                    while (state.next_band_to_flush < state.band_count &&
                           band_geometry::is_final(state.band_last_region,
                                                   state.next_band_to_flush,
                                                   static_cast<int>(state.region_cursor) - 1)) {
                        const int b = state.next_band_to_flush++;
                        if (auto flushed = flush_queue_band(cmd, slot_vk_ctx[slot_idx].opt, state, b,
                                                            cs.band_flush_copies, static_cast<int>(slot_idx),
                                                            "u8 queue band flush before its last region");
                            !flushed.has_value()) {
                            return fail_with_drain(flushed.error());
                        }
                    }
                }

                rr_cursor = (rr_cursor + 1) % states.size();
                idle_rounds = did_work ? 0 : (idle_rounds + 1);
            }

            if (scheduled_tiles == 0) {
                break;
            }

            bool all_tiles_scheduled = true;
            for (const auto& state : states) {
                if (state.region_cursor < state.task->regions->size()) {
                    all_tiles_scheduled = false;
                    break;
                }
            }
            cs.all_tiles_scheduled = all_tiles_scheduled;

            auto perf_t_rec_end = std::chrono::steady_clock::now();
            if (cs_perf) perf_record_ms += std::chrono::duration<double, std::milli>(perf_t_rec_end - perf_t_rec_start).count();

            // FIFO submission ensures init_cmd always finishes before Chunk 0
            // runs on the GPU; await init_future here so init_cmd has completed
            // and succeeded before clearing u8_upload_staging and resetting
            // init_cmd.
            if (init_pending) {
                auto perf_t_init_wait = std::chrono::steady_clock::now();
                auto init_res = runtime->watchdog_submitter.wait_inflight(init_future);
                if (cs_perf) {
                    perf_submit_ms += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - perf_t_init_wait).count();
                }
                if (!init_res.has_value()) {
                    leak_queue_resources({}, {});
                    return std::unexpected(init_res.error());
                }
                init_pending = false;
                u8_upload_staging.clear();
                if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
                    runtime->init_cmd.reset();
                }
                if (init_res.value() != 0) {
                    return fail_with_drain(EngineError{
                        206, std::format("Vulkan queue init failed (error {})", init_res.value()),
                        /*transient_gpu=*/true});
                }
            }

            // TEST-ONLY (UPIX_TEST_INJECT_QUEUE_SUBMIT_STALL=1, default off):
            // simulate a hung GPU submit in the watchdog worker so tests can
            // verify leak_queue_resources detaches pooled runtime state cleanly.
            static const bool inject_queue_stall = []() {
                const char* v = std::getenv("UPIX_TEST_INJECT_QUEUE_SUBMIT_STALL");
                return v != nullptr && v[0] == '1';
            }();
            if (inject_queue_stall) {
                cs.pending_future = runtime->watchdog_submitter.submit_async_fn([]() -> int {
                    std::this_thread::sleep_for(std::chrono::seconds(30));
                    return 0;
                });
            } else {
                cs.pending_future = runtime->watchdog_submitter.submit_async(cmd);
            }
            cs.pending = true;
            last_submitted_slot = slot_idx;
            if (cs_perf) {
                perf_submits++;
            }

            if (all_tiles_scheduled) {
                outputs_downloaded = true;
                break;
            }
        }

        // Drain both double-buffered slots, older chunk first.
        if (auto flushed = flush_chunk_slot(chunk_counter & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }
        if (auto flushed = flush_chunk_slot((chunk_counter + 1) & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }

        if (!outputs_downloaded) {
            // Defensive: a normal run downloads every band in its
            // all_tiles_scheduled round; this covers whatever is left.
            if (!runtime->init_cmd) {
                runtime->init_cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& tail_cmd = *runtime->init_cmd;
            std::vector<detail::BandFlushCopy> tail_copies;
            for (auto& state : states) {
                while (state.next_band_to_flush < state.band_count) {
                    const int b = state.next_band_to_flush++;
                    if (auto flushed = flush_queue_band(tail_cmd, opt, state, b, tail_copies,
                                                        /*owner_chunk_slot=*/-1,
                                                        "u8 queue band tail flush before its last region");
                        !flushed.has_value()) {
                        return fail_with_drain(flushed.error());
                    }
                }
            }

            auto submit_res = runtime->watchdog_submitter.submit(tail_cmd);
            if (!submit_res.has_value()) {
                std::vector<ncnn::VkMat> tail_mats;
                tail_mats.reserve(tail_copies.size());
                for (auto& copy : tail_copies) {
                    if (!copy.staging.empty()) {
                        tail_mats.push_back(std::move(copy.staging));
                    }
                }
                leak_queue_resources({}, std::move(tail_mats));
                return std::unexpected(submit_res.error());
            }
            if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
                runtime->init_cmd.reset();
            }
            const int submit_ret = submit_res.value();
            if (submit_ret != 0) {
                return fail_with_drain(EngineError{214, std::format(
                    "Vulkan queue normalize+quantize/download failed (error {})", submit_ret), /*transient_gpu=*/true});
            }
            if (!tail_copies.empty()) {
                detail::PublishJob tail_job;
                tail_job.band_flush_copies = std::move(tail_copies);
                runtime->host_publisher.enqueue(std::move(tail_job));
            }
        }

        auto pub_err = runtime->host_publisher.finish_call();
        host_publisher_guard.finished = true;
        if (pub_err) {
            return std::unexpected(*pub_err);
        }

        staging_error_guard.committed = true;
        size_t retained_count = 0;
        if (vk_ctx.alloc_guard.will_retain_staging()) ++retained_count;
        if (slot_vk_ctx[0].alloc_guard.will_retain_staging()) ++retained_count;
        if (slot_vk_ctx[1].alloc_guard.will_retain_staging()) ++retained_count;
        if (retained_count > 0) {
            staging_cache_dirty_ = true;
            retained_staging_high_water_ = std::max(retained_staging_high_water_, retained_count);
        }

        // ---- TEMP PERF INSTRUMENTATION print ----
        if (cs_perf) {
            double perf_total_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - perf_t0).count();
            LOG_INFO("Engine",
                "[PERF] u8_queue pipeline: tiles={} submits={} total={:.1f}ms record={:.1f}ms submit={:.1f}ms "
                "(submit={:.0f}% of total, {:.3f}ms/submit)",
                perf_tiles_total, perf_submits, perf_total_ms, perf_record_ms, perf_submit_ms,
                perf_total_ms > 0 ? 100.0 * perf_submit_ms / perf_total_ms : 0.0,
                perf_submits > 0 ? perf_submit_ms / static_cast<double>(perf_submits) : 0.0);
        }
        // ---- END TEMP ----

        return {};
#else
        (void)tasks;
        (void)cancel_flag;
        return std::unexpected(EngineError{200, "Vulkan not available"});
#endif
}

} // namespace upix
