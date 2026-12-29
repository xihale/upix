#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace upix {

// Bounded persistent worker pool with lazy worker spawning and idle retirement.
// Spawns at most min(hardware_concurrency, MaxThreads) - 1 background jthreads
// lazily on demand and retires idle workers after `idle_timeout_` of inactivity
// so long-lived processes hold 0 idle OS threads between jobs. Concurrent or
// reentrant callers fall back to inline execution on the calling thread without
// blocking or deadlocking.
template <bool PropagateExceptions = true, size_t MaxThreads = 8> class BoundedWorkerPool {
    static_assert(MaxThreads >= 1, "BoundedWorkerPool requires MaxThreads >= 1");

public:
    static constexpr size_t kMaxThreads = MaxThreads;
    static constexpr std::chrono::milliseconds kDefaultIdleTimeout{30000};

    struct Stats {
        size_t max_workers = 0;
        size_t live_workers = 0;
        size_t running_threads = 0;
    };

    explicit BoundedWorkerPool(std::chrono::milliseconds idle_timeout = kDefaultIdleTimeout)
        : idle_timeout_(std::max(idle_timeout, std::chrono::milliseconds{1})) {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned max_threads =
            static_cast<unsigned>(std::min<size_t>(MaxThreads, std::numeric_limits<unsigned>::max()));
        const unsigned total = std::clamp(hw == 0 ? 1u : hw, 1u, max_threads);
        num_threads_ = static_cast<size_t>(total);
        workers_.reserve(num_threads_ - 1);
    }

    ~BoundedWorkerPool() {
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

    BoundedWorkerPool(const BoundedWorkerPool&) = delete;
    BoundedWorkerPool& operator=(const BoundedWorkerPool&) = delete;

    auto num_threads() const noexcept -> size_t { return num_threads_; }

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

    auto stats() const noexcept -> Stats {
        Stats out{};
        out.max_workers = num_threads_ > 1 ? num_threads_ - 1 : 0;
        std::lock_guard<std::mutex> lock(mutex_);
        out.live_workers = workers_.size();
        out.running_threads = running_threads_;
        return out;
    }

    template <typename Fn> void parallel_for(size_t count, Fn&& fn) noexcept(!PropagateExceptions) {
        if (count == 0) {
            return;
        }
        if (num_threads_ <= 1 || count <= 1) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }

        // Fall back to inline execution if another caller is already using the
        // pool or if a reentrant/nested call happens on the same thread.
        if (busy_.exchange(true, std::memory_order_acquire)) {
            for (size_t i = 0; i < count; ++i) {
                fn(i);
            }
            return;
        }
        struct BusyGuard {
            std::atomic<bool>& flag;
            ~BusyGuard() noexcept { flag.store(false, std::memory_order_release); }
        } busy_guard{busy_};

        const size_t active_threads = std::min(num_threads_, count);
        const size_t desired_workers = active_threads - 1;

        auto invoke = [&fn](size_t idx) noexcept(!PropagateExceptions) { fn(idx); };
        TaskFn trampoline = [](void* ctx, size_t idx) noexcept(!PropagateExceptions) {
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
        if constexpr (PropagateExceptions) {
            std::exception_ptr caller_exception;
            try {
                for (;;) {
                    const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= count) {
                        break;
                    }
                    invoke(idx);
                }
            } catch (...) {
                caller_exception = std::current_exception();
            }

            if (remaining_workers_.load(std::memory_order_acquire) != 0) {
                std::unique_lock<std::mutex> lock(done_mutex_);
                done_cv_.wait(lock, [this]() { return remaining_workers_.load(std::memory_order_acquire) == 0; });
            }

            std::exception_ptr worker_exception = std::exchange(worker_exception_, nullptr);
            if (caller_exception) {
                std::rethrow_exception(caller_exception);
            }
            if (worker_exception) {
                std::rethrow_exception(worker_exception);
            }
        } else {
            for (;;) {
                const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) {
                    break;
                }
                invoke(idx);
            }

            if (remaining_workers_.load(std::memory_order_acquire) != 0) {
                std::unique_lock<std::mutex> lock(done_mutex_);
                done_cv_.wait(lock, [this]() { return remaining_workers_.load(std::memory_order_acquire) == 0; });
            }
        }
    }

private:
    using TaskFn = std::conditional_t<PropagateExceptions, void (*)(void*, size_t), void (*)(void*, size_t) noexcept>;

    struct EmptyExceptionSlot {};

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
            TaskFn fn = nullptr;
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
            if constexpr (PropagateExceptions) {
                try {
                    for (;;) {
                        const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= count) {
                            break;
                        }
                        fn(ctx, idx);
                    }
                } catch (...) {
                    std::lock_guard<std::mutex> lock(done_mutex_);
                    if (!worker_exception_) {
                        worker_exception_ = std::current_exception();
                    }
                }
            } else {
                for (;;) {
                    const size_t idx = next_index_.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= count) {
                        break;
                    }
                    fn(ctx, idx);
                }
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
    std::atomic<bool> busy_{false};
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
    TaskFn task_fn_ = nullptr;
    void* task_ctx_ = nullptr;
    size_t task_count_ = 0;
    std::atomic<size_t> next_index_{0};
    std::atomic<size_t> remaining_workers_{0};
    [[no_unique_address]] std::conditional_t<PropagateExceptions, std::exception_ptr, EmptyExceptionSlot>
        worker_exception_{};
    std::vector<WorkerEntry> workers_;
};

} // namespace upix
