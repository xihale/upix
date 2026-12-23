// Deep-idle release of ncnn's process-global Vulkan stack.
//
// b0b510e releases idle *engines* (weights VRAM) after 120s, but the
// process-global Vulkan instance — NVIDIA driver user-space, pipeline cache,
// SPIR-V — measured ~130 MB RSS that survives every engine teardown. Only
// ncnn::destroy_gpu_instance() returns it; the next job pays a ~0.4s full
// re-init, which is the accepted trade.
//
// Contract mirrored from EngineIdlePolicy (engine_lifecycle.hpp): pure policy
// with injected `now`, env-parsed window, "0" disables. This test runs its
// pure part everywhere; the Vulkan lifecycle part needs a real GPU + models,
// so it SKIPS loudly instead:
//   SKIP: <reason>            (exit 0 — nothing verified, nothing claimed)
//   FAIL: <reason>            (exit 1)
//   <stage> ... OK            (exit 0, all assertions held)
//
// Env (integration part):
//   UPIX_TEST_MODELS_DIR  models directory (default ./models)
//   UPIX_TEST_MODEL       model name inside it (default: first available)

#include "app/idle_wait.hpp"
#include "core/engine_setup.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/tile_processor.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <print>
#include <string>
#include <thread>
#include <vector>

using namespace upix;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void expect(bool condition, const char* what, int line) {
    if (!condition) {
        std::println(stderr, "FAIL[{}]: {}", line, what);
        ++failures;
    }
}

#define EXPECT(cond) expect((cond), #cond, __LINE__)

std::string env_or(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? std::string(value) : std::string(fallback);
}

int skip(const std::string& reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

int fail(const std::string& reason) {
    std::println(stderr, "FAIL: {}", reason);
    ++failures;
    return 1;
}

std::string human_mb(long kb) { return std::to_string(kb / 1024) + " MB"; }

// Deterministic 96x176 gradient + stripes: the same input through the same
// deterministic pipeline must give byte-identical output, so this doubles as
// the stale-device detector across a teardown/rebuild cycle.
constexpr int kWidth = 96;
constexpr int kHeight = 176;
constexpr int kChannels = 3;

std::vector<uint8_t> make_input() {
    std::vector<uint8_t> input(static_cast<size_t>(kWidth) * kHeight * kChannels);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            uint8_t* px = input.data() +
                          (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * kChannels;
            const bool stripe = (y / 8) % 2 == 0;
            px[0] = static_cast<uint8_t>(x * 255 / (kWidth - 1));
            px[1] = static_cast<uint8_t>(y * 255 / (kHeight - 1));
            px[2] = stripe ? 32 : 224;
        }
    }
    return input;
}

// One GPU u8 inference through the tile pipeline; empty output on failure.
std::vector<uint8_t> infer_once(Engine& engine, const std::vector<uint8_t>& input) {
    const int scale = engine.get_scale_factor();
    if (scale <= 0) return {};
    const int out_w = kWidth * scale;
    const int out_h = kHeight * scale;
    std::vector<uint8_t> output(
        static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * kChannels, 0xEE);
    const TileConfig config{64, 8, 1};
    const std::atomic<bool> cancel{false};
    TileProcessor processor;
    auto result = processor.process_image_u8(input.data(), output.data(), kWidth, kHeight,
                                             kChannels, engine, config, {}, cancel,
                                             /*enable_alpha_bicubic=*/true);
    if (!result.has_value()) return {};
    return output;
}

long rss_kb() {
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long v = -1;
    while (fgets(line, sizeof line, f))
        if (std::sscanf(line, "VmRSS: %ld", &v) == 1) break;
    fclose(f);
    return v;
}

void set_env(const char* name, const char* value) { setenv(name, value, 1); }
void unset_env(const char* name) { unsetenv(name); }

// ── Part A: pure policy (every host, no GPU needed) ─────────────────────────
void test_policy_unit() {
    using namespace std::chrono;
    // Env parsing mirrors EngineIdlePolicy: unset/blank -> default, "0" ->
    // disabled, positive -> seconds (clamped like the daemon's idle setting),
    // unparsable/negative -> default.
    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == GpuDeepIdlePolicy::kDefaultIdleTimeout);

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == GpuDeepIdlePolicy::kDefaultIdleTimeout);

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "0");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == std::chrono::seconds{0});

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "45");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == std::chrono::seconds{45});

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "-3");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == GpuDeepIdlePolicy::kDefaultIdleTimeout);

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "abc");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == GpuDeepIdlePolicy::kDefaultIdleTimeout);

    set_env("UPIX_GPU_DEEP_IDLE_SECS", "99999999");
    EXPECT(GpuDeepIdlePolicy::idle_timeout_from_env() == std::chrono::seconds{86400});

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");

    // Expiry math with injected now (never used -> never expired).
    GpuDeepIdlePolicy policy;
    const auto t0 = steady_clock::now();
    EXPECT(!policy.expired(t0));                                   // never used
    policy.note_used(t0);
    EXPECT(!policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout - std::chrono::seconds{1}));
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout));
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::hours{1}));

    // Fresh activity re-arms the window.
    policy.note_used(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout);
    EXPECT(!policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::seconds{299}));
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::seconds{300}));

    // Disabled: never expires, sweep interval zero.
    GpuDeepIdlePolicy off{std::chrono::seconds{0}};
    EXPECT(!off.enabled());
    off.note_used(t0);
    EXPECT(!off.expired(t0 + std::chrono::hours{24}));
    EXPECT(off.sweep_interval() == std::chrono::milliseconds{0});

    // Sweep interval: timeout/4 clamped to [1s, 15s].
    EXPECT(GpuDeepIdlePolicy{}.sweep_interval() == std::chrono::milliseconds{15000});  // 75s -> 15s
    EXPECT(GpuDeepIdlePolicy{std::chrono::seconds{4}}.sweep_interval() ==
           std::chrono::milliseconds{1000});  // 1s -> 1s
    EXPECT(GpuDeepIdlePolicy{std::chrono::seconds{40}}.sweep_interval() ==
           std::chrono::milliseconds{10000});
}

void test_reaper_stop_wakeup_unit() {
    using namespace std::chrono;

    // 1. Long sweep wait exits immediately on request_stop() without waiting
    //    out a 200 ms polling chunk or the full 15 s sweep interval.
    std::atomic<bool> entered{false};
    std::atomic<bool> completedFullInterval{true};
    steady_clock::time_point stopRequestedAt{};
    steady_clock::time_point exitedAt{};

    std::jthread worker([&](std::stop_token st) {
        entered.store(true, std::memory_order_release);
        const bool elapsed = upix::app::waitStoppableInterval(st, milliseconds{15000});
        exitedAt = steady_clock::now();
        completedFullInterval.store(elapsed, std::memory_order_release);
    });

    const auto spinStart = steady_clock::now();
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(milliseconds{1});
        if (steady_clock::now() - spinStart > seconds{2}) break;
    }
    EXPECT(entered.load(std::memory_order_acquire));
    // Give the thread a brief moment to enter cv.wait_for.
    std::this_thread::sleep_for(milliseconds{20});
    stopRequestedAt = steady_clock::now();
    worker.request_stop();
    worker.join();

    EXPECT(!completedFullInterval.load(std::memory_order_acquire));
    const auto wakeMs = duration_cast<milliseconds>(exitedAt - stopRequestedAt).count();
    EXPECT(wakeMs < 500);

    // 2. Already-stopped token returns false immediately.
    std::stop_source stoppedSrc;
    stoppedSrc.request_stop();
    EXPECT(!upix::app::waitStoppableInterval(stoppedSrc.get_token(), milliseconds{15000}));

    // 3. Short unstopped interval completes normally and returns true.
    std::stop_source liveSrc;
    EXPECT(upix::app::waitStoppableInterval(liveSrc.get_token(), milliseconds{15}));
}

// ── Part B: process-global lifecycle (real GPU + models) ────────────────────
int test_gpu_lifecycle() {
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string model_name = env_or("UPIX_TEST_MODEL", "");
    if (!fs::exists(models_dir)) {
        return skip("no models found in: " + models_dir);
    }

    // Pick the requested model or the first available, like the other device
    // tests; a .param file is the marker of an installable model.
    std::string param, bin;
    for (const auto& entry : fs::directory_iterator(models_dir)) {
        if (entry.path().extension() != ".param") continue;
        const auto stem = entry.path().string();
        const auto candidate_bin = stem.substr(0, stem.size() - 6) + ".bin";
        if (!fs::exists(candidate_bin)) continue;
        if (!model_name.empty() && entry.path().stem().string() != model_name) continue;
        param = stem;
        bin = candidate_bin;
        break;
    }
    if (param.empty()) {
        return skip(model_name.empty() ? "no loadable model in: " + models_dir
                                       : "model not found in: " + models_dir);
    }

    // A real Vulkan stack is required for teardown to be observable.
    set_env("UPIX_GPU_DEEP_IDLE_SECS", "1");
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "120");

    std::println("rss at test start: {}", human_mb(rss_kb()));

    auto setup = setup_engine(SetupDevice::GPU, models_dir,
                              model_name.empty() ? "" : fs::path(param).stem().string());
    if (!setup) {
        return skip("GPU engine + model setup failed: " + setup.error());
    }
    Engine& engine = *setup->engine;
    if (engine.current_device() != DeviceType::GPU_VULKAN) {
        return skip("engine initialized on CPU, not Vulkan");
    }

    // Baseline inference BEFORE any teardown: the reference every later run
    // must match byte for byte (same input, deterministic pipeline).
    const auto input = make_input();
    const auto baseline = infer_once(engine, input);
    if (baseline.empty()) {
        return fail("pre-teardown inference failed");
    }
    note_gpu_activity();
    std::println("rss after init + load + inference: {}", human_mb(rss_kb()));

    // Fresh activity: nothing to release.
    EXPECT(!deep_idle_release_gpu_if_expired());

    // Production invariant: engines die before the deep release fires (the
    // coordinator's reaper drops its engine at 120s, local batch engines are
    // stack-local). Mirror that here.
    setup->engine.reset();

    // Past the 1s budget: teardown happens.
    std::this_thread::sleep_for(std::chrono::milliseconds{1300});
    EXPECT(deep_idle_release_gpu_if_expired());
    std::println("rss after deep release: {}", human_mb(rss_kb()));

    // A second attempt is a no-op (the stack is already gone).
    EXPECT(!deep_idle_release_gpu_if_expired());

    // Revival through the normal init path — what the next job pays — must
    // not just load but produce byte-identical output to the pre-teardown
    // run (a stale device would corrupt this).
    const auto t0 = std::chrono::steady_clock::now();
    auto revived = initialize_engine(SetupDevice::GPU);
    EXPECT(revived.has_value());
    bool revived_ok = false;
    if (revived) {
        Engine& engine2 = **revived;
        EXPECT(engine2.load_model(param, bin).has_value());
        const auto after = infer_once(engine2, input);
        revived_ok = (after == baseline);
        if (!revived_ok) {
            std::println(stderr, "FAIL: post-teardown inference differs from the "
                                 "baseline (stale device suspected)");
            ++failures;
        }
    }
    const auto revive_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    note_gpu_activity();
    std::println("revive init+load+infer = {:.1f} ms (identical={}), rss: {}",
                 revive_ms, revived_ok ? "yes" : "NO", human_mb(rss_kb()));
    revived->reset();

    // Cycle it once more to catch leaks across teardown/rebuild pairs.
    std::this_thread::sleep_for(std::chrono::milliseconds{1300});
    EXPECT(deep_idle_release_gpu_if_expired());
    std::println("rss after second release: {}", human_mb(rss_kb()));

    // Live-engine guard: with a real engine held across the window, the
    // release must refuse (a global teardown would strand its device state)
    // — and then fire once the engine is gone.
    auto warm = initialize_engine(SetupDevice::GPU);
    EXPECT(warm.has_value());
    if (warm) {
        EXPECT((*warm)->load_model(param, bin).has_value());
    }
    note_gpu_activity();
    std::this_thread::sleep_for(std::chrono::milliseconds{1300});
    EXPECT(!deep_idle_release_gpu_if_expired());
    warm->reset();
    EXPECT(deep_idle_release_gpu_if_expired());

    // Always-warm policy coupling: with the coordinator idle release disabled
    // the user explicitly asked for a always-warm engine, so the deep release
    // stays off even with nothing else holding the stack.
    note_gpu_activity();
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "0");
    std::this_thread::sleep_for(std::chrono::milliseconds{1300});
    EXPECT(!deep_idle_release_gpu_if_expired());
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "120");

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    return failures == 0 ? 0 : 1;
}

} // namespace

int main() {
    test_policy_unit();
    test_reaper_stop_wakeup_unit();

    if (failures > 0) {
        std::println(stderr, "FAIL: {} assertion(s) failed (policy unit part)", failures);
        return 1;
    }

    const int rc = test_gpu_lifecycle();
    if (rc == 0 && failures == 0) {
        std::println("test_gpu_deep_idle: all OK");
    }
    return rc;
}
