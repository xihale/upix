// Diagnostic probe (NOT part of the test suite — needs a real GPU + model):
// decomposes the Coordinator's idle-wake engine rebuild path into its phases
// and compares the two candidate wake strategies on real hardware:
//   A. full recreate (today): destroy engine → initialize_engine() → load_model()
//   B. shell reload (candidate): keep the engine object, unload_model() → load_model()
// Run: xmake build -y probe_engine_rebuild
//      desktop/build/tests/probe_engine_rebuild <model.param>
// Sample VRAM alongside with:
//   nvidia-smi --query-compute-apps=pid,used_memory --format=csv,noheader
#include "core/engine.hpp"
#include "core/engine_setup.hpp"
#include "core/model_manager.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <print>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Paths {
    std::string param;
    std::string bin;
};

// One full create→initialize→load cycle (the coordinator's factory + reload).
auto full_recreate(const Paths& p, const char* tag)
    -> std::expected<std::unique_ptr<upix::Engine>, std::string> {
    const auto t_all = Clock::now();
    auto made = upix::initialize_engine(upix::SetupDevice::GPU_THEN_CPU);
    if (!made) {
        return std::unexpected(made.error());
    }
    const double init_ms = ms_since(t_all);
    auto& engine = **made;
    const auto t_load = Clock::now();
    auto loaded = engine.load_model(p.param, p.bin);
    if (!loaded) {
        return std::unexpected(loaded.error().message);
    }
    std::println("[{}] initialize={:.1f}ms load_model={:.1f}ms total={:.1f}ms device={}",
                 tag, init_ms, ms_since(t_load), ms_since(t_all),
                 engine.current_device() == upix::DeviceType::GPU_VULKAN ? "GPU" : "CPU");
    return std::move(*made);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::strstr(argv[1], ".param") == nullptr) {
        std::println(stderr, "usage: {} <model.param>", argv[0]);
        return 2;
    }
    Paths p{argv[1], std::string(argv[1]).substr(0, std::string(argv[1]).size() - 6) + ".bin"};

    // Phase 0 — the very first cycle on the process (cold: ncnn gpu instance,
    // device enumeration, shader-module compilation).
    std::println("== cold recreate (first in process) ==");
    auto cold = full_recreate(p, "cold");
    if (!cold) {
        std::println(stderr, "cold cycle failed: {}", cold.error());
        return 1;
    }
    std::println("MARK vram=loaded-after-cold");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    // Warm full recreates — exactly what an idle wake pays today.
    std::println("== warm recreates (today's idle-wake path) ==");
    cold->reset();  // destroy: unload_model + net dtor (weights freed)
    std::println("MARK vram=after-full-destroy");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    double recreate_total = 0.0;
    double destroy_total = 0.0;
    constexpr int kWarmCycles = 5;
    for (int i = 0; i < kWarmCycles; ++i) {
        const auto t0 = Clock::now();
        auto eng = full_recreate(p, "recreate");
        if (!eng) {
            std::println(stderr, "warm recreate failed: {}", eng.error());
            return 1;
        }
        recreate_total += ms_since(t0);
        eng->reset();
        destroy_total += ms_since(t0);
    }

    // Shell reloads — the candidate idle-wake path: one engine object kept,
    // only the net/weights torn down and reloaded.
    std::println("== shell reloads (candidate idle-wake path) ==");
    auto shell = full_recreate(p, "shell-first");
    if (!shell) {
        std::println(stderr, "shell creation failed: {}", shell.error());
        return 1;
    }
    double shell_total = 0.0;
    for (int i = 0; i < kWarmCycles; ++i) {
        const auto t0 = Clock::now();
        (*shell)->unload_model();
        const double unload_ms = ms_since(t0);
        auto loaded = (*shell)->load_model(p.param, p.bin);
        if (!loaded) {
            std::println(stderr, "shell reload failed: {}", loaded.error().message);
            return 1;
        }
        shell_total += ms_since(t0);
        std::println("[shell] unload={:.1f}ms load_model={:.1f}ms cycle={:.1f}ms",
                     unload_ms, ms_since(t0) - unload_ms, ms_since(t0));
    }

    std::println("== summary (mean of {} cycles) ==", kWarmCycles);
    std::println("full recreate: {:.1f}ms + destroy {:.1f}ms = {:.1f}ms per idle cycle",
                 recreate_total / kWarmCycles,
                 (destroy_total - recreate_total) / kWarmCycles,
                 destroy_total / kWarmCycles);
    std::println("shell reload : {:.1f}ms per idle cycle (unload+load on kept object)",
                 shell_total / kWarmCycles);

    std::println("MARK vram=loaded-after-shell-reload");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    const auto t0 = Clock::now();
    (*shell)->unload_model();
    std::println("[shell] final unload={:.1f}ms (object kept alive)", ms_since(t0));
    std::println("MARK vram=after-shell-unload-object-alive");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    shell->reset();

    std::println("probe done");
    return 0;
}
