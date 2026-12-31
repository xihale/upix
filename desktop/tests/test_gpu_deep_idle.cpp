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

#include "core/distributed/coordinator.hpp"
#include "core/distributed/identity.hpp"
#include "core/engine_setup.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/tile_processor.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <vector>
#include <expected>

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

    // Expiry and remaining() math with injected now (never used -> never expired, nullopt).
    GpuDeepIdlePolicy policy;
    const auto t0 = steady_clock::now();
    EXPECT(!policy.expired(t0));                                   // never used
    EXPECT(!policy.remaining(t0).has_value());                     // never used
    policy.note_used(t0);
    EXPECT(!policy.expired(t0 - seconds{5}));                      // backward synthetic time
    EXPECT(policy.remaining(t0) == milliseconds{300000});
    EXPECT(policy.remaining(t0 + seconds{100}) == milliseconds{200000});
    EXPECT(policy.remaining(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout - microseconds{500}) ==
           milliseconds{1});
    EXPECT(policy.remaining(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout) == milliseconds{0});
    EXPECT(policy.remaining(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + hours{1}) ==
           milliseconds{0});
    EXPECT(!policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout - std::chrono::seconds{1}));
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout));
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::hours{1}));

    // Fresh activity re-arms the window.
    policy.note_used(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout);
    EXPECT(!policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::seconds{299}));
    EXPECT(policy.remaining(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::seconds{299}) ==
           milliseconds{1000});
    EXPECT(policy.expired(t0 + GpuDeepIdlePolicy::kDefaultIdleTimeout + std::chrono::seconds{300}));

    // Disabled: never expires, remaining is nullopt, sweep interval zero.
    GpuDeepIdlePolicy off{std::chrono::seconds{0}};
    EXPECT(!off.enabled());
    EXPECT(!off.remaining(t0).has_value());
    off.note_used(t0);
    EXPECT(!off.remaining(t0).has_value());
    EXPECT(!off.expired(t0 + std::chrono::hours{24}));
    EXPECT(off.sweep_interval() == std::chrono::milliseconds{0});

    // Sweep interval: timeout/4 clamped to [1s, 15s].
    EXPECT(GpuDeepIdlePolicy{}.sweep_interval() == std::chrono::milliseconds{15000});  // 75s -> 15s
    EXPECT(GpuDeepIdlePolicy{std::chrono::seconds{4}}.sweep_interval() ==
           std::chrono::milliseconds{1000});  // 1s -> 1s
    EXPECT(GpuDeepIdlePolicy{std::chrono::seconds{40}}.sweep_interval() ==
           std::chrono::milliseconds{10000});
}

class FakeLifecycleEngine final : public Engine {
public:
    auto initialize(DeviceType preferred, int = -1) -> std::expected<void, EngineError> override {
        device_ = preferred;
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float*, float* output, int width, int height, int channels,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        const size_t n = static_cast<size_t>(width) * 2 * static_cast<size_t>(height) * 2 *
                         static_cast<size_t>(channels);
        std::fill_n(output, n, 0.5f);
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return device_; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "fake-model-x2"; }
    int get_scale_factor() const override { return 2; }

private:
    DeviceType device_ = DeviceType::CPU;
};

template <typename Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    return pred();
}

// ── Part A2: shared GpuDeepIdleReaper service & standalone Coordinator ──────
void test_reaper_service_unit() {
    set_env("UPIX_GPU_DEEP_IDLE_SECS", "1");
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "120");
    reload_gpu_deep_idle_policy_from_env();

    EXPECT(GpuDeepIdleReaper::active_handles() == 0);
    EXPECT(!GpuDeepIdleReaper::is_running());

    const uint64_t starts_before = GpuDeepIdleReaper::thread_start_count();
    const uint64_t sweeps_before = GpuDeepIdleReaper::sweep_count();

    {
        auto h1 = GpuDeepIdleReaper::acquire();
        EXPECT(static_cast<bool>(h1));
        EXPECT(GpuDeepIdleReaper::active_handles() == 1);
        EXPECT(GpuDeepIdleReaper::is_running());
        EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_before + 1);

        // Second handle (e.g. desktop + embedded Coordinator) shares the same
        // single background thread.
        auto h2 = GpuDeepIdleReaper::acquire();
        EXPECT(static_cast<bool>(h2));
        EXPECT(GpuDeepIdleReaper::active_handles() == 2);
        EXPECT(GpuDeepIdleReaper::is_running());
        EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_before + 1);

        // Move semantics preserve refcount without restarting the thread.
        auto h3 = std::move(h2);
        EXPECT(!h2);
        EXPECT(static_cast<bool>(h3));
        EXPECT(GpuDeepIdleReaper::active_handles() == 2);
        EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_before + 1);

        h1.reset();
        EXPECT(!h1);
        EXPECT(GpuDeepIdleReaper::active_handles() == 1);
        EXPECT(GpuDeepIdleReaper::is_running());

        // With no Vulkan stack present, the reaper stays parked with zero wakeups.
        std::this_thread::sleep_for(std::chrono::milliseconds{1200});
        EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_before);

        // When armed on a host where Vulkan probing is allowed, the reaper stays
        // parked while a live engine exists, wakes once after the engine exits
        // and the 1s deadline expires, and then parks again with zero further wakeups.
        const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        const bool skip_vulkan_probe = force_cpu != nullptr && std::string(force_cpu) == "1";
        if (!skip_vulkan_probe) {
            auto live_engine = std::make_unique<FakeLifecycleEngine>();
            EXPECT(live_engine_count() == 1);
            note_gpu_stack_present();
            note_gpu_activity();
            std::this_thread::sleep_for(std::chrono::milliseconds{1200});
            EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_before);

            live_engine.reset();
            EXPECT(live_engine_count() == 0);
            EXPECT(wait_until(
                [&] { return GpuDeepIdleReaper::sweep_count() == sweeps_before + 1; },
                std::chrono::milliseconds{2500}));

            const uint64_t sweeps_after_armed = GpuDeepIdleReaper::sweep_count();
            std::this_thread::sleep_for(std::chrono::milliseconds{1200});
            EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_after_armed);
        }

        const auto stop_t0 = std::chrono::steady_clock::now();
        h3.reset();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_t0)
                                 .count();
        EXPECT(stop_ms < 500);
        EXPECT(GpuDeepIdleReaper::active_handles() == 0);
        EXPECT(!GpuDeepIdleReaper::is_running());
    }

    // Re-acquiring after clean stop starts a new thread and stops cleanly.
    {
        auto h = GpuDeepIdleReaper::acquire();
        EXPECT(GpuDeepIdleReaper::active_handles() == 1);
        EXPECT(GpuDeepIdleReaper::is_running());
        EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_before + 2);
    }
    EXPECT(GpuDeepIdleReaper::active_handles() == 0);
    EXPECT(!GpuDeepIdleReaper::is_running());

    // Standalone Coordinator acquires a GpuDeepIdleReaper handle on start(),
    // unloads its engine after EngineIdlePolicy expires, lets GpuDeepIdleReaper
    // sweep after GpuDeepIdlePolicy expires, and releases the handle on stop().
    {
        const auto tmp_models =
            fs::temp_directory_path() / "upix_test_coord_deep_idle_models";
        std::error_code ec;
        fs::remove_all(tmp_models, ec);
        fs::create_directories(tmp_models, ec);
        {
            std::ofstream(tmp_models / "fake-model-x2.param") << "7767517\n0 0\n";
            std::ofstream(tmp_models / "fake-model-x2.bin") << "0";
        }

        auto identity = IdentityKey::load_or_create(tmp_models / "test_identity.key");
        Coordinator coordinator;
        coordinator.set_models_directory(tmp_models);
        coordinator.set_engine_idle_timeout(std::chrono::seconds{1});
        coordinator.set_engine_factory([]() -> std::expected<std::unique_ptr<Engine>, std::string> {
            return std::make_unique<FakeLifecycleEngine>();
        });

        // Pick an ephemeral high port; retry a few ports if busy.
        bool started = false;
        for (uint16_t port = 39410; port < 39430; ++port) {
            if (coordinator.start(port, identity).has_value()) {
                started = true;
                break;
            }
        }
        EXPECT(started);
        if (started) {
            EXPECT(GpuDeepIdleReaper::active_handles() == 1);
            EXPECT(GpuDeepIdleReaper::is_running());

            // Sharing with a second handle (desktop GUI + embedded Coordinator)
            // still runs only one background reaper thread.
            const uint64_t starts_with_coord = GpuDeepIdleReaper::thread_start_count();
            {
                auto desktop_handle = GpuDeepIdleReaper::acquire();
                EXPECT(GpuDeepIdleReaper::active_handles() == 2);
                EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_with_coord);
            }
            EXPECT(GpuDeepIdleReaper::active_handles() == 1);

            // Run one local inference so the engine is lazily created.
            std::vector<uint8_t> pixels(16 * 16 * 3, 128);
            ProcessingConfig cfg;
            cfg.tile_size = 64;
            cfg.tile_overlap = 4;
            auto res = coordinator.process_locally(
                pixels, 16, 16, 3, "fake-model-x2", cfg, "png", 90);
            EXPECT(res.has_value());
            EXPECT(coordinator.has_engine());
            EXPECT(live_engine_count() == 1);

            // EngineIdlePolicy (1s) unloads the engine -> live_engine_count() == 0.
            EXPECT(wait_until(
                [&] { return !coordinator.has_engine() && live_engine_count() == 0; },
                std::chrono::milliseconds{3500}));

            // No Vulkan stack was created (CPU FakeLifecycleEngine), so
            // GpuDeepIdleReaper remains parked with zero wakeups after unload.
            const uint64_t sweeps_after_unload = GpuDeepIdleReaper::sweep_count();
            std::this_thread::sleep_for(std::chrono::milliseconds{1200});
            EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_after_unload);

            const auto coord_stop_t0 = std::chrono::steady_clock::now();
            coordinator.stop();
            const auto coord_stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - coord_stop_t0)
                                           .count();
            EXPECT(coord_stop_ms < 500);
            EXPECT(GpuDeepIdleReaper::active_handles() == 0);
            EXPECT(!GpuDeepIdleReaper::is_running());

            // Coordinator::stop() also wakes engine_reaper_loop immediately while
            // sleeping on a long (60s) deadline with a live engine.
            coordinator.set_engine_idle_timeout(std::chrono::seconds{60});
            bool restarted = false;
            for (uint16_t port = 39410; port < 39430; ++port) {
                if (coordinator.start(port, identity).has_value()) {
                    restarted = true;
                    break;
                }
            }
            EXPECT(restarted);
            if (restarted) {
                auto res2 = coordinator.process_locally(
                    pixels, 16, 16, 3, "fake-model-x2", cfg, "png", 90);
                EXPECT(res2.has_value());
                EXPECT(coordinator.has_engine());
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
                const auto deadline_stop_t0 = std::chrono::steady_clock::now();
                coordinator.stop();
                const auto deadline_stop_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - deadline_stop_t0)
                        .count();
                EXPECT(deadline_stop_ms < 500);
            }
        }
        fs::remove_all(tmp_models, ec);
    }

    // UPIX_GPU_DEEP_IDLE_SECS=0 disables the reaper across all modes.
    {
        set_env("UPIX_GPU_DEEP_IDLE_SECS", "0");
        reload_gpu_deep_idle_policy_from_env();
        const uint64_t starts_off = GpuDeepIdleReaper::thread_start_count();
        auto h = GpuDeepIdleReaper::acquire();
        EXPECT(GpuDeepIdleReaper::active_handles() == 1);
        EXPECT(!GpuDeepIdleReaper::is_running());
        EXPECT(GpuDeepIdleReaper::thread_start_count() == starts_off);
        note_gpu_activity();
        EXPECT(!deep_idle_release_gpu_if_expired());
        h.reset();
        EXPECT(GpuDeepIdleReaper::active_handles() == 0);
    }

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    unset_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
    reload_gpu_deep_idle_policy_from_env();
}

// ── Part A3: note_gpu_stack_present() arms deep-idle policy without activity ─
void test_stack_present_arms_policy_unit() {
    using namespace std::chrono;

    // 1. Fresh policy starts unarmed; note_gpu_stack_present() arms it without
    //    requiring a separate note_gpu_activity() call.
    set_env("UPIX_GPU_DEEP_IDLE_SECS", "1");
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "120");
    reload_gpu_deep_idle_policy_from_env();
    EXPECT(!gpu_deep_idle_policy().remaining(steady_clock::now()).has_value());

    note_gpu_stack_present();
    EXPECT(gpu_deep_idle_policy().remaining(steady_clock::now()).has_value());

    // 2. When Vulkan probing is permitted, GpuDeepIdleReaper wakes and sweeps
    //    after UPIX_GPU_DEEP_IDLE_SECS once live engines drop to zero — even
    //    though only note_gpu_stack_present() (as in list_devices()) was called.
    const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
    const bool skip_vulkan_probe = force_cpu != nullptr && std::string(force_cpu) == "1";
    if (!skip_vulkan_probe) {
        reload_gpu_deep_idle_policy_from_env();
        EXPECT(!gpu_deep_idle_policy().remaining(steady_clock::now()).has_value());

        const uint64_t sweeps_before = GpuDeepIdleReaper::sweep_count();
        auto reaper = GpuDeepIdleReaper::acquire();
        EXPECT(GpuDeepIdleReaper::is_running());

        auto probe_engine = std::make_unique<FakeLifecycleEngine>();
        EXPECT(live_engine_count() == 1);
        note_gpu_stack_present();
        EXPECT(gpu_deep_idle_policy().remaining(steady_clock::now()).has_value());

        // Still held while the probing engine is alive.
        std::this_thread::sleep_for(milliseconds{1200});
        EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_before);

        // Once the probing engine exits, the already-expired window triggers a sweep.
        probe_engine.reset();
        EXPECT(live_engine_count() == 0);
        EXPECT(wait_until([&] { return GpuDeepIdleReaper::sweep_count() == sweeps_before + 1; }, milliseconds{2500}));

        // After sweeping, the reaper parks again with zero further wakeups.
        const uint64_t sweeps_after = GpuDeepIdleReaper::sweep_count();
        std::this_thread::sleep_for(milliseconds{1200});
        EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_after);
    }

    // 3. UPIX_GPU_DEEP_IDLE_SECS=0 disable semantics stay intact even after
    //    note_gpu_stack_present().
    set_env("UPIX_GPU_DEEP_IDLE_SECS", "0");
    reload_gpu_deep_idle_policy_from_env();
    note_gpu_stack_present();
    EXPECT(!gpu_deep_idle_policy().remaining(steady_clock::now()).has_value());
    EXPECT(!deep_idle_release_gpu_if_expired());

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    unset_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
    reload_gpu_deep_idle_policy_from_env();
}

// ── Part A4: immediate probe-only release & live-engine guard ───────────────
void test_probe_only_release_unit() {
    const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
    const bool skip_vulkan_probe = force_cpu != nullptr && std::string(force_cpu) == "1";

    // Ensure clean starting state when Vulkan probing is allowed.
    if (!skip_vulkan_probe && is_gpu_stack_present() && live_engine_count() == 0) {
        (void)deep_idle_release_probe_gpu_stack();
    }
    if (!skip_vulkan_probe) {
        EXPECT(!is_gpu_stack_present());
        // No-op when no Vulkan stack was created.
        EXPECT(!deep_idle_release_probe_gpu_stack());
    }

    // Even when UPIX_GPU_DEEP_IDLE_SECS=0 and UPIX_COORDINATOR_ENGINE_IDLE_SECS=0,
    // probe-only release must honor the live-engine hard guard and then clear the
    // stack immediately once live engines drop to zero.
    set_env("UPIX_GPU_DEEP_IDLE_SECS", "0");
    set_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "0");
    reload_gpu_deep_idle_policy_from_env();

    {
        auto live_engine = std::make_unique<FakeLifecycleEngine>();
        EXPECT(live_engine_count() == 1);
        note_gpu_stack_present();
        EXPECT(is_gpu_stack_present());
        EXPECT(!is_gpu_stack_torn_down());

        // Must refuse while any engine is alive.
        EXPECT(!deep_idle_release_probe_gpu_stack());
        EXPECT(is_gpu_stack_present());
        EXPECT(!is_gpu_stack_torn_down());
    }
    EXPECT(live_engine_count() == 0);

    if (!skip_vulkan_probe) {
        const uint64_t trim_before = trim_process_memory_count();
        const bool released = deep_idle_release_probe_gpu_stack();
        EXPECT(!is_gpu_stack_present());
        if (released) {
            EXPECT(is_gpu_stack_torn_down());
            EXPECT(trim_process_memory_count() > trim_before);
        }
        // Second call is an idempotent no-op.
        EXPECT(!deep_idle_release_probe_gpu_stack());
    }

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    unset_env("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
    reload_gpu_deep_idle_policy_from_env();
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
    reload_gpu_deep_idle_policy_from_env();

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

    // Standalone Coordinator with real GPU: once EngineIdlePolicy (1s) and
    // GpuDeepIdlePolicy (1s) both expire, the Coordinator's GpuDeepIdleReaper
    // handle tears down the global Vulkan stack automatically.
    {
        const auto tmp_key =
            fs::temp_directory_path() / "upix_test_gpu_deep_idle_identity.key";
        std::error_code ec;
        fs::remove(tmp_key, ec);
        auto identity = IdentityKey::load_or_create(tmp_key);
        Coordinator coordinator;
        coordinator.set_models_directory(models_dir);
        coordinator.set_engine_idle_timeout(std::chrono::seconds{1});
        bool started = false;
        for (uint16_t port = 39440; port < 39460; ++port) {
            if (coordinator.start(port, identity).has_value()) {
                started = true;
                break;
            }
        }
        EXPECT(started);
        if (started) {
            ProcessingConfig cfg;
            cfg.tile_size = 64;
            cfg.tile_overlap = 8;
            auto out = coordinator.process_locally(
                input, kWidth, kHeight, kChannels,
                fs::path(param).stem().string(), cfg, "png", 90);
            EXPECT(out.has_value());
            EXPECT(coordinator.has_engine());
            EXPECT(!is_gpu_stack_torn_down());
            EXPECT(wait_until(
                [&] { return !coordinator.has_engine() && is_gpu_stack_torn_down(); },
                std::chrono::milliseconds{6000}));
            // Once torn down, GpuDeepIdleReaper parks with zero further wakeups.
            const uint64_t sweeps_after_teardown = GpuDeepIdleReaper::sweep_count();
            std::this_thread::sleep_for(std::chrono::milliseconds{1200});
            EXPECT(GpuDeepIdleReaper::sweep_count() == sweeps_after_teardown);
            coordinator.stop();
        }
        fs::remove(tmp_key, ec);
    }

    // UPIX_GPU_DEEP_IDLE_SECS=0 keeps the Vulkan stack alive when idle,
    // while probe-only teardown still releases a probe-created stack immediately
    // and never disrupts an active inference engine.
    {
        set_env("UPIX_GPU_DEEP_IDLE_SECS", "0");
        reload_gpu_deep_idle_policy_from_env();
        auto alive_check = initialize_engine(SetupDevice::GPU);
        EXPECT(alive_check.has_value());
        note_gpu_activity();
        alive_check->reset();
        EXPECT(!is_gpu_stack_torn_down());
        std::this_thread::sleep_for(std::chrono::milliseconds{1300});
        EXPECT(!deep_idle_release_gpu_if_expired());
        EXPECT(!is_gpu_stack_torn_down());

        // Tear down so stack starts absent, then run a device probe and verify
        // immediate probe-only release + trim_process_memory() despite timeout=0.
        EXPECT(deep_idle_release_probe_gpu_stack());
        EXPECT(!is_gpu_stack_present());
        EXPECT(is_gpu_stack_torn_down());

        {
            auto probe_engine = create_ncnn_engine();
            auto devs = probe_engine->list_devices();
            EXPECT(!devs.empty());
        }
        EXPECT(live_engine_count() == 0);
        EXPECT(is_gpu_stack_present());
        const uint64_t trim_before = trim_process_memory_count();
        EXPECT(deep_idle_release_probe_gpu_stack());
        EXPECT(!is_gpu_stack_present());
        EXPECT(is_gpu_stack_torn_down());
        EXPECT(trim_process_memory_count() > trim_before);

        // Active engine guard: probe-only release refuses while an engine is live,
        // and inference continues producing byte-identical output.
        auto active_engine = initialize_engine(SetupDevice::GPU);
        EXPECT(active_engine.has_value());
        if (active_engine) {
            EXPECT((*active_engine)->load_model(param, bin).has_value());
            EXPECT(!deep_idle_release_probe_gpu_stack());
            EXPECT(is_gpu_stack_present());
            const auto out = infer_once(**active_engine, input);
            EXPECT(out == baseline);
            active_engine->reset();
        }
    }

    unset_env("UPIX_GPU_DEEP_IDLE_SECS");
    reload_gpu_deep_idle_policy_from_env();
    return failures == 0 ? 0 : 1;
}

} // namespace

int main() {
    test_policy_unit();
    test_reaper_service_unit();
    test_stack_present_arms_policy_unit();
    test_probe_only_release_unit();

    if (failures > 0) {
        std::println(stderr, "FAIL: {} assertion(s) failed (policy/reaper unit part)", failures);
        return 1;
    }

    const int rc = test_gpu_lifecycle();
    if (rc == 0 && failures == 0) {
        std::println("test_gpu_deep_idle: all OK");
    }
    return rc;
}
