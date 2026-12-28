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
#include <cstdio>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace upix::perf {

namespace {

// Run one backend (CPU or GPU) under load, sampling the probe in a background
// thread. Returns the per-tile timing samples and the probe samples collected.
struct PhaseResult {
    std::vector<double> tile_ms;          // per-iteration elapsed
    std::vector<Sample> samples;          // probe samples over the run
    double wall_ms = 0.0;
    int iterations = 0;
    bool failed = false;
};

auto run_phase(Engine& engine, const TestConfig& cfg, DeviceType dev,
               NvmlProbe& nvml, Workload& wl, Reporter& rep,
               std::string_view device_label) -> PhaseResult {
    PhaseResult r;
    std::vector<Sample>& samples = r.samples;

    Timer wall;
    TimerProbe tile_timer;
    tile_timer.start();

    // Warmup: run until warmup window elapses (discard timing).
    const size_t stream_depth = engine.float_stream_depth();
    std::atomic<bool> cancel{false};
    Timer warm_timer;
    if (stream_depth > 1) {
        std::vector<TensorPair> warm_tps;
        warm_tps.reserve(stream_depth);
        for (size_t s = 0; s < stream_depth; ++s) {
            warm_tps.push_back(wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale));
        }
        size_t warm_in_flight = 0;
        size_t warm_tail = 0;
        bool warmup_failed = false;
        while (cfg.warmup_s > 0 && warm_timer.elapsed_seconds() < cfg.warmup_s) {
            if (warm_in_flight == stream_depth) {
                auto ares = engine.await_next_float();
                --warm_in_flight;
                if (!ares) {
                    LOG_ERROR("Perf", "warmup await failed: {}", ares.error().message);
                    warmup_failed = true;
                    break;
                }
            }
            auto& tp = warm_tps[warm_tail];
            auto sres = engine.submit_float_async(tp.input.get(), tp.output.get(),
                                                  cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
            if (!sres) {
                LOG_ERROR("Perf", "warmup submit failed: {}", sres.error().message);
                warmup_failed = true;
                break;
            }
            warm_tail = (warm_tail + 1) % stream_depth;
            ++warm_in_flight;
        }
        if (auto fres = engine.flush_float_stream(); !fres) {
            LOG_ERROR("Perf", "warmup flush failed: {}", fres.error().message);
            warmup_failed = true;
        }
        if (warmup_failed) {
            r.failed = true;
            return r;
        }
    } else {
        auto warm_tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        while (cfg.warmup_s > 0 && warm_timer.elapsed_seconds() < cfg.warmup_s) {
            auto res = engine.process(warm_tp.input.get(), warm_tp.output.get(),
                                      cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
            if (!res) {
                LOG_ERROR("Perf", "warmup process failed: {}", res.error().message);
                r.failed = true;
                return r;
            }
        }
    }

    // Background sampler started after warmup so samples cover only timed iterations.
    NvmlSampler sampler(nvml, samples, cfg.sample_ms);

    // Timed phase.
    Timer phase_timer;
    int i = 0;
    if (stream_depth > 1) {
        std::vector<TensorPair> tps;
        tps.reserve(stream_depth);
        for (size_t s = 0; s < stream_depth; ++s) {
            tps.push_back(wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale));
        }
        std::vector<std::chrono::steady_clock::time_point> submit_ts(stream_depth);
        size_t head = 0;
        size_t tail = 0;
        size_t in_flight = 0;
        int submitted = 0;
        bool failed = false;

        auto retire_one = [&]() -> bool {
            auto ares = engine.await_next_float();
            const auto done_ts = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(
                done_ts - submit_ts[head]).count();
            head = (head + 1) % stream_depth;
            --in_flight;
            if (!ares) {
                LOG_ERROR("Perf", "pipelined await failed: {}", ares.error().message);
                failed = true;
                return false;
            }
            r.tile_ms.push_back(ms);
            rep.emit_tile(i, ms);
            ++i;
            return true;
        };

        while (true) {
            if (cfg.iterations > 0 && submitted >= cfg.iterations) {
                break;
            }
            if (cfg.iterations <= 0 && phase_timer.elapsed_seconds() >= cfg.duration_s) {
                break;
            }
            if (in_flight == stream_depth) {
                if (!retire_one()) {
                    break;
                }
            }
            submit_ts[tail] = std::chrono::steady_clock::now();
            auto& tp = tps[tail];
            auto sres = engine.submit_float_async(tp.input.get(), tp.output.get(),
                                                  cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
            if (!sres) {
                LOG_ERROR("Perf", "pipelined submit failed: {}", sres.error().message);
                failed = true;
                break;
            }
            tail = (tail + 1) % stream_depth;
            ++in_flight;
            ++submitted;
        }
        while (in_flight > 0) {
            if (!retire_one()) {
                break;
            }
        }
        if (failed) {
            (void)engine.flush_float_stream();
            r.failed = true;
        }
    } else {
        auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        while (true) {
            tile_timer.tic();
            auto res = engine.process(tp.input.get(), tp.output.get(),
                                      cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
            double ms = tile_timer.toc();
            if (!res) {
                LOG_ERROR("Perf", "process failed: {}", res.error().message);
                r.failed = true;
                break;
            }
            r.tile_ms.push_back(ms);
            rep.emit_tile(i, ms);
            ++i;
            if (cfg.iterations > 0) {
                if (i >= cfg.iterations) break;
            } else {
                if (phase_timer.elapsed_seconds() >= cfg.duration_s) break;
            }
        }
    }
    r.wall_ms = phase_timer.elapsed_ms();
    r.iterations = i;
    if (r.iterations == 0) {
        r.failed = true;
    }

    sampler.stop();

    // Emit samples for this phase.
    for (const auto& s : samples) {
        rep.emit_sample(s, device_label);
    }
    (void)wall;
    (void)dev;
    return r;
}

// Summarize one phase and emit a summary event + console block.
auto summarize(const PhaseResult& r, std::string_view device_label, Reporter& rep) -> double {
    double tiles_per_s = 0.0;
    if (r.wall_ms > 0.0) tiles_per_s = r.iterations / (r.wall_ms / 1000.0);

    double ms_avg = 0.0, ms_p50 = 0.0, ms_p99 = 0.0;
    if (!r.tile_ms.empty()) {
        double sum = 0.0;
        for (double m : r.tile_ms) sum += m;
        ms_avg = sum / static_cast<double>(r.tile_ms.size());
        ms_p50 = percentile(r.tile_ms, 50.0);
        ms_p99 = percentile(r.tile_ms, 99.0);
    }

    // GPU metrics (only present if NVML was sampling — i.e. GPU phase).
    const NvmlSummary nvml_stats = summarize_nvml(r.samples);

    // Summary JSONL.
    char buf[640];
    int n = std::snprintf(buf, sizeof(buf),
                          "\"device\":\"%.*s\",\"iterations\":%d,\"tiles_per_s\":%.4f,"
                          "\"ms_avg\":%.3f,\"ms_p50\":%.3f,\"ms_p99\":%.3f,"
                          "\"gpu_util_avg\":%.2f,\"gpu_util_p50\":%.2f,\"gpu_util_p99\":%.2f,\"gpu_util_peak\":%.2f,"
                          "\"active_ratio\":%.2f,\"mem_avg_mb\":%.2f,\"power_avg_w\":%.2f,\"power_peak_w\":%.2f,"
                          "\"failed\":%s",
                          static_cast<int>(device_label.size()), device_label.data(), r.iterations, tiles_per_s, ms_avg,
                          ms_p50, ms_p99, nvml_stats.gpu_util_avg, nvml_stats.gpu_util_p50, nvml_stats.gpu_util_p99,
                          nvml_stats.gpu_util_peak, nvml_stats.active_ratio, nvml_stats.mem_avg_mb,
                          nvml_stats.power_avg_w, nvml_stats.power_peak_w, r.failed ? "true" : "false");
    if (n > 0) {
        rep.emit_summary(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof(buf) - 1)));
    }

    // Console block.
    std::print("\n┌─ [{}] ─────────────────────────────────\n", std::string(device_label));
    std::print("│ iterations   : {}\n", r.iterations);
    std::print("│ wall time    : {:.1f} ms\n", r.wall_ms);
    std::print("│ tiles/sec    : {:.2f}\n", tiles_per_s);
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
    std::print("└─────────────────────────────────────────\n");

    return tiles_per_s;
}

} // namespace

auto GpuEfficiencyTest::run(const TestConfig& cfg, Reporter& rep) -> int {
    Workload wl;

    NvmlProbe nvml;
    bool has_nvml = nvml.start();
    if (!has_nvml) {
        LOG_WARNING("Perf", "NVML unavailable (no NVIDIA driver or libnvidia-ml); "
                            "GPU metrics will be absent, timing-only mode.");
    }

    // Meta event: device + config context.
    auto init = init_vulkan_engines(1, cfg);
    if (init.exit_code != 0) {
        nvml.stop();
        return init.exit_code;
    }
    auto& engine = init.engines.front();
    // Output-shape expectations must match the resolved model's scale
    // (cmd_process does the same after load_model).
    engine->set_scale_factor(cfg.scale);

    // Capture GPU identity for the meta event. Prefer NVML's marketing name
    // (accurate); fall back to the engine's generic "Vulkan GPU-N" label.
    const std::string gpu_name = resolve_gpu_name(nvml, has_nvml, *engine);
    auto mem = engine->get_memory_info();

    char meta[512];
    int n = std::snprintf(meta, sizeof(meta),
        "\"test\":\"gpu-efficiency\",\"model\":\"%s\",\"scale\":%d,"
        "\"tile_w\":%d,\"tile_h\":%d,\"channels\":%d,\"duration_s\":%.1f,\"warmup_s\":%.1f,"
        "\"device\":\"%s\",\"vram_mb\":%zu,\"nvml\":%s",
        cfg.model_name.c_str(), cfg.scale,
        cfg.tile_width, cfg.tile_height, cfg.channels, cfg.duration_s, cfg.warmup_s,
        gpu_name.c_str(), mem.first, has_nvml ? "true" : "false");
    if (n > 0) {
        rep.emit_meta(std::string_view(meta, std::min(static_cast<size_t>(n), sizeof(meta) - 1)));
    }

    std::print("\n═══ GPU Efficiency Test ═══\n");
    std::print("model: {} ({}x), tile {}x{}x{}, warmup {:.1f}s, duration {:.1f}s\n",
               cfg.model_name, cfg.scale, cfg.tile_width, cfg.tile_height, cfg.channels,
               cfg.warmup_s, cfg.duration_s);
    std::print("GPU: {}, VRAM {:.0f} MB, NVML {}\n",
               gpu_name, static_cast<double>(mem.first), has_nvml ? "active" : "absent");

    // ---- GPU phase ----
    double gpu_tps = 0.0;
    bool test_failed = false;
    {
        auto r = run_phase(*engine, cfg, DeviceType::GPU_VULKAN, nvml, wl, rep, "gpu");
        gpu_tps = summarize(r, "gpu", rep);
        if (r.failed || r.iterations == 0) {
            test_failed = true;
        }
    }

    // ---- CPU phase (optional baseline) ----
    double cpu_tps = 0.0;
    if (!test_failed && cfg.cpu_baseline) {
        auto cpu_engine = create_ncnn_engine();
        auto ci = cpu_engine->initialize(DeviceType::CPU);
        if (!ci) {
            LOG_WARNING("Perf", "CPU init failed, skipping baseline: {}", ci.error().message);
        } else {
            auto cl = cpu_engine->load_model(cfg.model_param, cfg.model_bin);
            if (!cl) {
                LOG_WARNING("Perf", "CPU model load failed, skipping baseline: {}", cl.error().message);
            } else {
                cpu_engine->set_scale_factor(cfg.scale);
                auto r = run_phase(*cpu_engine, cfg, DeviceType::CPU, nvml, wl, rep, "cpu");
                cpu_tps = summarize(r, "cpu", rep);
                if (r.failed || r.iterations == 0) {
                    test_failed = true;
                }
            }
        }
    }

    // ---- Comparison ----
    if (!test_failed && cfg.cpu_baseline && gpu_tps > 0.0) {
        rep.emit_comparison(gpu_tps, cpu_tps);
        double speedup = cpu_tps > 0.0 ? gpu_tps / cpu_tps : 0.0;
        std::print("\n── Comparison ──\n");
        std::print("GPU {:.2f} tiles/s  vs  CPU {:.2f} tiles/s  →  speedup ×{:.2f}\n",
                   gpu_tps, cpu_tps, speedup);
    }

    if (has_nvml) {
        // Bottleneck hint: if GPU util is low, the GPU is starving (CPU-bound).
        // Computed from the GPU phase samples we already summarized.
    }

    nvml.stop();
    return test_failed ? 1 : 0;
}

} // namespace upix::perf
