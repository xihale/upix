#include "perf/test.hpp"
#include "perf/probes.hpp"
#include "perf/reporter.hpp"
#include "perf/tests/gpu_harness.hpp"
#include "perf/workload.hpp"

#include "core/engine.hpp"
#include "utils/benchmark.hpp"  // Timer
#include "utils/logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace upix::perf {

namespace {

// Per-thread tile-latency samples + aggregate probe samples collected by a
// background sampler thread (one sampler for the whole run, shared across all
// worker threads — NVML probes the device, which is shared).
struct ConcurrencyResult {
    std::vector<std::vector<double>> per_thread_tile_ms;  // [thread] -> latencies
    std::vector<Sample> samples;                          // NVML samples
    double wall_ms = 0.0;
    int total_iterations = 0;
};

auto summarize_concurrent(const ConcurrencyResult& r, const std::vector<WorkerStats>& workers, int concurrency,
                          Reporter& rep, bool failed) -> double {
    // Aggregate tiles/sec = total tiles / wall time.
    double tiles_per_s = 0.0;
    if (r.wall_ms > 0.0) tiles_per_s = r.total_iterations / (r.wall_ms / 1000.0);

    // Aggregate latency across all threads (for an overall per-tile number).
    std::vector<double> all_ms;
    all_ms.reserve(static_cast<size_t>(r.total_iterations));
    for (const auto& w : workers) {
        for (double m : w.tile_ms) all_ms.push_back(m);
    }
    double ms_avg = 0.0, ms_p50 = 0.0, ms_p99 = 0.0;
    if (!all_ms.empty()) {
        double sum = 0.0;
        for (double m : all_ms) sum += m;
        ms_avg = sum / static_cast<double>(all_ms.size());
        ms_p50 = percentile(all_ms, 50.0);
        ms_p99 = percentile(all_ms, 99.0);
    }

    // GPU metrics from the shared NVML sampler.
    const NvmlSummary nvml_stats = summarize_nvml(r.samples);

    // Summary JSONL — same shape as gpu-efficiency plus concurrency + per-thread.
    std::string per_thread;
    for (size_t i = 0; i < workers.size(); ++i) {
        if (i) per_thread += ',';
        double t_avg = 0.0;
        if (!workers[i].tile_ms.empty()) {
            double s = 0.0;
            for (double m : workers[i].tile_ms) s += m;
            t_avg = s / static_cast<double>(workers[i].tile_ms.size());
        }
        char tb[64];
        int tn = std::snprintf(tb, sizeof(tb), "{\"iters\":%d,\"ms_avg\":%.3f}",
                               workers[i].iterations, t_avg);
        if (tn > 0) {
            per_thread.append(tb, std::min(static_cast<size_t>(tn), sizeof(tb) - 1));
        }
    }

    char buf[1024];
    int n = std::snprintf(buf, sizeof(buf),
                          "\"device\":\"gpu\",\"concurrency\":%d,\"iterations\":%d,\"tiles_per_s\":%.4f,"
                          "\"ms_avg\":%.3f,\"ms_p50\":%.3f,\"ms_p99\":%.3f,"
                          "\"gpu_util_avg\":%.2f,\"gpu_util_p50\":%.2f,\"gpu_util_p99\":%.2f,\"gpu_util_peak\":%.2f,"
                          "\"active_ratio\":%.2f,\"mem_avg_mb\":%.2f,\"power_avg_w\":%.2f,\"power_peak_w\":%.2f,"
                          "\"failed\":%s,\"per_thread\":[%s]",
                          concurrency, r.total_iterations, tiles_per_s, ms_avg, ms_p50, ms_p99, nvml_stats.gpu_util_avg,
                          nvml_stats.gpu_util_p50, nvml_stats.gpu_util_p99, nvml_stats.gpu_util_peak,
                          nvml_stats.active_ratio, nvml_stats.mem_avg_mb, nvml_stats.power_avg_w,
                          nvml_stats.power_peak_w, failed ? "true" : "false", per_thread.c_str());
    if (n > 0) {
        rep.emit_summary(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof(buf) - 1)));
    }

    // Console block — mirrors gpu-efficiency so the two are eyeball-comparable.
    std::print("\n┌─ [gpu x{}] ─────────────────────────────\n", concurrency);
    std::print("│ iterations   : {} (aggregate across {} threads)\n", r.total_iterations, concurrency);
    std::print("│ wall time    : {:.1f} ms\n", r.wall_ms);
    std::print("│ tiles/sec    : {:.2f}  (aggregate)\n", tiles_per_s);
    std::print("│ tile latency : avg {:.3f} ms | p50 {:.3f} ms | p99 {:.3f} ms\n",
               ms_avg, ms_p50, ms_p99);
    if (!r.samples.empty()) {
        std::print("│ GPU util     : avg {:.1f}% | p50 {:.1f}% | p99 {:.1f}% | peak {:.1f}%\n",
                   nvml_stats.gpu_util_avg, nvml_stats.gpu_util_p50,
                   nvml_stats.gpu_util_p99, nvml_stats.gpu_util_peak);
        std::print("│ active_ratio : {:.1f}%  (samples with util ≥ 10%)\n", nvml_stats.active_ratio);
        std::print("│ GPU memory   : avg {:.0f} MB\n", nvml_stats.mem_avg_mb);
        std::print("│ GPU power    : avg {:.1f} W | peak {:.1f} W\n",
                   nvml_stats.power_avg_w, nvml_stats.power_peak_w);
    }
    std::print("│ per-thread   :\n");
    for (size_t i = 0; i < workers.size(); ++i) {
        double t_avg = 0.0;
        if (!workers[i].tile_ms.empty()) {
            double s = 0.0;
            for (double m : workers[i].tile_ms) s += m;
            t_avg = s / static_cast<double>(workers[i].tile_ms.size());
        }
        std::print("│   t{} : {} iters, avg {:.3f} ms\n", i, workers[i].iterations, t_avg);
    }
    std::print("└─────────────────────────────────────────\n");

    return tiles_per_s;
}

} // namespace

auto GpuConcurrencyTest::run(const TestConfig& cfg, Reporter& rep) -> int {
    const int concurrency = std::max(1, cfg.concurrency);

    Workload wl;

    NvmlProbe nvml;
    bool has_nvml = nvml.start();
    if (!has_nvml) {
        LOG_WARNING("Perf", "NVML unavailable (no NVIDIA driver or libnvidia-ml); "
                            "GPU metrics will be absent, timing-only mode.");
    }

    // Build N independent engines. Each gets its OWN ncnn::Net + VkCompute.
    // Model load is serialized by g_vulkan_model_load_mutex inside ncnn_engine
    // anyway, so we load all N up front (single-threaded) and only then spawn
    // workers — the workers only call process().
    auto init = init_vulkan_engines(concurrency, cfg);
    if (init.exit_code != 0) {
        nvml.stop();
        return init.exit_code;
    }
    auto& engines = init.engines;
    for (auto& engine : engines) {
        engine->set_scale_factor(cfg.scale);
    }

    // Meta event. Reuse engine 0 for device identity / memory info.
    Engine& e0 = *engines.front();
    const std::string gpu_name = resolve_gpu_name(nvml, has_nvml, e0);
    auto mem = e0.get_memory_info();

    char meta[512];
    int n = std::snprintf(meta, sizeof(meta),
        "\"test\":\"gpu-concurrency\",\"model\":\"%s\",\"scale\":%d,"
        "\"tile_w\":%d,\"tile_h\":%d,\"channels\":%d,\"concurrency\":%d,"
        "\"duration_s\":%.1f,\"warmup_s\":%.1f,\"device\":\"%s\",\"vram_mb\":%zu,\"nvml\":%s",
        cfg.model_name.c_str(), cfg.scale,
        cfg.tile_width, cfg.tile_height, cfg.channels, concurrency,
        cfg.duration_s, cfg.warmup_s, gpu_name.c_str(), mem.first,
        has_nvml ? "true" : "false");
    if (n > 0) {
        rep.emit_meta(std::string_view(meta, std::min(static_cast<size_t>(n), sizeof(meta) - 1)));
    }

    std::print("\n═══ GPU Concurrency Test ═══\n");
    std::print("model: {} ({}x), tile {}x{}x{}, concurrency {} (independent engines)\n",
               cfg.model_name, cfg.scale, cfg.tile_width, cfg.tile_height, cfg.channels,
               concurrency);
    std::print("warmup {:.1f}s, duration {:.1f}s\n", cfg.warmup_s, cfg.duration_s);
    std::print("GPU: {}, VRAM {:.0f} MB, NVML {}\n",
               gpu_name, static_cast<double>(mem.first), has_nvml ? "active" : "absent");

    // ---- Warmup: each engine warms up sequentially (still under the model-load
    // mutex domain; cheap, and avoids any first-submit ordering surprises). ----
    bool warmup_failed = false;
    {
        auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        std::atomic<bool> cancel{false};
        Timer warm_timer;
        for (int i = 0; i < concurrency && !warmup_failed; ++i) {
            if (cfg.warmup_s <= 0) break;
            // Give each engine a few warm iterations so its first timed submit
            // isn't a cold path. Use a fixed small count per engine rather than
            // a per-engine timer so warmup is bounded regardless of tile cost.
            for (int w = 0; w < 3; ++w) {
                auto res = engines[static_cast<size_t>(i)]->process(
                    tp.input.get(), tp.output.get(),
                    cfg.tile_width, cfg.tile_height,
                    cfg.channels, cancel);
                if (!res) {
                    LOG_ERROR("Perf", "warmup process failed (engine {}): {}", i, res.error().message);
                    warmup_failed = true;
                    break;
                }
            }
        }
        (void)warm_timer;
    }
    if (warmup_failed) {
        ConcurrencyResult empty_res;
        std::vector<WorkerStats> empty_workers(static_cast<size_t>(concurrency));
        (void)summarize_concurrent(empty_res, empty_workers, concurrency, rep, /*failed=*/true);
        nvml.stop();
        return 1;
    }

    // ---- Timed concurrent phase ----
    ConcurrencyResult r;
    r.per_thread_tile_ms.resize(static_cast<size_t>(concurrency));
    std::vector<WorkerStats> workers(static_cast<size_t>(concurrency));
    WorkerAbortState abort;

    NvmlSampler sampler(nvml, r.samples, cfg.sample_ms);

    // Spawn workers, each bound to its own engine.
    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(concurrency));
    for (size_t i = 0; i < static_cast<size_t>(concurrency); ++i) {
        threads.emplace_back(run_engine_worker, std::ref(*engines[i]), std::ref(cfg), std::ref(wl),
                             std::ref(workers[i]), std::string_view("concurrent process failed"), &abort);
    }

    // Wait for the configured duration, or abort immediately if any worker fails.
    Timer phase_timer;
    (void)abort.wait_for(std::chrono::duration<double>(cfg.duration_s));
    for (auto& t : threads) t.request_stop();
    for (auto& t : threads) t.join();

    r.wall_ms = phase_timer.elapsed_ms();
    bool any_failed = abort.has_failed();
    for (const auto& w : workers) {
        r.total_iterations += w.iterations;
        if (w.failed) any_failed = true;
    }
    const bool phase_failed = any_failed || r.total_iterations == 0;
    if (r.total_iterations == 0 && !any_failed) {
        LOG_ERROR("Perf", "gpu-concurrency completed 0 tiles");
    }

    sampler.stop();

    // Emit per-tile events. The tile index space is global; we emit each
    // thread's tiles in order. (We did NOT emit these inline from workers to
    // avoid the reporter-lock hot path affecting timing; emit post-hoc.)
    int global_i = 0;
    for (const auto& w : workers) {
        for (double ms : w.tile_ms) {
            rep.emit_tile(global_i++, ms);
        }
    }
    for (const auto& s : r.samples) rep.emit_sample(s, "gpu");

    double tps = summarize_concurrent(r, workers, concurrency, rep, phase_failed);
    (void)tps;

    // Engines released when the vector goes out of scope.
    nvml.stop();
    return phase_failed ? 1 : 0;
}

} // namespace upix::perf
