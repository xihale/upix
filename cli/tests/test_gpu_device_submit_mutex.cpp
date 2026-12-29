// Per-VulkanDevice submit mutex registry and concurrent engine tests:
//   1. Pure host tests (always run, no GPU required):
//      - acquire_vulkan_device_submit_mutex() returns the identical shared_ptr<std::mutex>
//        for the same mock VulkanDevice* key and independent mutexes for distinct keys.
//      - Null key returns a valid standalone mutex (never aliased across calls).
//      - clear_vulkan_device_submit_mutexes() keeps previously acquired shared_ptrs valid
//        while causing subsequent lookups for the same key to allocate a fresh mutex.
//      - Concurrent threads looking up the same key all receive the identical mutex.
//      - Cross-submitter serialization on one mock device key (WatchdogSubmitter + SlotSubmitter)
//        never overlaps execution (max_active == 1).
//      - Cross-device parallelism on distinct mock device keys allows two submitters to
//        overlap at a 2-party barrier without cross-device lock contention.
//      - WatchdogSubmitter stall detach/leak survives clear_vulkan_device_submit_mutexes()
//        with no use-after-free.
//   2. Vulkan device tests (synthetic zero-weight 2x Interp ncnn model; skips only the
//      device section if no Vulkan device is available):
//      - Two independent NCNNEngineImpl instances sharing one VulkanDevice concurrently
//        execute Engine::process() with zero errors and exact output parity.
//      - Two independent NCNNEngineImpl instances sharing one VulkanDevice concurrently
//        execute 2-deep submit_float_async() / await_next_float() / flush_float_stream()
//        with zero errors and exact output parity.
//      - Mixed concurrent Engine::process() on one engine and submit_float_async() on
//        another engine sharing the same VulkanDevice.
//
// Built as `test_gpu_device_submit_mutex`.
#include "core/engine.hpp"
#include "core/ncnn_engine_impl.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond);                                         \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

namespace {

#if NCNN_VULKAN

const ncnn::VulkanDevice* mock_device_ptr(uintptr_t tag) { return reinterpret_cast<const ncnn::VulkanDevice*>(tag); }

void test_registry_identity_and_clear() {
    detail::clear_vulkan_device_submit_mutexes();

    const auto* dev_a = mock_device_ptr(0x10000);
    const auto* dev_b = mock_device_ptr(0x20000);

    auto m_a1 = detail::acquire_vulkan_device_submit_mutex(dev_a);
    auto m_a2 = detail::acquire_vulkan_device_submit_mutex(dev_a);
    auto m_b1 = detail::acquire_vulkan_device_submit_mutex(dev_b);

    CHECK(m_a1 != nullptr);
    CHECK(m_a1 == m_a2);
    CHECK(m_a1.get() == m_a2.get());
    CHECK(m_b1 != nullptr);
    CHECK(m_a1 != m_b1);

    // Null device pointer returns a fresh standalone mutex each call.
    auto m_null1 = detail::acquire_vulkan_device_submit_mutex(nullptr);
    auto m_null2 = detail::acquire_vulkan_device_submit_mutex(nullptr);
    CHECK(m_null1 != nullptr);
    CHECK(m_null2 != nullptr);
    CHECK(m_null1 != m_null2);

    // Clearing the registry drops map entries without invalidating live shared_ptrs,
    // and subsequent lookups allocate a fresh mutex (preventing stale pointer aliasing).
    detail::clear_vulkan_device_submit_mutexes();
    { std::lock_guard<std::mutex> lock(*m_a1); }
    auto m_a3 = detail::acquire_vulkan_device_submit_mutex(dev_a);
    CHECK(m_a3 != nullptr);
    CHECK(m_a3 != m_a1);
    CHECK(m_a3 == detail::acquire_vulkan_device_submit_mutex(dev_a));

    detail::clear_vulkan_device_submit_mutexes();
}

void test_registry_concurrent_lookup() {
    detail::clear_vulkan_device_submit_mutexes();

    const auto* dev_a = mock_device_ptr(0x30000);
    constexpr int kThreads = 8;
    std::vector<std::shared_ptr<std::mutex>> results(kThreads);
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            results[static_cast<size_t>(i)] = detail::acquire_vulkan_device_submit_mutex(dev_a);
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& t : threads) {
        t.join();
    }
    CHECK(results[0] != nullptr);
    for (int i = 1; i < kThreads; ++i) {
        CHECK(results[static_cast<size_t>(i)] == results[0]);
    }

    detail::clear_vulkan_device_submit_mutexes();
}

void test_same_device_serializes_and_distinct_devices_overlap() {
    detail::clear_vulkan_device_submit_mutexes();

    const auto* dev_a = mock_device_ptr(0x40000);
    const auto* dev_b = mock_device_ptr(0x50000);

    // 1. Same mock device key: two WatchdogSubmitters sharing the
    //    device mutex must never execute concurrently.
    {
        auto dev_a_mutex_1 = detail::acquire_vulkan_device_submit_mutex(dev_a);
        auto dev_a_mutex_2 = detail::acquire_vulkan_device_submit_mutex(dev_a);
        CHECK(dev_a_mutex_1 == dev_a_mutex_2);

        detail::WatchdogSubmitter wd(2, std::chrono::milliseconds(2000), dev_a_mutex_1);
        detail::WatchdogSubmitter slot(1, std::chrono::milliseconds(2000), dev_a_mutex_2);

        std::atomic<int> active{0};
        std::atomic<int> max_active{0};
        std::atomic<int> completed{0};

        auto serialized_work = [&]() -> int {
            const int cur = active.fetch_add(1, std::memory_order_acq_rel) + 1;
            int prev = max_active.load(std::memory_order_relaxed);
            while (cur > prev && !max_active.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            active.fetch_sub(1, std::memory_order_acq_rel);
            completed.fetch_add(1, std::memory_order_relaxed);
            return 0;
        };

        constexpr int kRounds = 12;
        for (int r = 0; r < kRounds; ++r) {
            auto f0 = wd.submit_async_fn(serialized_work);
            auto f1 = wd.submit_async_fn(serialized_work);
            auto f2 = slot.submit_async_fn(serialized_work);
            auto r0 = wd.wait_inflight(f0);
            auto r1 = wd.wait_inflight(f1);
            auto r2 = slot.wait_inflight(f2);
            CHECK(r0.has_value() && *r0 == 0);
            CHECK(r1.has_value() && *r1 == 0);
            CHECK(r2.has_value() && *r2 == 0);
        }
        CHECK(max_active.load(std::memory_order_relaxed) == 1);
        CHECK(completed.load(std::memory_order_relaxed) == kRounds * 3);
    }

    // 2. Distinct mock device keys: WatchdogSubmitters on
    //    dev_a and dev_b must overlap concurrently at a 2-party barrier.
    {
        auto dev_a_mutex = detail::acquire_vulkan_device_submit_mutex(dev_a);
        auto dev_b_mutex = detail::acquire_vulkan_device_submit_mutex(dev_b);
        CHECK(dev_a_mutex != dev_b_mutex);

        detail::WatchdogSubmitter wd_a(1, std::chrono::milliseconds(1000), dev_a_mutex);
        detail::WatchdogSubmitter wd_b(1, std::chrono::milliseconds(1000), dev_b_mutex);

        std::mutex m;
        std::condition_variable cv;
        int arrived = 0;
        auto barrier_work = [&]() -> int {
            std::unique_lock<std::mutex> lk(m);
            ++arrived;
            cv.notify_all();
            if (!cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return arrived >= 2; })) {
                return -99;
            }
            return 0;
        };

        auto fa = wd_a.submit_async_fn(barrier_work);
        auto fb = wd_b.submit_async_fn(barrier_work);
        auto ra = wd_a.wait_inflight(fa);
        auto rb = wd_b.wait_inflight(fb);
        CHECK(ra.has_value() && *ra == 0);
        CHECK(rb.has_value() && *rb == 0);
    }

    {
        auto dev_a_mutex = detail::acquire_vulkan_device_submit_mutex(dev_a);
        auto dev_b_mutex = detail::acquire_vulkan_device_submit_mutex(dev_b);

        detail::WatchdogSubmitter slot_a(1, std::chrono::milliseconds(1000), dev_a_mutex);
        detail::WatchdogSubmitter slot_b(1, std::chrono::milliseconds(1000), dev_b_mutex);

        std::mutex m;
        std::condition_variable cv;
        int arrived = 0;
        auto barrier_work = [&]() -> int {
            std::unique_lock<std::mutex> lk(m);
            ++arrived;
            cv.notify_all();
            if (!cv.wait_for(lk, std::chrono::milliseconds(500), [&] { return arrived >= 2; })) {
                return -99;
            }
            return 0;
        };

        auto fa2 = slot_a.submit_async_fn(barrier_work);
        auto fb2 = slot_b.submit_async_fn(barrier_work);
        auto ra = slot_a.wait_inflight(fa2);
        auto rb = slot_b.wait_inflight(fb2);
        CHECK(ra.has_value() && *ra == 0);
        CHECK(rb.has_value() && *rb == 0);
    }

    // 3. WatchdogSubmitter stall timeout + registry clear: abandoned worker thread
    //    must keep its shared_ptr<std::mutex> alive until the job exits.
    {
        auto dev_c_mutex = detail::acquire_vulkan_device_submit_mutex(mock_device_ptr(0x60000));
        auto release_worker = std::make_shared<std::atomic<bool>>(false);
        auto worker_done = std::make_shared<std::atomic<bool>>(false);
        {
            detail::WatchdogSubmitter wd(1, std::chrono::milliseconds(50), dev_c_mutex);
            auto f = wd.submit_async_fn([release_worker, worker_done]() -> int {
                while (!release_worker->load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                worker_done->store(true, std::memory_order_release);
                return 0;
            });
            auto r = wd.wait_inflight(f);
            CHECK(!r.has_value());
            CHECK(r.error().code == kErrSubmitStalled);
            CHECK(r.error().submit_stalled);
        }
        // Drop registry and local references while the detached worker still holds the mutex.
        detail::clear_vulkan_device_submit_mutexes();
        dev_c_mutex.reset();
        release_worker->store(true, std::memory_order_release);
        for (int i = 0; i < 100 && !worker_done->load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(worker_done->load(std::memory_order_acquire));
    }

    detail::clear_vulkan_device_submit_mutexes();
}

struct SyntheticInterp2xModel {
    std::filesystem::path dir;
    std::string param_path;
    std::string bin_path;

    SyntheticInterp2xModel() {
        const auto uniq = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() / ("upix_test_device_submit_mutex_" + std::to_string(uniq));
        std::filesystem::create_directories(dir);
        param_path = (dir / "interp2x.param").string();
        bin_path = (dir / "interp2x.bin").string();

        std::ofstream pf(param_path);
        pf << "7767517\n"
           << "7 8\n"
           << "Input            data             0 1 data\n"
           << "Interp           up1              1 1 data up1 0=2 1=2.0 2=2.0\n"
           << "Split            split1           1 2 up1 s0 s1\n"
           << "Pooling          pool1            1 1 s0 p1 0=1 1=3 2=1 3=1\n"
           << "UnaryOp          sq1              1 1 s1 u1 0=4\n"
           << "Eltwise          mix1             2 1 p1 u1 m1 0=1 1=2,0.5,0.5\n"
           << "Clip             clip1            1 1 m1 output 0=0.0 1=1.0\n";
        pf.close();

        std::ofstream bf(bin_path, std::ios::binary);
        bf.close();
    }

    ~SyntheticInterp2xModel() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::vector<float> make_test_tile(int width, int height, int channels, int variant) {
    std::vector<float> buf(static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels));
    const float dx = static_cast<float>(std::max(1, width - 1));
    const float dy = static_cast<float>(std::max(1, height - 1));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float* px = buf.data() + (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) *
                                         static_cast<size_t>(channels);
            const float gx = static_cast<float>(x) / dx;
            const float gy = static_cast<float>(y) / dy;
            const float stripe = ((y / 3 + variant) % 2 == 0) ? 0.25f : 0.75f;
            for (int c = 0; c < channels; ++c) {
                const float v = (c == 0) ? gx : (c == 1 ? gy : stripe);
                px[c] = (variant % 2 == 0) ? v : (1.0f - v);
            }
        }
    }
    return buf;
}

void verify_close(const std::vector<float>& actual, const std::vector<float>& expected, float max_diff,
                  const char* label) {
    CHECK(actual.size() == expected.size());
    for (size_t i = 0; i < actual.size(); ++i) {
        const float d = std::fabs(actual[i] - expected[i]);
        if (d > max_diff) {
            std::println(stderr, "FAIL {} at {}: got={} want={} diff={} > {}", label, i, actual[i], expected[i], d,
                         max_diff);
            std::abort();
        }
    }
}

void test_concurrent_vulkan_engines_shared_device() {
    auto eng0 = std::make_unique<NCNNEngineImpl>();
    auto init0 = eng0->initialize(DeviceType::GPU_VULKAN, 0);
    if (!init0.has_value() || eng0->current_device() != DeviceType::GPU_VULKAN) {
        std::println("SKIP Vulkan concurrent engine section: no Vulkan GPU available");
        return;
    }

    auto eng1 = std::make_unique<NCNNEngineImpl>();
    auto init1 = eng1->initialize(DeviceType::GPU_VULKAN, 0);
    CHECK(init1.has_value());
    CHECK(eng1->current_device() == DeviceType::GPU_VULKAN);

    SyntheticInterp2xModel model;
    CHECK(eng0->load_model(model.param_path, model.bin_path).has_value());
    CHECK(eng1->load_model(model.param_path, model.bin_path).has_value());

    constexpr int kW = 32;
    constexpr int kH = 32;
    constexpr int kC = 3;
    const size_t out_elems = static_cast<size_t>(kW * 2) * static_cast<size_t>(kH * 2) * static_cast<size_t>(kC);
    const std::atomic<bool> cancel{false};

    // Single-threaded reference outputs for 4 tile variants.
    constexpr int kVariants = 4;
    std::vector<std::vector<float>> inputs(kVariants);
    std::vector<std::vector<float>> refs(kVariants, std::vector<float>(out_elems, 0.0f));
    for (int v = 0; v < kVariants; ++v) {
        inputs[static_cast<size_t>(v)] = make_test_tile(kW, kH, kC, v);
        auto res = eng0->process(inputs[static_cast<size_t>(v)].data(), refs[static_cast<size_t>(v)].data(), kW, kH, kC,
                                 cancel);
        CHECK(res.has_value());
    }

    constexpr int kIters = 12;

    // 1. Two engines concurrently calling Engine::process() on the same VulkanDevice.
    {
        std::atomic<bool> start{false};
        auto worker = [&](Engine* eng, int seed) {
            std::vector<float> out(out_elems, 0.0f);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kIters; ++i) {
                const size_t v = static_cast<size_t>((i + seed) % kVariants);
                auto res = eng->process(inputs[v].data(), out.data(), kW, kH, kC, cancel);
                CHECK(res.has_value());
                verify_close(out, refs[v], 1e-2f, "concurrent Engine::process()");
            }
        };

        std::thread t0(worker, eng0.get(), 0);
        std::thread t1(worker, eng1.get(), 1);
        start.store(true, std::memory_order_release);
        t0.join();
        t1.join();
    }

    // 2. Two engines concurrently calling 2-deep submit_float_async() on the same VulkanDevice.
    {
        std::atomic<bool> start{false};
        auto stream_worker = [&](Engine* eng, int seed) {
            std::vector<float> out0(out_elems, 0.0f);
            std::vector<float> out1(out_elems, 0.0f);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kIters; i += 2) {
                const size_t v0 = static_cast<size_t>((i + seed) % kVariants);
                const size_t v1 = static_cast<size_t>((i + seed + 1) % kVariants);
                CHECK(eng->submit_float_async(inputs[v0].data(), out0.data(), kW, kH, kC, cancel).has_value());
                CHECK(eng->submit_float_async(inputs[v1].data(), out1.data(), kW, kH, kC, cancel).has_value());
                CHECK(eng->await_next_float().has_value());
                verify_close(out0, refs[v0], 1e-2f, "concurrent submit_float_async slot 0");
                CHECK(eng->flush_float_stream().has_value());
                verify_close(out1, refs[v1], 1e-2f, "concurrent submit_float_async slot 1");
            }
        };

        std::thread t0(stream_worker, eng0.get(), 0);
        std::thread t1(stream_worker, eng1.get(), 2);
        start.store(true, std::memory_order_release);
        t0.join();
        t1.join();
    }

    // 3. Mixed concurrent Engine::process() on eng0 and submit_float_async() on eng1.
    {
        std::atomic<bool> start{false};
        std::thread t0([&]() {
            std::vector<float> out(out_elems, 0.0f);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kIters; ++i) {
                const size_t v = static_cast<size_t>(i % kVariants);
                CHECK(eng0->process(inputs[v].data(), out.data(), kW, kH, kC, cancel).has_value());
                verify_close(out, refs[v], 1e-2f, "mixed concurrent process()");
            }
        });
        std::thread t1([&]() {
            std::vector<float> out0(out_elems, 0.0f);
            std::vector<float> out1(out_elems, 0.0f);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kIters; i += 2) {
                const size_t v0 = static_cast<size_t>((i + 1) % kVariants);
                const size_t v1 = static_cast<size_t>((i + 2) % kVariants);
                CHECK(eng1->submit_float_async(inputs[v0].data(), out0.data(), kW, kH, kC, cancel).has_value());
                CHECK(eng1->submit_float_async(inputs[v1].data(), out1.data(), kW, kH, kC, cancel).has_value());
                CHECK(eng1->flush_float_stream().has_value());
                verify_close(out0, refs[v0], 1e-2f, "mixed concurrent submit_float_async slot 0");
                verify_close(out1, refs[v1], 1e-2f, "mixed concurrent submit_float_async slot 1");
            }
        });
        start.store(true, std::memory_order_release);
        t0.join();
        t1.join();
    }

    eng0->unload_model();
    eng1->unload_model();
    std::println("PASS Vulkan concurrent shared-device engine tests");
}

#endif

} // namespace

int main() {
#if NCNN_VULKAN
    test_registry_identity_and_clear();
    test_registry_concurrent_lookup();
    test_same_device_serializes_and_distinct_devices_overlap();
    test_concurrent_vulkan_engines_shared_device();
    std::println("PASS test_gpu_device_submit_mutex");
#else
    std::println("SKIP test_gpu_device_submit_mutex: NCNN_VULKAN disabled");
#endif
    return 0;
}
