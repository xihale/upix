#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace upix::tta {

inline constexpr int kNumTransforms = 8;

// 8-way dihedral (D4) symmetry group indices:
//   0: Identity       (x, y) -> (x, y)
//   1: Rot90 CW       (x, y) -> (H - 1 - y, x)          [swaps W/H]
//   2: Rot180         (x, y) -> (W - 1 - x, H - 1 - y)
//   3: Rot270 CW      (x, y) -> (y, W - 1 - x)          [swaps W/H]
//   4: FlipH          (x, y) -> (W - 1 - x, y)
//   5: FlipH + Rot90  (x, y) -> (H - 1 - y, W - 1 - x)  [swaps W/H, involution]
//   6: FlipH + Rot180 (x, y) -> (x, H - 1 - y)          [FlipV, involution]
//   7: FlipH + Rot270 (x, y) -> (y, x)                  [Transpose, involution]
inline constexpr auto swaps_dimensions(int transform) noexcept -> bool {
    return (transform & 1) != 0;
}

inline constexpr auto transformed_dims(int transform, int width, int height) noexcept
    -> std::pair<int, int> {
    if (swaps_dimensions(transform)) {
        return {height, width};
    }
    return {width, height};
}

inline constexpr auto inverse_transform(int transform) noexcept -> int {
    constexpr std::array<int, kNumTransforms> kInv{0, 3, 2, 1, 4, 5, 6, 7};
    return kInv[static_cast<size_t>(transform & 7)];
}

namespace detail {

// Row-strip block height for row-major transforms (0, 2, 4, 6).
inline constexpr size_t kTileBlock = 32;
// Rectangular 2D cache block for column-strided transforms (1, 3, 5, 7):
// 16 columns x 256 rows = 48-64 KiB (fits in L2 cache) while keeping the
// inner destination read-modify-write loop long and contiguous for hardware prefetching.
inline constexpr size_t kTransposeBlockX = 16;
inline constexpr size_t kTransposeBlockY = 256;
// Avoid thread wake/sync overhead on small edge tiles and small input tiles.
inline constexpr size_t kParallelPixelThreshold = 131072;
// Cap worker count so memory-bound tile kernels do not oversubscribe high-core CPUs.
inline constexpr unsigned kMaxTtaThreads = 8;

class WorkerPool {
public:
    static constexpr std::chrono::milliseconds kDefaultIdleTimeout{30000};

    explicit WorkerPool(std::chrono::milliseconds idle_timeout = kDefaultIdleTimeout)
        : idle_timeout_(std::max(idle_timeout, std::chrono::milliseconds{1})) {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned total = std::clamp(hw == 0 ? 1u : hw, 1u, kMaxTtaThreads);
        num_threads_ = static_cast<size_t>(total);
        workers_.reserve(num_threads_ - 1);
    }

    ~WorkerPool() {
        std::vector<WorkerEntry> to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            for (auto& w : workers_) {
                w.thread.request_stop();
            }
            to_join = std::move(workers_);
            workers_.clear();
        }
        start_cv_.notify_all();
        to_join.clear();
        std::unique_lock<std::mutex> lock(mutex_);
        exit_cv_.wait(lock, [this]() { return running_threads_ == 0; });
    }

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    size_t num_threads() const noexcept { return num_threads_; }

    void set_idle_timeout(std::chrono::milliseconds timeout) noexcept {
        const auto clamped = std::max(timeout, std::chrono::milliseconds{1});
        {
            std::lock_guard<std::mutex> lock(mutex_);
            idle_timeout_ = clamped;
            ++timeout_generation_;
        }
        start_cv_.notify_all();
    }

    auto idle_timeout() const noexcept -> std::chrono::milliseconds {
        std::lock_guard<std::mutex> lock(mutex_);
        return idle_timeout_;
    }

    auto live_worker_count() const noexcept -> size_t {
        std::lock_guard<std::mutex> lock(mutex_);
        return workers_.size();
    }

    auto running_thread_count() const noexcept -> size_t {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_threads_;
    }

    template <typename Fn>
    void parallel_for(size_t count, Fn&& fn) noexcept {
        if (count == 0) {
            return;
        }
        if (num_threads_ <= 1 || count <= 1) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }

        // If another thread is already running a parallel TTA kernel (e.g. multi-engine
        // batch pool), fall back to serial on this thread to avoid contention or deadlock.
        std::unique_lock<std::mutex> run_lock(run_mutex_, std::try_to_lock);
        if (!run_lock.owns_lock()) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }

        const size_t active_threads = std::min(num_threads_, count);
        const size_t desired_workers = active_threads - 1;

        auto invoke = [&fn](size_t idx) noexcept { fn(idx); };
        auto trampoline = [](void* ctx, size_t idx) noexcept {
            (*static_cast<decltype(invoke)*>(ctx))(idx);
        };

        size_t actual_workers = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_) {
                ensure_workers_locked(desired_workers);
                actual_workers = std::min(desired_workers, workers_.size());
                if (actual_workers > 0) {
                    task_fn_ = trampoline;
                    task_ctx_ = &invoke;
                    task_count_ = count;
                    next_index_.store(0, std::memory_order_relaxed);
                    active_workers_ = actual_workers;
                    remaining_workers_.store(actual_workers, std::memory_order_relaxed);
                    ++generation_;
                }
            }
        }
        if (actual_workers == 0) {
            for (size_t i = 0; i < count; ++i) {
                invoke(i);
            }
            return;
        }
        start_cv_.notify_all();

        // Calling thread participates in the work queue.
        for (;;) {
            const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
            if (idx >= count) {
                break;
            }
            invoke(idx);
        }

        if (remaining_workers_.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lock(done_mutex_);
            done_cv_.wait(lock, [this]() {
                return remaining_workers_.load(std::memory_order_acquire) == 0;
            });
        }
    }

private:
    struct WorkerEntry {
        uint64_t id = 0;
        std::jthread thread;
    };

    void ensure_workers_locked(size_t target) noexcept {
        while (workers_.size() < target) {
            const uint64_t worker_id = ++next_worker_id_;
            const uint64_t start_gen = generation_;
            ++running_threads_;
            try {
                workers_.push_back(WorkerEntry{
                    worker_id,
                    std::jthread(
                        [this, worker_id, start_gen](std::stop_token st) { worker_loop(st, worker_id, start_gen); }),
                });
            } catch (const std::system_error&) {
                --running_threads_;
                break;
            }
        }
    }

    auto detach_worker_locked(uint64_t worker_id) noexcept -> std::jthread {
        for (size_t i = 0; i < workers_.size(); ++i) {
            if (workers_[i].id == worker_id) {
                std::jthread self = std::move(workers_[i].thread);
                if (i + 1 < workers_.size()) {
                    workers_[i] = std::move(workers_.back());
                }
                workers_.pop_back();
                return self;
            }
        }
        return {};
    }

    void worker_loop(std::stop_token st, uint64_t worker_id, uint64_t seen_gen) noexcept {
        bool detached_on_idle = false;
        std::jthread self_thread;
        for (;;) {
            void (*fn)(void*, size_t) noexcept = nullptr;
            void* ctx = nullptr;
            size_t count = 0;
            bool participate = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const uint64_t timeout_gen = timeout_generation_;
                const auto timeout = idle_timeout_;
                const bool woke = start_cv_.wait_for(lock, st, timeout, [this, seen_gen, timeout_gen]() {
                    return stop_ || generation_ != seen_gen || timeout_generation_ != timeout_gen;
                });
                if (stop_ || st.stop_requested()) {
                    break;
                }
                if (generation_ != seen_gen) {
                    seen_gen = generation_;
                    if (active_workers_ > 0) {
                        --active_workers_;
                        participate = true;
                        fn = task_fn_;
                        ctx = task_ctx_;
                        count = task_count_;
                    }
                } else if (timeout_generation_ != timeout_gen) {
                    continue;
                } else if (!woke) {
                    self_thread = detach_worker_locked(worker_id);
                    detached_on_idle = true;
                    break;
                }
            }
            if (!participate) {
                continue;
            }
            for (;;) {
                const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) {
                    break;
                }
                fn(ctx, idx);
            }
            if (remaining_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(done_mutex_);
                done_cv_.notify_one();
            }
        }
        if (detached_on_idle && self_thread.joinable()) {
            self_thread.detach();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (--running_threads_ == 0) {
            exit_cv_.notify_all();
        }
    }

    size_t num_threads_ = 1;
    std::mutex run_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable_any start_cv_;
    std::condition_variable exit_cv_;
    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    std::chrono::milliseconds idle_timeout_ = kDefaultIdleTimeout;
    uint64_t timeout_generation_ = 0;
    uint64_t next_worker_id_ = 0;
    size_t running_threads_ = 0;
    bool stop_ = false;
    uint64_t generation_ = 0;
    size_t active_workers_ = 0;
    void (*task_fn_)(void*, size_t) noexcept = nullptr;
    void* task_ctx_ = nullptr;
    size_t task_count_ = 0;
    std::atomic<size_t> next_index_{0};
    std::atomic<size_t> remaining_workers_{0};
    std::vector<WorkerEntry> workers_;
};

inline WorkerPool& worker_pool() {
    static WorkerPool pool;
    return pool;
}

template <size_t StaticC, bool Accumulate, bool ApplyScale>
inline void write_pixel(
    const float* __restrict sp,
    float* __restrict dp,
    size_t runtime_ch,
    float scale
) noexcept {
    if constexpr (StaticC == 3) {
        if constexpr (!Accumulate) {
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        } else if constexpr (!ApplyScale) {
            dp[0] += sp[0];
            dp[1] += sp[1];
            dp[2] += sp[2];
        } else {
            dp[0] = (dp[0] + sp[0]) * scale;
            dp[1] = (dp[1] + sp[1]) * scale;
            dp[2] = (dp[2] + sp[2]) * scale;
        }
    } else if constexpr (StaticC == 4) {
        if constexpr (!Accumulate) {
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = sp[3];
        } else if constexpr (!ApplyScale) {
            dp[0] += sp[0];
            dp[1] += sp[1];
            dp[2] += sp[2];
            dp[3] += sp[3];
        } else {
            dp[0] = (dp[0] + sp[0]) * scale;
            dp[1] = (dp[1] + sp[1]) * scale;
            dp[2] = (dp[2] + sp[2]) * scale;
            dp[3] = (dp[3] + sp[3]) * scale;
        }
    } else {
        for (size_t c = 0; c < runtime_ch; ++c) {
            if constexpr (!Accumulate) {
                dp[c] = sp[c];
            } else if constexpr (!ApplyScale) {
                dp[c] += sp[c];
            } else {
                dp[c] = (dp[c] + sp[c]) * scale;
            }
        }
    }
}

template <bool Accumulate, bool ApplyScale>
inline void copy_or_accum_contiguous(
    const float* __restrict sp,
    float* __restrict dp,
    size_t count,
    float scale
) noexcept {
    if constexpr (!Accumulate) {
        std::memcpy(dp, sp, count * sizeof(float));
    } else if constexpr (!ApplyScale) {
        for (size_t i = 0; i < count; ++i) {
            dp[i] += sp[i];
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            dp[i] = (dp[i] + sp[i]) * scale;
        }
    }
}

template <size_t StaticC, bool Accumulate, bool ApplyScale>
inline void transform_hwc_impl(
    const float* __restrict src,
    float* __restrict dst,
    size_t src_w,
    size_t src_h,
    size_t runtime_ch,
    int t,
    float scale
) noexcept {
    constexpr size_t B = kTileBlock;
    const size_t ch = (StaticC != 0) ? StaticC : runtime_ch;
    const size_t src_row_stride = src_w * ch;
    const size_t dst_w = ((t & 1) != 0) ? src_h : src_w;
    const size_t dst_row_stride = dst_w * ch;
    const bool use_parallel = (src_w * src_h) >= kParallelPixelThreshold;

    auto dispatch_chunks = [&](size_t num_chunks, auto&& body) noexcept {
        if (use_parallel && num_chunks > 1) {
            worker_pool().parallel_for(num_chunks, body);
        } else {
            for (size_t c = 0; c < num_chunks; ++c) {
                body(c);
            }
        }
    };

    switch (t) {
        case 0: { // Identity: (sx, sy) -> (sx, sy)
            const size_t row_blocks = (src_h + B - 1) / B;
            dispatch_chunks(row_blocks, [&](size_t rb) noexcept {
                const size_t y0 = rb * B;
                const size_t y1 = std::min(y0 + B, src_h);
                const size_t offset = y0 * src_row_stride;
                const size_t count = (y1 - y0) * src_row_stride;
                copy_or_accum_contiguous<Accumulate, ApplyScale>(
                    src + offset, dst + offset, count, scale);
            });
            break;
        }
        case 6: { // FlipV: (sx, sy) -> (sx, src_h - 1 - sy)
            const size_t row_blocks = (src_h + B - 1) / B;
            dispatch_chunks(row_blocks, [&](size_t rb) noexcept {
                const size_t y0 = rb * B;
                const size_t y1 = std::min(y0 + B, src_h);
                for (size_t sy = y0; sy < y1; ++sy) {
                    const float* sp = src + sy * src_row_stride;
                    float* dp = dst + (src_h - 1 - sy) * dst_row_stride;
                    copy_or_accum_contiguous<Accumulate, ApplyScale>(
                        sp, dp, src_row_stride, scale);
                }
            });
            break;
        }
        case 4: { // FlipH: (sx, sy) -> (src_w - 1 - sx, sy)
            const size_t row_blocks = (src_h + B - 1) / B;
            dispatch_chunks(row_blocks, [&](size_t rb) noexcept {
                const size_t y0 = rb * B;
                const size_t y1 = std::min(y0 + B, src_h);
                for (size_t sy = y0; sy < y1; ++sy) {
                    const float* sp = src + sy * src_row_stride;
                    float* dp = dst + sy * dst_row_stride + (src_w - 1) * ch;
                    for (size_t sx = 0; sx < src_w; ++sx) {
                        write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                        sp += ch;
                        dp -= ch;
                    }
                }
            });
            break;
        }
        case 2: { // Rot180: (sx, sy) -> (src_w - 1 - sx, src_h - 1 - sy)
            const size_t row_blocks = (src_h + B - 1) / B;
            dispatch_chunks(row_blocks, [&](size_t rb) noexcept {
                const size_t y0 = rb * B;
                const size_t y1 = std::min(y0 + B, src_h);
                for (size_t sy = y0; sy < y1; ++sy) {
                    const float* sp = src + sy * src_row_stride;
                    float* dp = dst + (src_h - 1 - sy) * dst_row_stride + (src_w - 1) * ch;
                    for (size_t sx = 0; sx < src_w; ++sx) {
                        write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                        sp += ch;
                        dp -= ch;
                    }
                }
            });
            break;
        }
        case 1: { // Rot90 CW: (sx, sy) -> (src_h - 1 - sy, sx)
            // Partition by bx so each thread writes disjoint dy = sx rows.
            constexpr size_t BX = kTransposeBlockX;
            constexpr size_t BY = kTransposeBlockY;
            const size_t col_blocks = (src_w + BX - 1) / BX;
            dispatch_chunks(col_blocks, [&](size_t cb) noexcept {
                const size_t bx0 = cb * BX;
                const size_t bx1 = std::min(bx0 + BX, src_w);
                for (size_t by0 = 0; by0 < src_h; by0 += BY) {
                    const size_t by1 = std::min(by0 + BY, src_h);
                    for (size_t sx = bx0; sx < bx1; ++sx) {
                        float* __restrict dp = dst + sx * dst_row_stride + (src_h - 1 - by0) * ch;
                        const float* __restrict sp = src + by0 * src_row_stride + sx * ch;
                        for (size_t sy = by0; sy < by1; ++sy) {
                            write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                            sp += src_row_stride;
                            dp -= ch;
                        }
                    }
                }
            });
            break;
        }
        case 3: { // Rot270 CW: (sx, sy) -> (sy, src_w - 1 - sx)
            // Partition by bx so each thread writes disjoint dy = src_w - 1 - sx rows.
            constexpr size_t BX = kTransposeBlockX;
            constexpr size_t BY = kTransposeBlockY;
            const size_t col_blocks = (src_w + BX - 1) / BX;
            dispatch_chunks(col_blocks, [&](size_t cb) noexcept {
                const size_t bx0 = cb * BX;
                const size_t bx1 = std::min(bx0 + BX, src_w);
                for (size_t by0 = 0; by0 < src_h; by0 += BY) {
                    const size_t by1 = std::min(by0 + BY, src_h);
                    for (size_t sx = bx0; sx < bx1; ++sx) {
                        float* __restrict dp = dst + (src_w - 1 - sx) * dst_row_stride + by0 * ch;
                        const float* __restrict sp = src + by0 * src_row_stride + sx * ch;
                        for (size_t sy = by0; sy < by1; ++sy) {
                            write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                            sp += src_row_stride;
                            dp += ch;
                        }
                    }
                }
            });
            break;
        }
        case 5: { // FlipH + Rot90: (sx, sy) -> (src_h - 1 - sy, src_w - 1 - sx)
            // Partition by bx so each thread writes disjoint dy = src_w - 1 - sx rows.
            constexpr size_t BX = kTransposeBlockX;
            constexpr size_t BY = kTransposeBlockY;
            const size_t col_blocks = (src_w + BX - 1) / BX;
            dispatch_chunks(col_blocks, [&](size_t cb) noexcept {
                const size_t bx0 = cb * BX;
                const size_t bx1 = std::min(bx0 + BX, src_w);
                for (size_t by0 = 0; by0 < src_h; by0 += BY) {
                    const size_t by1 = std::min(by0 + BY, src_h);
                    for (size_t sx = bx0; sx < bx1; ++sx) {
                        float* __restrict dp =
                            dst + (src_w - 1 - sx) * dst_row_stride + (src_h - 1 - by0) * ch;
                        const float* __restrict sp = src + by0 * src_row_stride + sx * ch;
                        for (size_t sy = by0; sy < by1; ++sy) {
                            write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                            sp += src_row_stride;
                            dp -= ch;
                        }
                    }
                }
            });
            break;
        }
        case 7: { // Transpose: (sx, sy) -> (sy, sx)
            // Partition by bx so each thread writes disjoint dy = sx rows.
            constexpr size_t BX = kTransposeBlockX;
            constexpr size_t BY = kTransposeBlockY;
            const size_t col_blocks = (src_w + BX - 1) / BX;
            dispatch_chunks(col_blocks, [&](size_t cb) noexcept {
                const size_t bx0 = cb * BX;
                const size_t bx1 = std::min(bx0 + BX, src_w);
                for (size_t by0 = 0; by0 < src_h; by0 += BY) {
                    const size_t by1 = std::min(by0 + BY, src_h);
                    for (size_t sx = bx0; sx < bx1; ++sx) {
                        float* __restrict dp = dst + sx * dst_row_stride + by0 * ch;
                        const float* __restrict sp = src + by0 * src_row_stride + sx * ch;
                        for (size_t sy = by0; sy < by1; ++sy) {
                            write_pixel<StaticC, Accumulate, ApplyScale>(sp, dp, ch, scale);
                            sp += src_row_stride;
                            dp += ch;
                        }
                    }
                }
            });
            break;
        }
        default:
            break;
    }
}

template <bool Accumulate, bool ApplyScale>
inline void dispatch_channels(
    const float* src,
    float* dst,
    size_t src_w,
    size_t src_h,
    size_t ch,
    int t,
    float scale
) noexcept {
    if (ch == 3) {
        transform_hwc_impl<3, Accumulate, ApplyScale>(src, dst, src_w, src_h, 3, t, scale);
    } else if (ch == 4) {
        transform_hwc_impl<4, Accumulate, ApplyScale>(src, dst, src_w, src_h, 4, t, scale);
    } else {
        transform_hwc_impl<0, Accumulate, ApplyScale>(src, dst, src_w, src_h, ch, t, scale);
    }
}

} // namespace detail

// Apply dihedral transform `transform` (0..7) to an interleaved HWC float tile
// of shape (src_w, src_h, channels), writing to `dst` of shape
// transformed_dims(transform, src_w, src_h).
inline void apply_transform_hwc(
    const float* src,
    float* dst,
    int src_w,
    int src_h,
    int channels,
    int transform
) noexcept {
    if (src_w <= 0 || src_h <= 0 || channels <= 0) {
        return;
    }
    const int t = transform & 7;
    const auto w = static_cast<size_t>(src_w);
    const auto h = static_cast<size_t>(src_h);
    const auto ch = static_cast<size_t>(channels);
    detail::dispatch_channels</*Accumulate=*/false, /*ApplyScale=*/false>(
        src, dst, w, h, ch, t, 1.0f);
}

// Inverse-transform an interleaved HWC float tile `src` (produced by forward
// transform `forward_transform`, so its shape is
// transformed_dims(forward_transform, dst_w, dst_h)) and accumulate (`+=`)
// directly into `dst_acc` of shape (dst_w, dst_h, channels).
// When `final_scale != 1.0f`, fuses `(dst_acc + src) * final_scale` in the same
// memory pass (e.g. `1.0f / 8.0f` on the last TTA orientation).
inline void accumulate_inverse_transform_hwc(
    const float* src,
    float* dst_acc,
    int dst_w,
    int dst_h,
    int channels,
    int forward_transform,
    float final_scale = 1.0f
) noexcept {
    if (dst_w <= 0 || dst_h <= 0 || channels <= 0) {
        return;
    }
    const int inv = inverse_transform(forward_transform);
    const auto [src_w_i, src_h_i] = transformed_dims(forward_transform, dst_w, dst_h);
    const auto src_w = static_cast<size_t>(src_w_i);
    const auto src_h = static_cast<size_t>(src_h_i);
    const auto ch = static_cast<size_t>(channels);
    if (final_scale == 1.0f) {
        detail::dispatch_channels</*Accumulate=*/true, /*ApplyScale=*/false>(
            src, dst_acc, src_w, src_h, ch, inv, 1.0f);
    } else {
        detail::dispatch_channels</*Accumulate=*/true, /*ApplyScale=*/true>(
            src, dst_acc, src_w, src_h, ch, inv, final_scale);
    }
}

} // namespace upix::tta
