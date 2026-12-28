// Shared header-only harness for GPU performance tests in share/perf/tests/.
// Centralizes percentile math, RAII NVML background polling, NVML metric
// aggregation, multi-engine GPU_VULKAN initialization, GPU identity lookup,
// and the Engine::process() worker loop so benchmark tests stay consistent.
#pragma once

#include "perf/probes.hpp"
#include "perf/test.hpp"
#include "perf/workload.hpp"

#include "core/engine.hpp"
#include "utils/logger.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace upix::perf {

// Percentile on a sorted copy of v. pct in [0,100].
inline auto percentile(std::vector<double> v, double pct) -> double {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    std::size_t idx =
        static_cast<std::size_t>(std::floor((pct / 100.0) * static_cast<double>(v.size() - 1)));
    return v[idx];
}

inline auto percentile_u(std::vector<unsigned> v, double pct) -> double {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    std::size_t idx =
        static_cast<std::size_t>(std::floor((pct / 100.0) * static_cast<double>(v.size() - 1)));
    return static_cast<double>(v[idx]);
}

// RAII background NVML sampler. Polls nvml.sample() on a fixed interval into
// `out` until stop() is called or the sampler is destroyed. When `enabled` is
// false, no thread is spawned.
class NvmlSampler {
public:
    NvmlSampler(NvmlProbe& nvml, std::vector<Sample>& out, int sample_ms,
                bool enabled = true) {
        if (!enabled) return;
        thread_ = std::jthread([&nvml, &out, sample_ms](std::stop_token st) {
            using namespace std::chrono;
            auto next = steady_clock::now();
            const auto interval = milliseconds(sample_ms);
            std::mutex m;
            std::condition_variable_any cv;
            std::unique_lock lk(m);
            while (!st.stop_requested()) {
                out.push_back(nvml.sample());
                next += interval;
                cv.wait_until(lk, st, next, [] { return false; });
            }
        });
    }

    ~NvmlSampler() { stop(); }

    NvmlSampler(const NvmlSampler&) = delete;
    auto operator=(const NvmlSampler&) -> NvmlSampler& = delete;
    NvmlSampler(NvmlSampler&&) = delete;
    auto operator=(NvmlSampler&&) -> NvmlSampler& = delete;

    void stop() {
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
    }

private:
    std::jthread thread_;
};

// Aggregated GPU utilization, memory, and power metrics from NVML samples.
struct NvmlSummary {
    double gpu_util_avg = 0.0;
    double gpu_util_p50 = 0.0;
    double gpu_util_p99 = 0.0;
    double gpu_util_peak = 0.0;
    double active_ratio = 0.0;  // % of samples where gpu_util_pct >= 10
    double mem_avg_mb = 0.0;
    double power_avg_w = 0.0;
    double power_peak_w = 0.0;
};

inline auto summarize_nvml(const std::vector<Sample>& samples) -> NvmlSummary {
    NvmlSummary out;
    if (samples.empty()) return out;

    std::vector<unsigned> utils;
    std::vector<unsigned> mems;
    std::vector<unsigned> powers;
    for (const auto& s : samples) {
        if (s.gpu_util_pct) utils.push_back(*s.gpu_util_pct);
        if (s.mem_used_mb) mems.push_back(*s.mem_used_mb);
        if (s.power_w) powers.push_back(*s.power_w);
    }
    if (!utils.empty()) {
        double sum = 0.0;
        for (auto u : utils) sum += static_cast<double>(u);
        out.gpu_util_avg = sum / static_cast<double>(utils.size());
        out.gpu_util_p50 = percentile_u(utils, 50.0);
        out.gpu_util_p99 = percentile_u(utils, 99.0);
        out.gpu_util_peak = static_cast<double>(*std::max_element(utils.begin(), utils.end()));
        // active_ratio = fraction of samples where util >= 10% (GPU awake).
        int active = 0;
        for (auto u : utils) {
            if (u >= 10) ++active;
        }
        out.active_ratio = static_cast<double>(active) / static_cast<double>(utils.size()) * 100.0;
    }
    if (!mems.empty()) {
        double sum = 0.0;
        for (auto m : mems) sum += static_cast<double>(m);
        out.mem_avg_mb = sum / static_cast<double>(mems.size());
    }
    if (!powers.empty()) {
        double sum = 0.0;
        for (auto p : powers) sum += static_cast<double>(p);
        out.power_avg_w = sum / static_cast<double>(powers.size());
        out.power_peak_w = static_cast<double>(*std::max_element(powers.begin(), powers.end()));
    }
    return out;
}

// Result of creating and loading N independent GPU_VULKAN engines.
struct EngineInitResult {
    std::vector<std::unique_ptr<Engine>> engines;
    int exit_code = 0;  // 0 = ok, 2 = GPU init failed, 3 = model load failed
};

// Creates, initializes on DeviceType::GPU_VULKAN, and loads the configured
// model into `count` independent engines. Preserves exit codes 2 (init failure)
// and 3 (model load failure).
inline auto init_vulkan_engines(int count, const TestConfig& cfg) -> EngineInitResult {
    EngineInitResult res;
    if (count > 0) {
        res.engines.reserve(static_cast<std::size_t>(count));
    }
    for (int i = 0; i < count; ++i) {
        auto e = create_ncnn_engine();
        auto init_res = e->initialize(DeviceType::GPU_VULKAN);
        if (!init_res) {
            LOG_ERROR("Perf", "GPU init failed (engine {}): {}", i,
                      init_res.error().message);
            res.engines.clear();
            res.exit_code = 2;
            return res;
        }
        auto load_res = e->load_model(cfg.model_param, cfg.model_bin);
        if (!load_res) {
            LOG_ERROR("Perf", "model load failed (engine {}): {}", i,
                      load_res.error().message);
            res.engines.clear();
            res.exit_code = 3;
            return res;
        }
        res.engines.push_back(std::move(e));
    }
    return res;
}

// Capture GPU identity for meta events. Prefer NVML's marketing name when
// available; fall back to the engine's Vulkan device name, or "unknown".
inline auto resolve_gpu_name(const NvmlProbe& nvml, bool has_nvml, Engine& engine) -> std::string {
    std::string gpu_name = has_nvml ? nvml.device_name() : std::string{};
    if (gpu_name.empty()) {
        for (const auto& d : engine.list_devices()) {
            if (d.type == DeviceType::GPU_VULKAN) {
                gpu_name = d.name;
                break;
            }
        }
    }
    return gpu_name.empty() ? "unknown" : gpu_name;
}

// Per-worker tile-latency samples and status collected during a timed run.
struct WorkerStats {
    std::vector<double> tile_ms;
    int iterations = 0;
    bool failed = false;
};

// Shared fail-fast signal between worker threads and the parent harness.
// Any failing worker calls signal_failure(), which wakes wait_for() immediately
// and lets sibling workers observe has_failed() without waiting for the full
// timed duration.
struct WorkerAbortState {
    std::atomic<bool> failed{false};
    std::mutex mutex;
    std::condition_variable cv;

    void signal_failure() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            failed.store(true, std::memory_order_release);
        }
        cv.notify_all();
    }

    auto has_failed() const -> bool { return failed.load(std::memory_order_acquire); }

    // Waits up to `duration` for a worker failure. Returns true if aborted early.
    auto wait_for(std::chrono::duration<double> duration) -> bool {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, duration, [this] { return failed.load(std::memory_order_acquire); });
    }
};

// Loops Engine::process() on a thread-owned synthetic tile until stop is
// requested or a sibling fails, recording per-tile latency into `stats`.
inline auto run_engine_worker(std::stop_token stop, Engine& engine, const TestConfig& cfg, Workload& wl,
                              WorkerStats& stats, std::string_view error_prefix = "engine process failed",
                              WorkerAbortState* abort = nullptr) -> void {
    // Each thread owns its own tile buffers (process reads/writes them).
    auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
    std::atomic<bool> local_cancel{false};
    const std::atomic<bool>& cancel = abort ? abort->failed : local_cancel;

    TimerProbe tile_timer;
    tile_timer.start();

    while (!stop.stop_requested() && !(abort && abort->has_failed())) {
        tile_timer.tic();
        auto res = engine.process(tp.input.get(), tp.output.get(),
                                  cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
        double ms = tile_timer.toc();
        if (!res) {
            LOG_ERROR("Perf", "{}: {}", error_prefix, res.error().message);
            stats.failed = true;
            if (abort) {
                abort->signal_failure();
            }
            return;
        }
        stats.tile_ms.push_back(ms);
        ++stats.iterations;
    }
}

} // namespace upix::perf
