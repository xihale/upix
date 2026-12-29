#include "core/worker_pool.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            std::println(stderr, "FAIL {}:{} {}", __FILE__, __LINE__, #expr);                                          \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

struct CallerError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct WorkerError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void test_noexcept_contract_and_bounds() {
    upix::BoundedWorkerPool<false, 8> noexcept_pool;
    upix::BoundedWorkerPool<true, 8> throwing_pool;
    upix::BoundedWorkerPool<true, 1> serial_pool;
    upix::BoundedWorkerPool<false, 4> capped_pool;

    auto noop_noexcept = [](size_t) noexcept {};
    auto noop_throwing = [](size_t) {};
    static_assert(noexcept(noexcept_pool.parallel_for(size_t{4}, noop_noexcept)));
    static_assert(noexcept(noexcept_pool.parallel_for(size_t{4}, noop_throwing)));
    static_assert(!noexcept(throwing_pool.parallel_for(size_t{4}, noop_noexcept)));
    static_assert(!noexcept(throwing_pool.parallel_for(size_t{4}, noop_throwing)));

    CHECK(noexcept_pool.num_threads() >= 1 && noexcept_pool.num_threads() <= 8);
    CHECK(throwing_pool.num_threads() >= 1 && throwing_pool.num_threads() <= 8);
    CHECK(serial_pool.num_threads() == 1);
    CHECK(capped_pool.num_threads() >= 1 && capped_pool.num_threads() <= 4);

    // Zero and single-item dispatches must work without spawning workers.
    std::atomic<int> called{0};
    noexcept_pool.parallel_for(0, [&](size_t) noexcept { called.fetch_add(1, std::memory_order_relaxed); });
    CHECK(called.load() == 0);
    CHECK(noexcept_pool.live_worker_count() == 0);

    noexcept_pool.parallel_for(1, [&](size_t idx) noexcept {
        CHECK(idx == 0);
        called.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(called.load() == 1);
    CHECK(noexcept_pool.live_worker_count() == 0);

    // Serial pool (MaxThreads == 1) runs all items inline on the calling thread.
    const auto main_tid = std::this_thread::get_id();
    std::vector<size_t> order;
    serial_pool.parallel_for(12, [&](size_t idx) {
        CHECK(std::this_thread::get_id() == main_tid);
        order.push_back(idx);
    });
    CHECK(order.size() == 12);
    for (size_t i = 0; i < order.size(); ++i) {
        CHECK(order[i] == i);
    }
    CHECK(serial_pool.live_worker_count() == 0);
}

template <bool PropagateExceptions> void test_parallel_distribution() {
    upix::BoundedWorkerPool<PropagateExceptions, 8> pool;
    constexpr size_t kTasks = 256;

    for (int round = 0; round < 5; ++round) {
        std::vector<std::atomic<int>> hits(kTasks);
        for (auto& h : hits) {
            h.store(0, std::memory_order_relaxed);
        }
        std::mutex tid_mutex;
        std::set<std::thread::id> tids;

        pool.parallel_for(kTasks, [&](size_t idx) {
            hits[idx].fetch_add(1, std::memory_order_relaxed);
            if (idx < 16) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
            std::lock_guard<std::mutex> lock(tid_mutex);
            tids.insert(std::this_thread::get_id());
        });

        for (size_t i = 0; i < kTasks; ++i) {
            CHECK(hits[i].load(std::memory_order_relaxed) == 1);
        }
        if (pool.num_threads() > 1) {
            CHECK(tids.size() >= 2);
        }
    }
}

template <bool PropagateExceptions> void test_concurrent_inline_fallback() {
    upix::BoundedWorkerPool<PropagateExceptions, 8> pool;

    std::atomic<bool> in_first{false};
    std::atomic<bool> release_first{false};
    std::thread holder([&]() {
        pool.parallel_for(8, [&](size_t idx) {
            if (idx == 0) {
                in_first.store(true, std::memory_order_release);
                while (!release_first.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
            }
        });
    });

    while (!in_first.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    // While `holder` occupies `busy_`, a second caller must complete inline on
    // its own thread without blocking or deadlocking.
    const auto caller_tid = std::this_thread::get_id();
    std::atomic<int> inline_sum{0};
    pool.parallel_for(32, [&](size_t idx) {
        CHECK(std::this_thread::get_id() == caller_tid);
        inline_sum.fetch_add(static_cast<int>(idx), std::memory_order_relaxed);
    });
    CHECK(inline_sum.load() == 32 * 31 / 2);

    release_first.store(true, std::memory_order_release);
    holder.join();
}

template <bool PropagateExceptions> void test_reentrant_inline_fallback() {
    upix::BoundedWorkerPool<PropagateExceptions, 8> pool;

    constexpr size_t kOuter = 16;
    constexpr size_t kInner = 10;
    std::atomic<size_t> total{0};
    std::atomic<bool> tid_ok{true};

    pool.parallel_for(kOuter, [&](size_t outer_idx) {
        const auto outer_tid = std::this_thread::get_id();
        pool.parallel_for(kInner, [&](size_t inner_idx) {
            if (std::this_thread::get_id() != outer_tid) {
                tid_ok.store(false, std::memory_order_relaxed);
            }
            total.fetch_add(outer_idx * kInner + inner_idx, std::memory_order_relaxed);
        });
    });

    CHECK(tid_ok.load());
    const size_t n = kOuter * kInner;
    CHECK(total.load() == n * (n - 1) / 2);
}

void test_exception_from_worker_and_recovery() {
    upix::BoundedWorkerPool<true, 8> pool;
    if (pool.num_threads() <= 1) {
        return;
    }

    const auto caller_tid = std::this_thread::get_id();
    std::atomic<bool> worker_threw{false};
    std::atomic<int> completed_tasks{0};

    bool caught = false;
    try {
        pool.parallel_for(32, [&](size_t idx) {
            if (std::this_thread::get_id() != caller_tid && !worker_threw.exchange(true, std::memory_order_acq_rel)) {
                throw WorkerError("worker boom");
            }
            if (idx < 8) {
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
            }
            completed_tasks.fetch_add(1, std::memory_order_relaxed);
        });
    } catch (const WorkerError& e) {
        caught = (std::string(e.what()) == "worker boom");
    }

    CHECK(worker_threw.load(std::memory_order_acquire));
    CHECK(caught);

    // Pool must remain usable and have no stale worker_exception_ afterwards.
    std::atomic<int> after_sum{0};
    pool.parallel_for(16, [&](size_t idx) { after_sum.fetch_add(static_cast<int>(idx), std::memory_order_relaxed); });
    CHECK(after_sum.load() == 16 * 15 / 2);
}

void test_exception_from_caller_and_precedence() {
    upix::BoundedWorkerPool<true, 8> pool;
    const auto caller_tid = std::this_thread::get_id();

    // 1. Caller throws while workers finish cleanly.
    std::atomic<bool> worker_finished{false};
    bool caught_caller = false;
    try {
        pool.parallel_for(16, [&](size_t) {
            if (std::this_thread::get_id() == caller_tid) {
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
                throw CallerError("caller only");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            worker_finished.store(true, std::memory_order_release);
        });
    } catch (const CallerError& e) {
        caught_caller = (std::string(e.what()) == "caller only");
    }
    CHECK(caught_caller);
    if (pool.num_threads() > 1) {
        CHECK(worker_finished.load(std::memory_order_acquire));
    }

    // 2. Both caller and worker throw: caller_exception takes precedence over
    //    worker_exception_, and worker_exception_ must be cleared before return.
    if (pool.num_threads() > 1) {
        std::atomic<bool> caller_entered{false};
        std::atomic<bool> worker_threw{false};
        bool caught_caller_first = false;
        try {
            pool.parallel_for(32, [&](size_t) {
                if (std::this_thread::get_id() != caller_tid) {
                    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                    while (!caller_entered.load(std::memory_order_acquire) &&
                           std::chrono::steady_clock::now() < wait_deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    }
                    if (!worker_threw.exchange(true, std::memory_order_acq_rel)) {
                        throw WorkerError("worker secondary");
                    }
                    return;
                }
                caller_entered.store(true, std::memory_order_release);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (!worker_threw.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
                throw CallerError("caller primary");
            });
        } catch (const CallerError& e) {
            caught_caller_first = (std::string(e.what()) == "caller primary");
        }
        CHECK(caller_entered.load(std::memory_order_acquire));
        CHECK(worker_threw.load(std::memory_order_acquire));
        CHECK(caught_caller_first);

        // Next call must succeed without rethrowing the cleared worker exception.
        std::atomic<int> after_count{0};
        pool.parallel_for(8, [&](size_t) { after_count.fetch_add(1, std::memory_order_relaxed); });
        CHECK(after_count.load() == 8);
    }

    // 3. Inline fallback exception (reentrant) propagates and releases busy_.
    bool caught_reentrant = false;
    try {
        pool.parallel_for(4, [&](size_t) {
            if (std::this_thread::get_id() == caller_tid) {
                pool.parallel_for(4, [&](size_t inner) {
                    if (inner == 2) {
                        throw CallerError("reentrant inline");
                    }
                });
            }
        });
    } catch (const CallerError& e) {
        caught_reentrant = (std::string(e.what()) == "reentrant inline");
    }
    CHECK(caught_reentrant);

    std::atomic<int> post_reentrant{0};
    pool.parallel_for(8, [&](size_t) { post_reentrant.fetch_add(1, std::memory_order_relaxed); });
    CHECK(post_reentrant.load() == 8);
}

void test_lazy_spawn_idle_eviction_and_shutdown() {
    auto wait_for_idle = [](auto& pool) -> bool {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (std::chrono::steady_clock::now() < deadline) {
            const auto st = pool.stats();
            if (st.live_workers == 0 && st.running_threads == 0) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return false;
    };

    {
        upix::BoundedWorkerPool<true, 4> pool(std::chrono::milliseconds{25});
        CHECK(pool.idle_timeout() == std::chrono::milliseconds{25});
        CHECK(pool.live_worker_count() == 0);
        CHECK(pool.running_thread_count() == 0);

        for (int cycle = 0; cycle < 3; ++cycle) {
            std::atomic<int> hits{0};
            pool.parallel_for(32, [&](size_t) { hits.fetch_add(1, std::memory_order_relaxed); });
            CHECK(hits.load() == 32);
            CHECK(wait_for_idle(pool));
        }

        // set_idle_timeout clamps to >= 1ms and wakes sleepers cleanly.
        pool.set_idle_timeout(std::chrono::milliseconds{0});
        CHECK(pool.idle_timeout() == std::chrono::milliseconds{1});
        std::atomic<int> hits{0};
        pool.parallel_for(16, [&](size_t) { hits.fetch_add(1, std::memory_order_relaxed); });
        CHECK(hits.load() == 16);
        CHECK(wait_for_idle(pool));
    }

    // Immediate destruction right after active work (workers still alive).
    {
        upix::BoundedWorkerPool<false, 4> pool(std::chrono::milliseconds{30000});
        std::atomic<int> hits{0};
        pool.parallel_for(32, [&](size_t) noexcept { hits.fetch_add(1, std::memory_order_relaxed); });
        CHECK(hits.load() == 32);
    }
}

} // namespace

int main() {
    test_noexcept_contract_and_bounds();
    test_parallel_distribution<true>();
    test_parallel_distribution<false>();
    test_concurrent_inline_fallback<true>();
    test_concurrent_inline_fallback<false>();
    test_reentrant_inline_fallback<true>();
    test_reentrant_inline_fallback<false>();
    test_exception_from_worker_and_recovery();
    test_exception_from_caller_and_precedence();
    test_lazy_spawn_idle_eviction_and_shutdown();
    std::println("test_worker_pool: PASS");
    return 0;
}
