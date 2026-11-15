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
    std::printf("[%s] initialize=%.1fms load_model=%.1fms total=%.1fms device=%s\n",
                tag, init_ms, ms_since(t_load), ms_since(t_all),
                engine.current_device() == upix::DeviceType::GPU_VULKAN ? "GPU" : "CPU");
    return std::move(*made);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || std::strstr(argv[1], ".param") == nullptr) {
        std::fprintf(stderr, "usage: %s <model.param>\n", argv[0]);
        return 2;
    }
    Paths p{argv[1], std::string(argv[1]).substr(0, std::string(argv[1]).size() - 6) + ".bin"};

    // Phase 0 — the very first cycle on the process (cold: ncnn gpu instance,
    // device enumeration, shader-module compilation).
    std::printf("== cold recreate (first in process) ==\n");
    auto cold = full_recreate(p, "cold");
    if (!cold) {
        std::fprintf(stderr, "cold cycle failed: %s\n", cold.error().c_str());
        return 1;
    }
    std::printf("MARK vram=loaded-after-cold\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    // Warm full recreates — exactly what an idle wake pays today.
    std::printf("== warm recreates (today's idle-wake path) ==\n");
    cold->reset();  // destroy: unload_model + net dtor (weights freed)
    std::printf("MARK vram=after-full-destroy\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    double recreate_total = 0.0;
    double destroy_total = 0.0;
    constexpr int kWarmCycles = 5;
    for (int i = 0; i < kWarmCycles; ++i) {
        const auto t0 = Clock::now();
        auto eng = full_recreate(p, "recreate");
        if (!eng) {
            std::fprintf(stderr, "warm recreate failed: %s\n", eng.error().c_str());
            return 1;
        }
        recreate_total += ms_since(t0);
        eng->reset();
        destroy_total += ms_since(t0);
    }

    // Shell reloads — the candidate idle-wake path: one engine object kept,
    // only the net/weights torn down and reloaded.
    std::printf("== shell reloads (candidate idle-wake path) ==\n");
    auto shell = full_recreate(p, "shell-first");
    if (!shell) {
        std::fprintf(stderr, "shell creation failed: %s\n", shell.error().c_str());
        return 1;
    }
    double shell_total = 0.0;
    for (int i = 0; i < kWarmCycles; ++i) {
        const auto t0 = Clock::now();
        (*shell)->unload_model();
        const double unload_ms = ms_since(t0);
        auto loaded = (*shell)->load_model(p.param, p.bin);
        if (!loaded) {
            std::fprintf(stderr, "shell reload failed: %s\n", loaded.error().message.c_str());
            return 1;
        }
        shell_total += ms_since(t0);
        std::printf("[shell] unload=%.1fms load_model=%.1fms cycle=%.1fms\n",
                    unload_ms, ms_since(t0) - unload_ms, ms_since(t0));
    }

    std::printf("== summary (mean of %d cycles) ==\n", kWarmCycles);
    std::printf("full recreate: %.1fms + destroy %.1fms = %.1fms per idle cycle\n",
                recreate_total / kWarmCycles,
                (destroy_total - recreate_total) / kWarmCycles,
                destroy_total / kWarmCycles);
    std::printf("shell reload : %.1fms per idle cycle (unload+load on kept object)\n",
                shell_total / kWarmCycles);

    std::printf("MARK vram=loaded-after-shell-reload\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    const auto t0 = Clock::now();
    (*shell)->unload_model();
    std::printf("[shell] final unload=%.1fms (object kept alive)\n", ms_since(t0));
    std::printf("MARK vram=after-shell-unload-object-alive\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    shell->reset();

    std::printf("probe done\n");
    return 0;
}
