// Async 2-deep Vulkan float stream tests:
//   1. Pure host tests (always run, no GPU required):
//      - UPIX_GPU_STAGING_BUDGET_MB / UPIX_GPU_FORCE_BUDGET_MB env caching and
//        detail::reset_gpu_env_budget_caches().
//      - detail::WatchdogSubmitter(2, timeout) concurrent 2-deep overlap,
//        non-zero error return, and watchdog stall timeout.
//      - Base Engine synchronous depth-1 fallback for submit_float_async /
//        await_next_float / flush_float_stream.
//   2. Vulkan device tests (using a synthetic zero-weight 2x Interp ncnn model;
//      skips only the device section if no Vulkan device is available):
//      - 2-deep async float stream parity vs Engine::process() across 1, 3, 4
//        channels and aligned/unaligned shapes, verifying strict FIFO order.
//      - Engine::process_batch() parity for batch sizes 1, 2, 3, 4.
//      - Queue-full guard (code 19) and flush_float_stream() drain.
//      - Repeated load_model() / unload_model() cycles (allocator reclamation).
//      - Mid-stream cancellation.
//      - Fault injection on both slot 0 and slot 1 (transient_gpu device loss
//        and watchdog submit_stalled abandon-and-leak) in isolated child procs.
//
// Built as `test_gpu_float_stream`.
#include "core/engine.hpp"
#include "core/gpu_retry.hpp"
#include "core/ncnn_engine_impl.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "core/vulkan_shaders.hpp"
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <vector>
#include <expected>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

void set_env_var(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct ScopedEnv {
    std::string name;
    bool had_old = false;
    std::string old_val;

    explicit ScopedEnv(const char* n) : name(n) {
        const char* cur = std::getenv(n);
        if (cur != nullptr) {
            had_old = true;
            old_val = cur;
        }
    }

    ~ScopedEnv() {
        set_env_var(name.c_str(), had_old ? old_val.c_str() : nullptr);
    }
};

// Minimal mock Engine to verify the base class synchronous depth-1 defaults.
class MockSyncEngine final : public Engine {
public:
    auto initialize(DeviceType, int) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        ++process_calls;
        const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
        for (size_t i = 0; i < n; ++i) {
            output[i] = input[i] * 2.0f + 1.0f;
        }
        return {};
    }
    auto benchmark(int) -> float override { return 0.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "mock"; }
    int get_scale_factor() const override { return 1; }

    int process_calls = 0;
};

void test_base_engine_sync_fallback() {
    MockSyncEngine eng;
    CHECK(eng.float_stream_depth() == 1);

    const std::atomic<bool> no_cancel{false};
    const std::atomic<bool> do_cancel{true};
    std::vector<float> in = {1.0f, 2.0f, 3.0f};
    std::vector<float> out(3, 0.0f);

    // Empty await/flush are no-ops.
    CHECK(eng.await_next_float().has_value());
    CHECK(eng.flush_float_stream().has_value());

    // Submit executes synchronously and marks pending.
    CHECK(eng.submit_float_async(in.data(), out.data(), 1, 1, 3, no_cancel).has_value());
    CHECK(eng.process_calls == 1);
    CHECK(std::fabs(out[0] - 3.0f) < 1e-6f);
    CHECK(std::fabs(out[2] - 7.0f) < 1e-6f);

    // Second submit before await returns queue-full (code 19).
    auto full = eng.submit_float_async(in.data(), out.data(), 1, 1, 3, no_cancel);
    CHECK(!full.has_value());
    CHECK(full.error().code == 19);

    // Await clears pending, allowing another submit.
    CHECK(eng.await_next_float().has_value());
    CHECK(eng.submit_float_async(in.data(), out.data(), 1, 1, 3, no_cancel).has_value());
    CHECK(eng.process_calls == 2);
    CHECK(eng.flush_float_stream().has_value());

    // Cancellation propagates code 3.
    auto cancelled = eng.submit_float_async(in.data(), out.data(), 1, 1, 3, do_cancel);
    CHECK(!cancelled.has_value());
    CHECK(cancelled.error().code == 3);
}

#if NCNN_VULKAN
void test_env_budget_caching() {
    ScopedEnv save_staging("UPIX_GPU_STAGING_BUDGET_MB");
    ScopedEnv save_force("UPIX_GPU_FORCE_BUDGET_MB");

    set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "32");
    set_env_var("UPIX_GPU_FORCE_BUDGET_MB", "256");
    detail::reset_gpu_env_budget_caches();

    CHECK(detail::gpu_staging_retention_budget_bytes() == 32ULL * 1024 * 1024);
    auto force1 = detail::cached_gpu_force_budget_mb();
    CHECK(force1.has_value() && *force1 == 256ULL);

    // Changing env without resetting caches must return cached values (no per-tile getenv).
    set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "64");
    set_env_var("UPIX_GPU_FORCE_BUDGET_MB", "512");
    CHECK(detail::gpu_staging_retention_budget_bytes() == 32ULL * 1024 * 1024);
    auto force2 = detail::cached_gpu_force_budget_mb();
    CHECK(force2.has_value() && *force2 == 256ULL);

    // Resetting caches picks up updated env values.
    detail::reset_gpu_env_budget_caches();
    CHECK(detail::gpu_staging_retention_budget_bytes() == 64ULL * 1024 * 1024);
    auto force3 = detail::cached_gpu_force_budget_mb();
    CHECK(force3.has_value() && *force3 == 512ULL);

    // Unsetting UPIX_GPU_FORCE_BUDGET_MB clears it after reset.
    set_env_var("UPIX_GPU_FORCE_BUDGET_MB", nullptr);
    detail::reset_gpu_env_budget_caches();
    CHECK(!detail::cached_gpu_force_budget_mb().has_value());

    // Restore original env and reset caches on exit.
    set_env_var("UPIX_GPU_STAGING_BUDGET_MB", save_staging.had_old ? save_staging.old_val.c_str() : nullptr);
    set_env_var("UPIX_GPU_FORCE_BUDGET_MB", save_force.had_old ? save_force.old_val.c_str() : nullptr);
    detail::reset_gpu_env_budget_caches();
}

void test_watchdog_submitter_two_deep() {
    // 1. Verify two-deep concurrent overlap: both jobs wait at a 2-party barrier.
    //    A single-worker submitter would deadlock and trip the 500ms timeout.
    {
        detail::WatchdogSubmitter submitter(2, std::chrono::milliseconds(500));
        std::mutex m;
        std::condition_variable cv;
        int arrived = 0;

        auto barrier_job = [&]() -> int {
            std::unique_lock<std::mutex> lk(m);
            ++arrived;
            cv.notify_all();
            if (!cv.wait_for(lk, std::chrono::milliseconds(400), [&] { return arrived >= 2; })) {
                return -99;
            }
            return 0;
        };

        auto f0 = submitter.submit_async_fn(barrier_job);
        auto f1 = submitter.submit_async_fn(barrier_job);
        auto r0 = submitter.wait_inflight(f0);
        auto r1 = submitter.wait_inflight(f1);
        CHECK(r0.has_value() && *r0 == 0);
        CHECK(r1.has_value() && *r1 == 0);
    }

    // 2. Verify non-zero return propagation.
    {
        detail::WatchdogSubmitter submitter(2, std::chrono::milliseconds(500));
        auto f = submitter.submit_async_fn([]() -> int { return -4; });
        auto r = submitter.wait_inflight(f);
        CHECK(r.has_value() && *r == -4);
    }

    // 3. Verify watchdog stall timeout returns kErrSubmitStalled without hanging.
    {
        detail::WatchdogSubmitter submitter(2, std::chrono::milliseconds(80));
        auto f = submitter.submit_async_fn([]() -> int {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            return 0;
        });
        auto r = submitter.wait_inflight(f);
        CHECK(!r.has_value());
        CHECK(r.error().code == kErrSubmitStalled);
        CHECK(r.error().submit_stalled);
        CHECK(!r.error().transient_gpu);
    }
}

void test_slot_submitter_two_deep() {
    // 1. Verify two dedicated per-slot submitters overlap concurrently at a 2-party barrier.
    {
        detail::SlotSubmitter slot0(std::chrono::milliseconds(500));
        detail::SlotSubmitter slot1(std::chrono::milliseconds(500));
        std::mutex m;
        std::condition_variable cv;
        int arrived = 0;

        auto barrier_job = [&]() -> int {
            std::unique_lock<std::mutex> lk(m);
            ++arrived;
            cv.notify_all();
            if (!cv.wait_for(lk, std::chrono::milliseconds(400), [&] { return arrived >= 2; })) {
                return -99;
            }
            return 0;
        };

        slot0.submit_async_fn(barrier_job);
        slot1.submit_async_fn(barrier_job);
        auto r0 = slot0.wait_inflight();
        auto r1 = slot1.wait_inflight();
        CHECK(r0.has_value() && *r0 == 0);
        CHECK(r1.has_value() && *r1 == 0);

        // Verify repeated submissions reuse the persistent worker cleanly.
        for (int iter = 0; iter < 16; ++iter) {
            slot0.submit_async_fn([iter]() -> int { return iter; });
            auto ri = slot0.wait_inflight();
            CHECK(ri.has_value() && *ri == iter);
        }
    }

    // 2. Verify non-zero return propagation.
    {
        detail::SlotSubmitter slot(std::chrono::milliseconds(500));
        slot.submit_async_fn([]() -> int { return -4; });
        auto r = slot.wait_inflight();
        CHECK(r.has_value() && *r == -4);
    }

    // 3. Verify watchdog stall timeout returns kErrSubmitStalled without hanging.
    {
        detail::SlotSubmitter slot(std::chrono::milliseconds(80));
        slot.submit_async_fn([]() -> int {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            return 0;
        });
        auto r = slot.wait_inflight();
        CHECK(!r.has_value());
        CHECK(r.error().code == kErrSubmitStalled);
        CHECK(r.error().submit_stalled);
        CHECK(!r.error().transient_gpu);
    }
}

std::vector<float> make_tile_input(int width, int height, int channels, int variant) {
    std::vector<float> buf(static_cast<size_t>(width) * static_cast<size_t>(height) *
                           static_cast<size_t>(channels));
    const float denom_x = static_cast<float>(std::max(1, width - 1));
    const float denom_y = static_cast<float>(std::max(1, height - 1));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float* px = buf.data() +
                        (static_cast<size_t>(y) * static_cast<size_t>(width) +
                         static_cast<size_t>(x)) *
                            static_cast<size_t>(channels);
            const float gx = static_cast<float>(x) / denom_x;
            const float gy = static_cast<float>(y) / denom_y;
            const float stripe = ((y / 3 + variant) % 2 == 0) ? 0.2f : 0.8f;
            for (int c = 0; c < channels; ++c) {
                const float base = (c == 0) ? gx : (c == 1 ? gy : (c == 2 ? stripe : 0.5f * (gx + gy)));
                px[c] = (variant % 2 == 0) ? base : (1.0f - base);
            }
        }
    }
    return buf;
}

enum class SyntheticModelKind {
    Plain,
    Prepad,
    MultiLayer,
};

struct SyntheticModelFiles {
    std::filesystem::path dir;
    std::string param_path;
    std::string bin_path;

    explicit SyntheticModelFiles(SyntheticModelKind kind = SyntheticModelKind::Plain) {
        const auto uniq = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string tag = (kind == SyntheticModelKind::Prepad)
                                    ? "prepad_"
                                    : (kind == SyntheticModelKind::MultiLayer ? "multilayer_" : "plain_");
        dir = std::filesystem::temp_directory_path() / ("upix_test_float_stream_" + tag + std::to_string(uniq));
        std::filesystem::create_directories(dir);
        param_path = (dir / "interp2x.param").string();
        bin_path = (dir / "interp2x.bin").string();

        // Zero-weight 2x upscalers: valid for 1, 3, and 4 channels.
        // - Prepad: Crop(36, 36, -36, -36) triggers model_prepadding_ = 18.
        // - MultiLayer: 6 chained compute layers allocating multiple intermediate
        //   feature maps (up1, p1, u1, m1) to catch cross-slot VRAM aliasing.
        std::ofstream pf(param_path);
        if (kind == SyntheticModelKind::Prepad) {
            pf << "7767517\n"
               << "3 3\n"
               << "Input            data             0 1 data\n"
               << "Interp           up               1 1 data up 0=1 1=2.0 2=2.0\n"
               << "Crop             crop             1 1 up output 0=36 1=36 2=0 3=-233 4=-233 5=-233 6=36 7=36 8=0\n";
        } else if (kind == SyntheticModelKind::MultiLayer) {
            pf << "7767517\n"
               << "7 8\n"
               << "Input            data             0 1 data\n"
               << "Interp           up1              1 1 data up1 0=2 1=2.0 2=2.0\n"
               << "Split            split1           1 2 up1 s0 s1\n"
               << "Pooling          pool1            1 1 s0 p1 0=1 1=3 2=1 3=1\n"
               << "UnaryOp          sq1              1 1 s1 u1 0=4\n"
               << "Eltwise          mix1             2 1 p1 u1 m1 0=1 1=2,0.5,0.5\n"
               << "Clip             clip1            1 1 m1 output 0=0.0 1=1.0\n";
        } else {
            pf << "7767517\n"
               << "2 2\n"
               << "Input            data             0 1 data\n"
               << "Interp           up               1 1 data output 0=1 1=2.0 2=2.0\n";
        }
        pf.close();

        std::ofstream bf(bin_path, std::ios::binary);
        bf.close();
    }

    ~SyntheticModelFiles() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void verify_close(const std::vector<float>& actual, const std::vector<float>& expected,
                  float max_diff, const char* label) {
    CHECK(actual.size() == expected.size());
    float worst = 0.0f;
    for (size_t i = 0; i < actual.size(); ++i) {
        const float d = std::fabs(actual[i] - expected[i]);
        if (d > worst) {
            worst = d;
        }
    }
    if (worst > max_diff) {
        std::println(stderr, "FAIL {}: max diff {} exceeds {}", label, worst, max_diff);
        std::abort();
    }
}

#if !defined(_WIN32)
// Runs a fault-injection check in a freshly exec'd child process because
// UPIX_TEST_INJECT_FLOAT_STREAM_* are parsed once per process, stall tests
// intentionally leak the stalled GPU context, and forking without exec after
// Vulkan/llvmpipe thread creation can deadlock the driver.
int run_fault_injection_worker(const std::string& param_path,
                               const std::string& bin_path,
                               bool expect_stall) {
    std::unique_ptr<Engine> eng = std::make_unique<NCNNEngineImpl>();
    auto init = eng->initialize(DeviceType::GPU_VULKAN);
    if (!init.has_value() || eng->current_device() != DeviceType::GPU_VULKAN) {
        return 0;
    }
    if (!eng->load_model(param_path, bin_path).has_value()) {
        return 2;
    }
    const std::atomic<bool> cancel{false};
    const int w = 16;
    const int h = 16;
    const int c = 3;
    const size_t out_elems = static_cast<size_t>(w * 2) * static_cast<size_t>(h * 2) * static_cast<size_t>(c);
    auto in0 = make_tile_input(w, h, c, 0);
    auto in1 = make_tile_input(w, h, c, 1);
    std::vector<float> out0(out_elems, 0.0f);
    std::vector<float> out1(out_elems, 0.0f);

    if (!eng->submit_float_async(in0.data(), out0.data(), w, h, c, cancel).has_value()) {
        return 3;
    }
    if (!eng->submit_float_async(in1.data(), out1.data(), w, h, c, cancel).has_value()) {
        return 4;
    }
    auto flush = eng->flush_float_stream();
    if (flush.has_value()) {
        return 5;
    }
    const EngineError& err = flush.error();
    if (expect_stall) {
        if (!err.submit_stalled || err.transient_gpu || err.code != kErrSubmitStalled) {
            return 6;
        }
        // Abandon-and-leak policy: leak engine on stall and exit cleanly.
        (void)eng.release();
        _exit(0);
    }
    if (!err.transient_gpu || err.submit_stalled) {
        return 7;
    }
    eng->unload_model();
    return 0;
}

void run_fault_injection_child(const char* self_exe,
                               const SyntheticModelFiles& model,
                               const char* env_name,
                               const char* slot_str,
                               bool expect_stall) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        set_env_var(env_name, slot_str);
        if (expect_stall) {
            set_env_var("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "5");
        }
        execl(self_exe, self_exe, "--fault-child",
              model.param_path.c_str(), model.bin_path.c_str(),
              expect_stall ? "stall" : "fail", nullptr);
        _exit(127);
    }

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::println(stderr, "FAIL fault injection {}={}: child status={} exit={}",
                     env_name, slot_str, status, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        std::abort();
    }
}
#endif

void test_vulkan_float_stream(const char* self_exe) {
    SyntheticModelFiles model;

    std::unique_ptr<Engine> eng = std::make_unique<NCNNEngineImpl>();
    auto init = eng->initialize(DeviceType::GPU_VULKAN);
    if (!init.has_value() || eng->current_device() != DeviceType::GPU_VULKAN) {
        std::println("SKIP: Vulkan device not available for device float stream tests");
        return;
    }

    auto loaded = eng->load_model(model.param_path, model.bin_path);
    CHECK(loaded.has_value());
    CHECK(eng->float_stream_depth() == 2);
    const int scale = eng->get_scale_factor();
    CHECK(scale == 2);

    const std::atomic<bool> cancel{false};

    // 1. Two-deep async stream parity vs Engine::process() across 1, 3, 4 channels
    //    and aligned + unaligned shapes, verifying strict FIFO order.
    struct Shape {
        int w;
        int h;
        const char* name;
    };
    const Shape shapes[] = {
        {32, 32, "aligned-32x32"},
        {37, 29, "unaligned-37x29"},
    };

    for (int channels : {1, 3, 4}) {
        for (const Shape& shape : shapes) {
            const size_t out_elems = static_cast<size_t>(shape.w * scale) *
                                     static_cast<size_t>(shape.h * scale) *
                                     static_cast<size_t>(channels);
            constexpr size_t kTiles = 4;
            std::vector<std::vector<float>> inputs;
            std::vector<std::vector<float>> refs(kTiles, std::vector<float>(out_elems, -1.0f));
            std::vector<std::vector<float>> streamed(kTiles, std::vector<float>(out_elems, -1.0f));
            for (size_t t = 0; t < kTiles; ++t) {
                inputs.push_back(make_tile_input(shape.w, shape.h, channels, static_cast<int>(t)));
                CHECK(eng->process(inputs[t].data(), refs[t].data(), shape.w, shape.h, channels, cancel).has_value());
            }

            // Drive 2-deep FIFO pipeline manually.
            size_t inflight = 0;
            for (size_t t = 0; t < kTiles; ++t) {
                if (inflight == eng->float_stream_depth()) {
                    CHECK(eng->await_next_float().has_value());
                    --inflight;
                }
                CHECK(eng->submit_float_async(inputs[t].data(), streamed[t].data(),
                                              shape.w, shape.h, channels, cancel).has_value());
                ++inflight;
            }
            CHECK(eng->flush_float_stream().has_value());

            for (size_t t = 0; t < kTiles; ++t) {
                verify_close(streamed[t], refs[t], 1e-3f, shape.name);
            }
        }
    }

    // 1b. Repeated 2-deep 32x32 stress iterations across 1, 3, and 4 channels
    //     to exercise elempack != 1 unpacking keepalive and repeated slot handoffs.
    for (int channels : {1, 3, 4}) {
        constexpr int kStressW = 32;
        constexpr int kStressH = 32;
        constexpr size_t kStressTiles = 24;
        const size_t out_elems = static_cast<size_t>(kStressW * scale) * static_cast<size_t>(kStressH * scale) *
                                 static_cast<size_t>(channels);
        std::vector<std::vector<float>> ref_inputs(2);
        std::vector<std::vector<float>> refs(2, std::vector<float>(out_elems, -1.0f));
        for (size_t v = 0; v < 2; ++v) {
            ref_inputs[v] = make_tile_input(kStressW, kStressH, channels, static_cast<int>(v));
            CHECK(eng->process(ref_inputs[v].data(), refs[v].data(), kStressW, kStressH, channels, cancel).has_value());
        }

        std::vector<std::vector<float>> streamed(kStressTiles, std::vector<float>(out_elems, -1.0f));
        size_t inflight = 0;
        for (size_t t = 0; t < kStressTiles; ++t) {
            if (inflight == eng->float_stream_depth()) {
                CHECK(eng->await_next_float().has_value());
                --inflight;
            }
            CHECK(eng->submit_float_async(ref_inputs[t & 1].data(), streamed[t].data(), kStressW, kStressH, channels,
                                          cancel)
                      .has_value());
            ++inflight;
        }
        CHECK(eng->flush_float_stream().has_value());

        for (size_t t = 0; t < kStressTiles; ++t) {
            verify_close(streamed[t], refs[t & 1], 1e-3f, "stress-32x32");
        }
    }

    // 2. process_batch() parity for batch sizes 1, 2, 3, 4.
    {
        const int w = 37;
        const int h = 29;
        const int c = 3;
        const size_t out_elems = static_cast<size_t>(w * scale) * static_cast<size_t>(h * scale) * static_cast<size_t>(c);
        std::vector<std::vector<float>> inputs;
        std::vector<std::vector<float>> refs(4, std::vector<float>(out_elems, -1.0f));
        for (size_t t = 0; t < 4; ++t) {
            inputs.push_back(make_tile_input(w, h, c, static_cast<int>(t)));
            CHECK(eng->process(inputs[t].data(), refs[t].data(), w, h, c, cancel).has_value());
        }

        for (size_t batch_size : {size_t{1}, size_t{2}, size_t{3}, size_t{4}}) {
            std::vector<const float*> in_ptrs;
            std::vector<std::vector<float>> outs(batch_size, std::vector<float>(out_elems, -1.0f));
            std::vector<float*> out_ptrs;
            for (size_t t = 0; t < batch_size; ++t) {
                in_ptrs.push_back(inputs[t].data());
                out_ptrs.push_back(outs[t].data());
            }
            CHECK(eng->process_batch(in_ptrs, out_ptrs, w, h, c, cancel).has_value());
            for (size_t t = 0; t < batch_size; ++t) {
                verify_close(outs[t], refs[t], 1e-3f, "process_batch");
            }
        }
    }

    // 3. Queue-full guard (code 19) and flush drain.
    {
        const int w = 16;
        const int h = 16;
        const int c = 3;
        const size_t out_elems = static_cast<size_t>(w * scale) * static_cast<size_t>(h * scale) * static_cast<size_t>(c);
        auto in0 = make_tile_input(w, h, c, 0);
        auto in1 = make_tile_input(w, h, c, 1);
        auto in2 = make_tile_input(w, h, c, 2);
        std::vector<float> out0(out_elems, 0.0f);
        std::vector<float> out1(out_elems, 0.0f);
        std::vector<float> out2(out_elems, 0.0f);

        CHECK(eng->submit_float_async(in0.data(), out0.data(), w, h, c, cancel).has_value());
        CHECK(eng->submit_float_async(in1.data(), out1.data(), w, h, c, cancel).has_value());
        auto third = eng->submit_float_async(in2.data(), out2.data(), w, h, c, cancel);
        CHECK(!third.has_value());
        CHECK(third.error().code == 19);
        CHECK(eng->flush_float_stream().has_value());
    }

    // 4. Mid-stream cancellation.
    {
        const int w = 16;
        const int h = 16;
        const int c = 3;
        const size_t out_elems = static_cast<size_t>(w * scale) * static_cast<size_t>(h * scale) * static_cast<size_t>(c);
        auto in0 = make_tile_input(w, h, c, 0);
        std::vector<float> out0(out_elems, 0.0f);
        std::vector<float> out1(out_elems, 0.0f);
        std::atomic<bool> mid_cancel{false};
        CHECK(eng->submit_float_async(in0.data(), out0.data(), w, h, c, mid_cancel).has_value());
        mid_cancel.store(true);
        auto second = eng->submit_float_async(in0.data(), out1.data(), w, h, c, mid_cancel);
        CHECK(!second.has_value());
        CHECK(second.error().code == 3);
        CHECK(eng->flush_float_stream().has_value());
    }

    // 5. Repeated load_model() / unload_model() cycles verifying clean reclamation.
    for (int cycle = 0; cycle < 3; ++cycle) {
        eng->unload_model();
        CHECK(eng->load_model(model.param_path, model.bin_path).has_value());
        const int w = 16;
        const int h = 16;
        const int c = 3;
        const size_t out_elems = static_cast<size_t>(w * scale) * static_cast<size_t>(h * scale) * static_cast<size_t>(c);
        auto in0 = make_tile_input(w, h, c, cycle);
        auto in1 = make_tile_input(w, h, c, cycle + 1);
        std::vector<float> out0(out_elems, 0.0f);
        std::vector<float> out1(out_elems, 0.0f);
        CHECK(eng->submit_float_async(in0.data(), out0.data(), w, h, c, cancel).has_value());
        CHECK(eng->submit_float_async(in1.data(), out1.data(), w, h, c, cancel).has_value());
        CHECK(eng->flush_float_stream().has_value());
    }

    // 5b. Prepadded model (model_prepadding_ = 18) GPU prepadding parity for
    //     process_batch() and 2-deep submit_float_async() vs CPU reference.
    {
        SyntheticModelFiles prepad_model(SyntheticModelKind::Prepad);
        eng->unload_model();
        CHECK(eng->load_model(prepad_model.param_path, prepad_model.bin_path).has_value());
        CHECK(eng->get_scale_factor() == 2);

        std::unique_ptr<Engine> cpu_eng = std::make_unique<NCNNEngineImpl>();
        CHECK(cpu_eng->initialize(DeviceType::CPU).has_value());
        CHECK(cpu_eng->load_model(prepad_model.param_path, prepad_model.bin_path).has_value());

        for (int channels : {1, 3, 4}) {
            for (const Shape& shape : shapes) {
                const size_t out_elems = static_cast<size_t>(shape.w * scale) *
                                         static_cast<size_t>(shape.h * scale) *
                                         static_cast<size_t>(channels);
                constexpr size_t kBatch = 4;
                std::vector<std::vector<float>> inputs;
                std::vector<std::vector<float>> cpu_refs(kBatch, std::vector<float>(out_elems, -1.0f));
                std::vector<std::vector<float>> gpu_single(kBatch, std::vector<float>(out_elems, -1.0f));
                std::vector<std::vector<float>> gpu_batch(kBatch, std::vector<float>(out_elems, -1.0f));
                std::vector<const float*> in_ptrs;
                std::vector<float*> out_ptrs;
                for (size_t t = 0; t < kBatch; ++t) {
                    inputs.push_back(make_tile_input(shape.w, shape.h, channels, static_cast<int>(t)));
                    CHECK(cpu_eng->process(inputs[t].data(), cpu_refs[t].data(),
                                           shape.w, shape.h, channels, cancel).has_value());
                    CHECK(eng->process(inputs[t].data(), gpu_single[t].data(),
                                       shape.w, shape.h, channels, cancel).has_value());
                    in_ptrs.push_back(inputs[t].data());
                    out_ptrs.push_back(gpu_batch[t].data());
                }
                CHECK(eng->process_batch(in_ptrs, out_ptrs, shape.w, shape.h, channels, cancel).has_value());
                for (size_t t = 0; t < kBatch; ++t) {
                    verify_close(gpu_single[t], cpu_refs[t], 1e-3f, "prepad single vs cpu");
                    verify_close(gpu_batch[t], cpu_refs[t], 1e-3f, "prepad batch vs cpu");
                    verify_close(gpu_batch[t], gpu_single[t], 1e-3f, "prepad batch vs single");
                }
            }
        }

        // Verify UPIX_GPU_STAGING_BUDGET_MB=0 still completes cleanly on process_batch.
        {
            ScopedEnv save_staging("UPIX_GPU_STAGING_BUDGET_MB");
            set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "0");
            detail::reset_gpu_env_budget_caches();

            const int w = 32;
            const int h = 32;
            const int c = 3;
            const size_t out_elems = static_cast<size_t>(w * scale) * static_cast<size_t>(h * scale) * static_cast<size_t>(c);
            auto in0 = make_tile_input(w, h, c, 0);
            auto in1 = make_tile_input(w, h, c, 1);
            std::vector<float> ref0(out_elems, -1.0f);
            std::vector<float> ref1(out_elems, -1.0f);
            std::vector<float> out0(out_elems, -1.0f);
            std::vector<float> out1(out_elems, -1.0f);
            CHECK(cpu_eng->process(in0.data(), ref0.data(), w, h, c, cancel).has_value());
            CHECK(cpu_eng->process(in1.data(), ref1.data(), w, h, c, cancel).has_value());
            std::vector<const float*> in_ptrs = {in0.data(), in1.data()};
            std::vector<float*> out_ptrs = {out0.data(), out1.data()};
            CHECK(eng->process_batch(in_ptrs, out_ptrs, w, h, c, cancel).has_value());
            verify_close(out0, ref0, 1e-3f, "prepad staging=0 tile0");
            verify_close(out1, ref1, 1e-3f, "prepad staging=0 tile1");

            set_env_var("UPIX_GPU_STAGING_BUDGET_MB", save_staging.had_old ? save_staging.old_val.c_str() : nullptr);
            detail::reset_gpu_env_budget_caches();
        }
    }

    // 5c. Multi-layer synthetic Vulkan model (>=3 chained layers with intermediate
    //     feature maps) across overlapping 2-deep slots vs synchronous reference.
    {
        SyntheticModelFiles multi_model(SyntheticModelKind::MultiLayer);
        eng->unload_model();
        CHECK(eng->load_model(multi_model.param_path, multi_model.bin_path).has_value());
        CHECK(eng->float_stream_depth() == 2);
        CHECK(eng->get_scale_factor() == 2);

        for (int channels : {1, 3, 4}) {
            for (const Shape& shape : shapes) {
                const size_t out_elems = static_cast<size_t>(shape.w * scale) * static_cast<size_t>(shape.h * scale) *
                                         static_cast<size_t>(channels);
                constexpr size_t kTiles = 8;
                std::vector<std::vector<float>> inputs;
                std::vector<std::vector<float>> refs(kTiles, std::vector<float>(out_elems, -1.0f));
                std::vector<std::vector<float>> streamed(kTiles, std::vector<float>(out_elems, -1.0f));
                for (size_t t = 0; t < kTiles; ++t) {
                    inputs.push_back(make_tile_input(shape.w, shape.h, channels, static_cast<int>(t)));
                    CHECK(
                        eng->process(inputs[t].data(), refs[t].data(), shape.w, shape.h, channels, cancel).has_value());
                }

                // Drive 2-deep overlapping async stream across 8 distinct tiles.
                size_t inflight = 0;
                for (size_t t = 0; t < kTiles; ++t) {
                    if (inflight == eng->float_stream_depth()) {
                        CHECK(eng->await_next_float().has_value());
                        --inflight;
                    }
                    CHECK(eng->submit_float_async(inputs[t].data(), streamed[t].data(), shape.w, shape.h, channels,
                                                  cancel)
                              .has_value());
                    ++inflight;
                }
                CHECK(eng->flush_float_stream().has_value());

                for (size_t t = 0; t < kTiles; ++t) {
                    verify_close(streamed[t], refs[t], 1e-4f, "multilayer 2-deep stream");
                }

                // Also verify process_batch() with 4 tiles.
                std::vector<const float*> in_ptrs;
                std::vector<std::vector<float>> batched(4, std::vector<float>(out_elems, -1.0f));
                std::vector<float*> out_ptrs;
                for (size_t t = 0; t < 4; ++t) {
                    in_ptrs.push_back(inputs[t].data());
                    out_ptrs.push_back(batched[t].data());
                }
                CHECK(eng->process_batch(in_ptrs, out_ptrs, shape.w, shape.h, channels, cancel).has_value());
                for (size_t t = 0; t < 4; ++t) {
                    verify_close(batched[t], refs[t], 1e-4f, "multilayer process_batch");
                }
            }
        }
    }

    // 5d. Discrete-GPU decoupled staging reuse, bit-for-bit parity, and
    //     amortized blob-pass cleanup (steady-state vs dim change vs flush).
    {
        ScopedEnv save_direct("UPIX_GPU_DIRECT_STAGING");
        set_env_var("UPIX_GPU_DIRECT_STAGING", "0");

        auto* impl = static_cast<NCNNEngineImpl*>(eng.get());
        eng->unload_model();
        CHECK(eng->load_model(model.param_path, model.bin_path).has_value());

        const int w1 = 37;
        const int h1 = 29;
        const int c1 = 3;
        const size_t out1_elems =
            static_cast<size_t>(w1 * scale) * static_cast<size_t>(h1 * scale) * static_cast<size_t>(c1);
        auto in_a = make_tile_input(w1, h1, c1, 0);
        auto in_b = make_tile_input(w1, h1, c1, 1);
        std::vector<float> ref_a(out1_elems, -1.0f);
        std::vector<float> ref_b(out1_elems, -1.0f);

        // Steady-state same-size sync process() alternates across slots 0 and 1,
        // reusing each slot's warm input staging, device HWC/CHW, output HWC,
        // and output staging VkMats while skipping per-tile blob trim.
        CHECK(eng->process(in_a.data(), ref_a.data(), w1, h1, c1, cancel).has_value());
        const void* sync_in_stg_0 = impl->float_stream_reusable_in_staging_ptr(0);
        const void* sync_in_hwc_0 = impl->float_stream_reusable_in_hwc_data(0);
        const void* sync_in_chw_0 = impl->float_stream_reusable_in_chw_data(0);
        const void* sync_out_hwc_0 = impl->float_stream_reusable_out_hwc_data(0);
        const void* sync_ptr1 = impl->float_stream_reusable_out_staging_ptr(0);
        CHECK(sync_in_stg_0 != nullptr);
        CHECK(sync_in_hwc_0 != nullptr);
        CHECK(sync_in_chw_0 != nullptr);
        CHECK(sync_out_hwc_0 != nullptr);
        CHECK(sync_ptr1 != nullptr);
        CHECK(impl->float_stream_blob_pass_active(0));

        // Second sync process() executes on slot 1 while slot 0 remains warm.
        CHECK(eng->process(in_b.data(), ref_b.data(), w1, h1, c1, cancel).has_value());
        const void* sync_in_stg_1 = impl->float_stream_reusable_in_staging_ptr(1);
        const void* sync_in_hwc_1 = impl->float_stream_reusable_in_hwc_data(1);
        const void* sync_in_chw_1 = impl->float_stream_reusable_in_chw_data(1);
        const void* sync_out_hwc_1 = impl->float_stream_reusable_out_hwc_data(1);
        const void* sync_out_stg_1 = impl->float_stream_reusable_out_staging_ptr(1);
        CHECK(sync_in_stg_1 != nullptr);
        CHECK(sync_in_hwc_1 != nullptr);
        CHECK(sync_in_chw_1 != nullptr);
        CHECK(sync_out_hwc_1 != nullptr);
        CHECK(sync_out_stg_1 != nullptr);
        CHECK(impl->float_stream_blob_pass_active(1));
        CHECK(impl->float_stream_reusable_out_staging_ptr(0) == sync_ptr1);
        CHECK(impl->float_stream_blob_pass_active(0));

        // Third and fourth sync process() calls wrap back to slots 0 and 1,
        // reusing all cached staging and device buffers in place with bit-exact parity.
        std::vector<float> sync_repeat_a(out1_elems, -1.0f);
        std::vector<float> sync_repeat_b(out1_elems, -1.0f);
        CHECK(eng->process(in_a.data(), sync_repeat_a.data(), w1, h1, c1, cancel).has_value());
        CHECK(impl->float_stream_reusable_in_staging_ptr(0) == sync_in_stg_0);
        CHECK(impl->float_stream_reusable_in_hwc_data(0) == sync_in_hwc_0);
        CHECK(impl->float_stream_reusable_in_chw_data(0) == sync_in_chw_0);
        CHECK(impl->float_stream_reusable_out_hwc_data(0) == sync_out_hwc_0);
        CHECK(impl->float_stream_reusable_out_staging_ptr(0) == sync_ptr1);
        CHECK(impl->float_stream_blob_pass_active(0));
        CHECK(std::memcmp(sync_repeat_a.data(), ref_a.data(), out1_elems * sizeof(float)) == 0);

        CHECK(eng->process(in_b.data(), sync_repeat_b.data(), w1, h1, c1, cancel).has_value());
        CHECK(impl->float_stream_reusable_in_staging_ptr(1) == sync_in_stg_1);
        CHECK(impl->float_stream_reusable_in_hwc_data(1) == sync_in_hwc_1);
        CHECK(impl->float_stream_reusable_in_chw_data(1) == sync_in_chw_1);
        CHECK(impl->float_stream_reusable_out_hwc_data(1) == sync_out_hwc_1);
        CHECK(impl->float_stream_reusable_out_staging_ptr(1) == sync_out_stg_1);
        CHECK(impl->float_stream_blob_pass_active(1));
        CHECK(std::memcmp(sync_repeat_b.data(), ref_b.data(), out1_elems * sizeof(float)) == 0);

        // Dimension change on slot 0 triggers full blob trimming and clears
        // cached device mats while retaining the new-dimension staging buffers.
        const int w2 = 32;
        const int h2 = 32;
        const int c2 = 3;
        const size_t out2_elems =
            static_cast<size_t>(w2 * scale) * static_cast<size_t>(h2 * scale) * static_cast<size_t>(c2);
        auto in_c = make_tile_input(w2, h2, c2, 2);
        std::vector<float> out_c(out2_elems, -1.0f);
        CHECK(eng->process(in_c.data(), out_c.data(), w2, h2, c2, cancel).has_value());
        CHECK(impl->float_stream_reusable_in_staging_ptr(0) != nullptr);
        CHECK(impl->float_stream_reusable_out_staging_ptr(0) != nullptr);
        CHECK(impl->float_stream_reusable_in_hwc_data(0) == nullptr);
        CHECK(impl->float_stream_reusable_in_chw_data(0) == nullptr);
        CHECK(impl->float_stream_reusable_out_hwc_data(0) == nullptr);
        CHECK(!impl->float_stream_blob_pass_active(0));

        // Flush clears retained staging and device mats and ends active blob passes on all slots.
        CHECK(eng->flush_float_stream().has_value());
        for (size_t s = 0; s < 2; ++s) {
            CHECK(impl->float_stream_reusable_in_staging_ptr(s) == nullptr);
            CHECK(impl->float_stream_reusable_in_hwc_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_in_chw_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_out_hwc_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_out_staging_ptr(s) == nullptr);
            CHECK(!impl->float_stream_blob_pass_active(s));
        }

        // Two-slot async steady-state: verify bit-for-bit parity vs sync
        // process() and persistent per-slot staging/device buffer reuse without flushing.
        std::vector<std::vector<float>> async_outs(4, std::vector<float>(out1_elems, -1.0f));
        CHECK(eng->submit_float_async(in_a.data(), async_outs[0].data(), w1, h1, c1, cancel).has_value());
        CHECK(eng->submit_float_async(in_b.data(), async_outs[1].data(), w1, h1, c1, cancel).has_value());
        CHECK(eng->await_next_float().has_value());
        const void* async_slot0_in_stg = impl->float_stream_reusable_in_staging_ptr(0);
        const void* async_slot0_in_hwc = impl->float_stream_reusable_in_hwc_data(0);
        const void* async_slot0_in_chw = impl->float_stream_reusable_in_chw_data(0);
        const void* async_slot0_out_hwc = impl->float_stream_reusable_out_hwc_data(0);
        const void* async_slot0_ptr1 = impl->float_stream_reusable_out_staging_ptr(0);
        CHECK(async_slot0_in_stg != nullptr);
        CHECK(async_slot0_in_hwc != nullptr);
        CHECK(async_slot0_in_chw != nullptr);
        CHECK(async_slot0_out_hwc != nullptr);
        CHECK(async_slot0_ptr1 != nullptr);
        CHECK(impl->float_stream_blob_pass_active(0));

        CHECK(eng->submit_float_async(in_a.data(), async_outs[2].data(), w1, h1, c1, cancel).has_value());
        CHECK(eng->await_next_float().has_value());
        const void* async_slot1_in_stg = impl->float_stream_reusable_in_staging_ptr(1);
        const void* async_slot1_in_hwc = impl->float_stream_reusable_in_hwc_data(1);
        const void* async_slot1_in_chw = impl->float_stream_reusable_in_chw_data(1);
        const void* async_slot1_out_hwc = impl->float_stream_reusable_out_hwc_data(1);
        const void* async_slot1_ptr1 = impl->float_stream_reusable_out_staging_ptr(1);
        CHECK(async_slot1_in_stg != nullptr);
        CHECK(async_slot1_in_hwc != nullptr);
        CHECK(async_slot1_in_chw != nullptr);
        CHECK(async_slot1_out_hwc != nullptr);
        CHECK(async_slot1_ptr1 != nullptr);
        CHECK(impl->float_stream_blob_pass_active(1));

        CHECK(eng->submit_float_async(in_b.data(), async_outs[3].data(), w1, h1, c1, cancel).has_value());
        CHECK(eng->await_next_float().has_value());
        CHECK(impl->float_stream_reusable_in_staging_ptr(0) == async_slot0_in_stg);
        CHECK(impl->float_stream_reusable_in_hwc_data(0) == async_slot0_in_hwc);
        CHECK(impl->float_stream_reusable_in_chw_data(0) == async_slot0_in_chw);
        CHECK(impl->float_stream_reusable_out_hwc_data(0) == async_slot0_out_hwc);
        CHECK(impl->float_stream_reusable_out_staging_ptr(0) == async_slot0_ptr1);
        CHECK(impl->float_stream_blob_pass_active(0));

        CHECK(eng->await_next_float().has_value());
        CHECK(impl->float_stream_reusable_in_staging_ptr(1) == async_slot1_in_stg);
        CHECK(impl->float_stream_reusable_in_hwc_data(1) == async_slot1_in_hwc);
        CHECK(impl->float_stream_reusable_in_chw_data(1) == async_slot1_in_chw);
        CHECK(impl->float_stream_reusable_out_hwc_data(1) == async_slot1_out_hwc);
        CHECK(impl->float_stream_reusable_out_staging_ptr(1) == async_slot1_ptr1);
        CHECK(impl->float_stream_blob_pass_active(1));

        // Bit-for-bit parity with sync process() across both slots.
        CHECK(std::memcmp(async_outs[0].data(), ref_a.data(), out1_elems * sizeof(float)) == 0);
        CHECK(std::memcmp(async_outs[1].data(), ref_b.data(), out1_elems * sizeof(float)) == 0);
        CHECK(std::memcmp(async_outs[2].data(), ref_a.data(), out1_elems * sizeof(float)) == 0);
        CHECK(std::memcmp(async_outs[3].data(), ref_b.data(), out1_elems * sizeof(float)) == 0);

        // Interleaving sync process() after an in-flight submit_float_async()
        // drains the async queue in FIFO order before executing synchronously.
        std::vector<float> async_interleave_out(out1_elems, -1.0f);
        std::vector<float> sync_interleave_out(out1_elems, -1.0f);
        CHECK(eng->submit_float_async(in_a.data(), async_interleave_out.data(), w1, h1, c1, cancel).has_value());
        CHECK(eng->process(in_b.data(), sync_interleave_out.data(), w1, h1, c1, cancel).has_value());
        CHECK(std::memcmp(async_interleave_out.data(), ref_a.data(), out1_elems * sizeof(float)) == 0);
        CHECK(std::memcmp(sync_interleave_out.data(), ref_b.data(), out1_elems * sizeof(float)) == 0);

        // flush_float_stream() cleans up both slots even when inflight == 0.
        CHECK(eng->flush_float_stream().has_value());
        for (size_t s = 0; s < 2; ++s) {
            CHECK(impl->float_stream_reusable_in_staging_ptr(s) == nullptr);
            CHECK(impl->float_stream_reusable_in_hwc_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_in_chw_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_out_hwc_data(s) == nullptr);
            CHECK(impl->float_stream_reusable_out_staging_ptr(s) == nullptr);
            CHECK(!impl->float_stream_blob_pass_active(s));
        }

        // UPIX_GPU_STAGING_BUDGET_MB=0 disables reusable input and output staging retention.
        {
            ScopedEnv save_staging("UPIX_GPU_STAGING_BUDGET_MB");
            set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "0");
            detail::reset_gpu_env_budget_caches();

            std::vector<float> no_retain_out(out1_elems, -1.0f);
            CHECK(eng->process(in_a.data(), no_retain_out.data(), w1, h1, c1, cancel).has_value());
            CHECK(impl->float_stream_reusable_in_staging_ptr(0) == nullptr);
            CHECK(impl->float_stream_reusable_out_staging_ptr(0) == nullptr);
            CHECK(std::memcmp(no_retain_out.data(), ref_a.data(), out1_elems * sizeof(float)) == 0);

            set_env_var("UPIX_GPU_STAGING_BUDGET_MB", save_staging.had_old ? save_staging.old_val.c_str() : nullptr);
            detail::reset_gpu_env_budget_caches();
        }
    }

    eng->unload_model();
    eng.reset();

#if !defined(_WIN32)
    // 6. Fault injection on both slot 0 and slot 1 in isolated child processes.
    run_fault_injection_child(self_exe, model, "UPIX_TEST_INJECT_FLOAT_STREAM_FAIL", "0", /*expect_stall=*/false);
    run_fault_injection_child(self_exe, model, "UPIX_TEST_INJECT_FLOAT_STREAM_FAIL", "1", /*expect_stall=*/false);
    run_fault_injection_child(self_exe, model, "UPIX_TEST_INJECT_FLOAT_STREAM_STALL", "0", /*expect_stall=*/true);
    run_fault_injection_child(self_exe, model, "UPIX_TEST_INJECT_FLOAT_STREAM_STALL", "1", /*expect_stall=*/true);
#else
    (void)self_exe;
#endif

    std::println("test_gpu_float_stream: Vulkan device tests OK");
}
#endif // NCNN_VULKAN

} // namespace

int main(int argc, char** argv) {
#if NCNN_VULKAN && !defined(_WIN32)
    if (argc == 5 && std::string(argv[1]) == "--fault-child") {
        return run_fault_injection_worker(argv[2], argv[3], std::string(argv[4]) == "stall");
    }
#else
    (void)argc;
#endif
    test_base_engine_sync_fallback();
#if NCNN_VULKAN
    test_env_budget_caching();
    test_watchdog_submitter_two_deep();
    test_slot_submitter_two_deep();
    test_vulkan_float_stream(argv[0]);
#else
    (void)argv;
#endif
    std::println("test_gpu_float_stream: all OK");
    return 0;
}
