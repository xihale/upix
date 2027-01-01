// GpuReuseTest: A/B experiment — does reusing one ncnn::VkCompute across tiles
// (via reset()) beat reconstructing one per tile?
//
// Mode A (baseline): the production path. Calls Engine::process(), which
// internally manages its own ncnn::VkCompute (reusing it across tiles in the
// float stream path). This is what GpuConcurrencyTest measures.
//
// Mode B (reuse): a hand-written inference loop in the test that constructs ONE
// VkCompute per worker thread and reuses it across tiles via cmd.reset(). The
// Extractor is still recreated per tile (unavoidable — ncnn returns it by value
// and it holds per-forward state). Blob/staging allocators are acquired once per
// thread and reused. This compares the standalone cmd.reset() loop against
// production Engine::process() under matching engine options.
//
// Correctness gate (run before any timing): runs Mode A and Mode B on the SAME
// synthetic tile, compares the output buffers element-by-element. If they differ
// by more than float epsilon, reuse is unsafe and we refuse to report a speed
// number. The reuse loop replicates process_vulkan_with_gpu_layout's record
// sequence verbatim (record_clone in → preproc → extractor → postproc →
// record_clone out → submit_and_wait); only the VkCompute container is reused.
#include "perf/test.hpp"
#include "perf/probes.hpp"
#include "perf/reporter.hpp"
#include "perf/tests/gpu_harness.hpp"
#include "perf/workload.hpp"

#include "core/engine.hpp"
#include "core/gpu_precision.hpp"
#include "core/groupnorm_layer.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/spirv_pack.hpp"
#include "core/vulkan_shaders.hpp"
#include "utils/benchmark.hpp"  // Timer
#include "utils/logger.hpp"

#include <command.h>
#include <gpu.h>
#include <mat.h>
#include <net.h>
#include <option.h>
#include <pipeline.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace upix::perf {

namespace {

// RAII wrapper for the two ncnn VkAllocators a worker thread acquires. Mirrors
// VkAllocGuard in ncnn_engine.cpp: acquire on construct, reclaim on destruct.
struct VkAllocScope {
    ncnn::VulkanDevice* vkdev = nullptr;
    ncnn::VkAllocator* blob = nullptr;
    ncnn::VkAllocator* staging = nullptr;

    explicit VkAllocScope(ncnn::VulkanDevice* d) : vkdev(d) {
        if (vkdev) {
            blob = vkdev->acquire_blob_allocator();
            staging = vkdev->acquire_staging_allocator();
        }
    }
    ~VkAllocScope() {
        if (vkdev) {
            if (blob) vkdev->reclaim_blob_allocator(blob);
            if (staging) vkdev->reclaim_staging_allocator(staging);
        }
    }
    VkAllocScope(const VkAllocScope&) = delete;
    auto operator=(const VkAllocScope&) -> VkAllocScope& = delete;
};

bool reuse_phase_timing_enabled() noexcept {
    static const bool enabled = []() {
        const char* raw = std::getenv("UPIX_GPU_FLOAT_PHASE_TIMING");
        return raw != nullptr && raw[0] == '1' && raw[1] == '\0';
    }();
    return enabled;
}

struct ReusePhaseTiming {
    uint64_t tiles = 0;
    uint64_t staging_ns = 0;
    uint64_t record_ns = 0;
    uint64_t fence_wait_ns = 0;
    uint64_t output_copy_ns = 0;
    uint64_t reset_ns = 0;

    void reset() noexcept {
        tiles = 0;
        staging_ns = 0;
        record_ns = 0;
        fence_wait_ns = 0;
        output_copy_ns = 0;
        reset_ns = 0;
    }
};

// Per-thread ncnn state for Mode B. Owns the net (one per worker, like the
// production concurrency path), the two pre/post pipelines, the reused
// VkCompute, the allocators, and warm per-context staging/device VkMats.
// Reusable VkMats are declared AFTER alloc so they are destroyed before
// ~VkAllocScope() reclaims the allocators.
struct ReuseContext {
    std::unique_ptr<ncnn::Net> net;
    ncnn::VulkanDevice* vkdev = nullptr;
    std::unique_ptr<ncnn::Pipeline> preproc;   // HWC -> CHW
    std::unique_ptr<ncnn::Pipeline> postproc;  // CHW -> HWC
    std::unique_ptr<VkAllocScope> alloc;
    std::unique_ptr<ncnn::VkCompute> cmd;  // reused across tiles via reset()
    ncnn::VkMat reusable_in_staging;
    ncnn::VkMat reusable_in_hwc;
    ncnn::VkMat reusable_in_chw;
    ncnn::VkMat reusable_out_hwc;
    ncnn::VkMat reusable_out_staging;
    ncnn::Option opt;
    int input_idx = -1;
    int output_idx = -1;
    ReusePhaseTiming phase_timing;
};

// Build a self-contained ncnn::Net on the same Vulkan device the engine would
// pick, load the same model, and compile the HWC<->CHW pipelines. Returns
// nullptr on any failure (caller skips Mode B and reports Mode A only).
auto build_reuse_context(const TestConfig& cfg) -> std::unique_ptr<ReuseContext> {
    auto ctx = std::make_unique<ReuseContext>();

    ncnn::create_gpu_instance();
    int gpu_count = ncnn::get_gpu_count();
    if (gpu_count <= 0) {
        LOG_ERROR("Perf", "gpu-reuse: no Vulkan devices");
        return nullptr;
    }
    // Pick the same discrete-preferred device the engine would. Mirrors the
    // scoring in ncnn_engine.cpp init_vulkan_device().
    int best = -1;
    int best_score = std::numeric_limits<int>::min();
    for (int i = 0; i < gpu_count; ++i) {
        const auto& info = ncnn::get_gpu_info(i);
        int score = 0;
        if (info.type() == 0) score += 10000;
        else if (info.type() == 1) score += 1000;
        else score += 100;
        score += static_cast<int>(info.compute_queue_count()) * 10;
        if (info.support_fp16_arithmetic()) score += 100;
        if (info.support_fp16_storage()) score += 50;
        if (info.support_fp16_packed()) score += 50;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best < 0) return nullptr;
    ctx->vkdev = ncnn::get_gpu_device(best);
    if (ctx->vkdev == nullptr) return nullptr;

    ctx->net = std::make_unique<ncnn::Net>();
    detail::register_groupnorm_override(*ctx->net);
    ctx->net->set_vulkan_device(ctx->vkdev);
    auto& opt = ctx->net->opt;
    opt.use_vulkan_compute = true;
    spirv_pack::register_ncnn_lookup();
    static const bool force_fp16_arithmetic = []() {
        const char* v = std::getenv("UPIX_GPU_ENABLE_FP16_ARITH");
        return v != nullptr && std::string(v) == "1";
    }();
    static const bool disable_gpu_coopmat = []() {
        const char* v = std::getenv("UPIX_GPU_DISABLE_COOPMAT");
        return v != nullptr && std::string(v) == "1";
    }();
    const auto caps = gpu_feature_caps(ctx->vkdev->info);
    const auto profile = select_profile(caps, force_fp16_arithmetic, disable_gpu_coopmat);
    if (!profile) {
        LOG_ERROR("Perf", "gpu-reuse: GPU lacks frozen SPIR-V pack features");
        return nullptr;
    }
    apply_profile(opt, *profile, caps.subgroup_ops, caps.discrete, caps.fp16_uniform);
    const char* omp_bt_env = std::getenv("UPIX_OPENMP_BLOCKTIME");
    opt.openmp_blocktime = 0;
    if (omp_bt_env != nullptr) {
        char* end = nullptr;
        long val = std::strtol(omp_bt_env, &end, 10);
        if (end != omp_bt_env && *end == '\0' && val >= 0) {
            opt.openmp_blocktime = static_cast<int>(val);
        }
    }
    opt.num_threads = 1;

    if (ctx->net->load_param(cfg.model_param.c_str()) != 0) {
        LOG_ERROR("Perf", "gpu-reuse: load_param failed");
        return nullptr;
    }
    if (ctx->net->load_model(cfg.model_bin.c_str()) != 0) {
        LOG_ERROR("Perf", "gpu-reuse: load_model failed");
        return nullptr;
    }

    if (!ctx->net->input_indexes().empty()) ctx->input_idx = ctx->net->input_indexes()[0];
    if (!ctx->net->output_indexes().empty()) ctx->output_idx = ctx->net->output_indexes()[0];

    // Compile + create the two layout pipelines (same shaders as the engine).
    std::vector<uint32_t> spirv_hwc_to_chw;
    std::vector<uint32_t> spirv_chw_to_hwc;
    if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcToChw, detail::kHwcToChwComp,
                                           ctx->net->opt, spirv_hwc_to_chw) ||
        !spirv_pack::load_or_compile_custom(detail::CustomShader::ChwToHwc, detail::kChwToHwcComp,
                                           ctx->net->opt, spirv_chw_to_hwc)) {
        LOG_ERROR("Perf", "gpu-reuse: spirv compile failed");
        return nullptr;
    }
    ctx->preproc = std::make_unique<ncnn::Pipeline>(ctx->vkdev);
    ctx->preproc->set_optimal_local_size_xyz(256, 1, 1);
    if (ctx->preproc->create(spirv_hwc_to_chw.data(), spirv_hwc_to_chw.size() * 4, {}) != 0) {
        LOG_ERROR("Perf", "gpu-reuse: preproc pipeline create failed");
        return nullptr;
    }
    ctx->postproc = std::make_unique<ncnn::Pipeline>(ctx->vkdev);
    ctx->postproc->set_optimal_local_size_xyz(256, 1, 1);
    if (ctx->postproc->create(spirv_chw_to_hwc.data(), spirv_chw_to_hwc.size() * 4, {}) != 0) {
        LOG_ERROR("Perf", "gpu-reuse: postproc pipeline create failed");
        return nullptr;
    }

    // Snapshot the option the way the engine does (allocators filled in per
    // tile, but the fp16/int8 flags are fixed once the net is loaded).
    ctx->opt = ctx->net->opt;

    ctx->alloc = std::make_unique<VkAllocScope>(ctx->vkdev);
    ctx->cmd = std::make_unique<ncnn::VkCompute>(ctx->vkdev);
    return ctx;
}

// One Mode B forward on a tile, recording into ctx->cmd and reusing warm
// staging and device buffers with decoupled device-to-staging output readback.
// Returns 0 on success, non-zero ncnn error code on failure.
auto reuse_forward(ReuseContext& ctx, const float* input, float* output,
                   int width, int height, int channels, int scale) -> int {
    ncnn::VkAllocator* blob_vkallocator = ctx.alloc->blob;
    ncnn::VkAllocator* staging_vkallocator = ctx.alloc->staging;

    ncnn::Option opt = ctx.opt;
    opt.blob_vkallocator = blob_vkallocator;
    opt.workspace_vkallocator = blob_vkallocator;
    opt.staging_vkallocator = staging_vkallocator;

    const int out_width = width * scale;
    const int out_height = height * scale;
    const size_t in_total =
        static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
    const size_t out_total =
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
        static_cast<size_t>(channels);

    ncnn::VkCompute& cmd = *ctx.cmd;
    auto reset_on_error = [&]() {
        ctx.reusable_in_staging = ncnn::VkMat();
        ctx.reusable_in_hwc = ncnn::VkMat();
        ctx.reusable_in_chw = ncnn::VkMat();
        ctx.reusable_out_hwc = ncnn::VkMat();
        ctx.reusable_out_staging = ncnn::VkMat();
        cmd.reset();
    };

    const bool phase_timing = reuse_phase_timing_enabled();
    const auto stage_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    std::vector<ncnn::VkMat> float_upload_staging;
    if (!detail::stage_raw_input(cmd, staging_vkallocator,
                                 input, in_total * sizeof(float), 4u,
                                 opt, ctx.reusable_in_hwc, float_upload_staging,
                                 &ctx.reusable_in_staging)) {
        reset_on_error();
        return -1;
    }

    const auto record_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
    const bool reuse_in_chw = !ctx.reusable_in_chw.empty() && ctx.reusable_in_chw.data != nullptr &&
                              ctx.reusable_in_chw.dims == 3 && ctx.reusable_in_chw.w == width &&
                              ctx.reusable_in_chw.h == height && ctx.reusable_in_chw.c == channels &&
                              ctx.reusable_in_chw.elemsize == in_elemsize && ctx.reusable_in_chw.elempack == 1 &&
                              ctx.reusable_in_chw.allocator == blob_vkallocator &&
                              (ctx.reusable_in_chw.refcount == nullptr || *ctx.reusable_in_chw.refcount == 1);
    if (!reuse_in_chw) {
        ctx.reusable_in_chw = ncnn::VkMat();
        ctx.reusable_in_chw.create(width, height, channels, in_elemsize, 1, blob_vkallocator);
    }
    if (ctx.reusable_in_chw.empty() || ctx.reusable_in_chw.data == nullptr) {
        reset_on_error();
        return -1;
    }

    detail::record_hwc_to_chw(cmd, ctx.preproc.get(),
                              ctx.reusable_in_hwc, ctx.reusable_in_chw, width, height, channels);

    ncnn::Extractor ex = ctx.net->create_extractor();
    ex.set_light_mode(true);
    ex.set_blob_vkallocator(blob_vkallocator);
    ex.set_workspace_vkallocator(blob_vkallocator);
    ex.set_staging_vkallocator(staging_vkallocator);

    int ret = 0;
    if (ctx.input_idx >= 0) {
        ret = ex.input(ctx.input_idx, ctx.reusable_in_chw);
    } else {
        ret = ex.input("data", ctx.reusable_in_chw);
    }
    if (ret != 0) {
        reset_on_error();
        return ret;
    }

    ncnn::VkMat out_gpu;
    if (ctx.output_idx >= 0) {
        ret = ex.extract(ctx.output_idx, out_gpu, cmd);
    } else {
        ret = ex.extract("output", out_gpu, cmd);
        if (ret != 0) ret = ex.extract("out", out_gpu, cmd);
    }
    if (ret != 0) {
        reset_on_error();
        return ret;
    }

    std::vector<ncnn::VkMat> device_keepalive;
    if (out_gpu.elempack != 1) {
        ncnn::VkMat out_unpacked;
        ctx.vkdev->convert_packing(out_gpu, out_unpacked, 1, cmd, opt);
        if (out_unpacked.data == nullptr) {
            reset_on_error();
            return -1;
        }
        device_keepalive.push_back(std::move(out_gpu));
        out_gpu = std::move(out_unpacked);
    }

    const bool reuse_out_hwc = !ctx.reusable_out_hwc.empty() && ctx.reusable_out_hwc.data != nullptr &&
                               ctx.reusable_out_hwc.dims == 1 &&
                               ctx.reusable_out_hwc.w == static_cast<int>(out_total) &&
                               ctx.reusable_out_hwc.elemsize == 4u && ctx.reusable_out_hwc.elempack == 1 &&
                               ctx.reusable_out_hwc.allocator == blob_vkallocator &&
                               (ctx.reusable_out_hwc.refcount == nullptr || *ctx.reusable_out_hwc.refcount == 1);
    if (!reuse_out_hwc) {
        ctx.reusable_out_hwc = ncnn::VkMat();
        ctx.reusable_out_hwc.create(static_cast<int>(out_total), 4u, 1, blob_vkallocator);
    }
    if (ctx.reusable_out_hwc.empty() || ctx.reusable_out_hwc.data == nullptr) {
        reset_on_error();
        return -1;
    }

    detail::record_chw_to_hwc(cmd, ctx.postproc.get(),
                              out_gpu, ctx.reusable_out_hwc, out_width, out_height, channels);

    const bool reuse_out_staging =
        !ctx.reusable_out_staging.empty() && ctx.reusable_out_staging.data != nullptr &&
        ctx.reusable_out_staging.mapped_ptr() != nullptr && ctx.reusable_out_staging.dims == 1 &&
        ctx.reusable_out_staging.w == static_cast<int>(out_total) && ctx.reusable_out_staging.elemsize == 4u &&
        ctx.reusable_out_staging.elempack == 1 && ctx.reusable_out_staging.allocator == staging_vkallocator &&
        (ctx.reusable_out_staging.refcount == nullptr || *ctx.reusable_out_staging.refcount == 1);
    if (!reuse_out_staging) {
        ctx.reusable_out_staging = ncnn::VkMat();
        ctx.reusable_out_staging.create(static_cast<int>(out_total), 4u, 1, staging_vkallocator);
    }
    if (ctx.reusable_out_staging.empty() || ctx.reusable_out_staging.data == nullptr ||
        ctx.reusable_out_staging.mapped_ptr() == nullptr) {
        reset_on_error();
        return -1;
    }

    ncnn::Option opt_staging = opt;
    opt_staging.blob_vkallocator = staging_vkallocator;
    cmd.record_clone(ctx.reusable_out_hwc, ctx.reusable_out_staging, opt_staging);
    if (ctx.reusable_out_staging.empty() || ctx.reusable_out_staging.data == nullptr ||
        ctx.reusable_out_staging.mapped_ptr() == nullptr) {
        reset_on_error();
        return -1;
    }

    const auto fence_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ret = cmd.submit_and_wait();
    const auto copy_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (ret == 0) {
        ctx.reusable_out_staging.allocator->invalidate(ctx.reusable_out_staging.data);
        std::memcpy(output, ctx.reusable_out_staging.mapped_ptr(), out_total * sizeof(float));
        ctx.reusable_out_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
        ctx.reusable_out_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
    }
    const auto reset_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    device_keepalive.clear();
    out_gpu = ncnn::VkMat();
    if (ret != 0) {
        reset_on_error();
        return ret;
    }
    // reset() the command buffer for the next tile instead of destruct/reconstruct.
    cmd.reset();
    if (phase_timing) {
        const auto reset_end = std::chrono::steady_clock::now();
        ctx.phase_timing.tiles += 1;
        ctx.phase_timing.staging_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(record_start - stage_start).count());
        ctx.phase_timing.record_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(fence_start - record_start).count());
        ctx.phase_timing.fence_wait_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(copy_start - fence_start).count());
        ctx.phase_timing.output_copy_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(reset_start - copy_start).count());
        ctx.phase_timing.reset_ns +=
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(reset_end - reset_start).count());
    }
    return ret;
}

// Mode B worker: reuses one VkCompute (ctx->cmd) across all tiles, calling
// cmd.reset() between iterations. Everything else (Net, pipelines, allocators)
// is also per-thread and reused.
auto mode_b_worker(std::stop_token stop, ReuseContext& ctx, const TestConfig& cfg,
                   Workload& wl, WorkerStats& stats) -> void {
    auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
    TimerProbe tile_timer;
    tile_timer.start();
    while (!stop.stop_requested()) {
        tile_timer.tic();
        int ret = reuse_forward(ctx, tp.input.get(), tp.output.get(),
                                cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        double ms = tile_timer.toc();
        if (ret != 0) {
            LOG_ERROR("Perf", "gpu-reuse mode B forward failed (ncnn err " +
                               std::to_string(ret) + ")");
            stats.failed = true;
            return;
        }
        stats.tile_ms.push_back(ms);
        ++stats.iterations;
    }
}

// Aggregate stats for one phase (one mode). Returns tiles/sec and fills out
// latency percentiles. Shape mirrors summarize_concurrent but single-mode.
struct PhaseSummary {
    double tiles_per_s = 0.0;
    double ms_avg = 0.0;
    double ms_p50 = 0.0;
    double ms_p99 = 0.0;
    double gpu_util_avg = 0.0;
    double gpu_util_p50 = 0.0;
    double gpu_util_peak = 0.0;
    int total_iterations = 0;
    double wall_ms = 0.0;
};

auto summarize_phase(const std::vector<WorkerStats>& workers,
                     const std::vector<Sample>& samples,
                     double wall_ms, int concurrency, Reporter& rep,
                     std::string_view mode_tag) -> PhaseSummary {
    PhaseSummary s;
    s.wall_ms = wall_ms;
    for (const auto& w : workers) s.total_iterations += w.iterations;
    if (wall_ms > 0.0) s.tiles_per_s = s.total_iterations / (wall_ms / 1000.0);

    std::vector<double> all_ms;
    all_ms.reserve(static_cast<size_t>(s.total_iterations));
    for (const auto& w : workers) {
        for (double m : w.tile_ms) all_ms.push_back(m);
    }
    if (!all_ms.empty()) {
        double sum = 0.0;
        for (double m : all_ms) sum += m;
        s.ms_avg = sum / static_cast<double>(all_ms.size());
        s.ms_p50 = percentile(all_ms, 50.0);
        s.ms_p99 = percentile(all_ms, 99.0);
    }

    const NvmlSummary nvml_stats = summarize_nvml(samples);
    s.gpu_util_avg = nvml_stats.gpu_util_avg;
    s.gpu_util_p50 = nvml_stats.gpu_util_p50;
    s.gpu_util_peak = nvml_stats.gpu_util_peak;

    std::string per_thread;
    for (size_t i = 0; i < workers.size(); ++i) {
        if (i) per_thread += ',';
        double t_avg = 0.0;
        if (!workers[i].tile_ms.empty()) {
            double ss = 0.0;
            for (double m : workers[i].tile_ms) ss += m;
            t_avg = ss / static_cast<double>(workers[i].tile_ms.size());
        }
        char tb[64];
        int tn = std::snprintf(tb, sizeof(tb),
                               "{\"iters\":%d,\"ms_avg\":%.3f}",
                               workers[i].iterations, t_avg);
        if (tn > 0) {
            per_thread.append(tb, std::min(static_cast<size_t>(tn), sizeof(tb) - 1));
        }
    }

    char buf[640];
    int n = std::snprintf(buf, sizeof(buf),
        "\"device\":\"gpu\",\"mode\":\"%s\",\"concurrency\":%d,\"iterations\":%d,"
        "\"tiles_per_s\":%.4f,\"ms_avg\":%.3f,\"ms_p50\":%.3f,\"ms_p99\":%.3f,"
        "\"gpu_util_avg\":%.2f,\"gpu_util_p50\":%.2f,\"gpu_util_peak\":%.2f,"
        "\"wall_ms\":%.1f,\"per_thread\":[%s]",
        mode_tag.data(), concurrency, s.total_iterations, s.tiles_per_s,
        s.ms_avg, s.ms_p50, s.ms_p99,
        s.gpu_util_avg, s.gpu_util_p50, s.gpu_util_peak,
        wall_ms, per_thread.c_str());
    if (n > 0) {
        rep.emit_summary(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof(buf) - 1)));
    }
    return s;
}

// Run one phase (Mode A or B) for cfg.duration_s after cfg.warmup_s warmup.
// concurrency workers; each worker gets its own engine (Mode A) or its own
// ReuseContext (Mode B). Returns the phase summary.
template <typename WorkerFn>
auto run_phase(const TestConfig& cfg, int concurrency, Reporter& rep,
               NvmlProbe& nvml, bool has_nvml, WorkerFn&& worker_fn,
               std::string_view mode_tag) -> PhaseSummary {
    std::vector<WorkerStats> workers(static_cast<size_t>(concurrency));
    std::vector<Sample> samples;

    NvmlSampler sampler(nvml, samples, cfg.sample_ms, has_nvml);

    std::vector<std::jthread> threads;
    threads.reserve(static_cast<size_t>(concurrency));
    for (int i = 0; i < concurrency; ++i) {
        threads.emplace_back(worker_fn, i, std::ref(workers[static_cast<size_t>(i)]));
    }

    Timer phase_timer;
    std::this_thread::sleep_for(std::chrono::duration<double>(cfg.duration_s));
    for (auto& t : threads) t.request_stop();
    for (auto& t : threads) t.join();
    double wall_ms = phase_timer.elapsed_ms();

    sampler.stop();

    int global_i = 0;
    for (const auto& w : workers) {
        for (double ms : w.tile_ms) rep.emit_tile(global_i++, ms);
    }
    (void)global_i;
    for (const auto& sm : samples) rep.emit_sample(sm, "gpu");

    return summarize_phase(workers, samples, wall_ms, concurrency, rep, mode_tag);
}

// Compare two output buffers element-by-element. Returns max abs diff and mean
// abs diff. Used by the correctness gate.
struct DiffResult {
    double max_abs = 0.0;
    double mean_abs = 0.0;
    size_t count = 0;
};

auto compare_buffers(const float* a, const float* b, size_t n) -> DiffResult {
    DiffResult d;
    d.count = n;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double diff = std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
        if (diff > d.max_abs) d.max_abs = diff;
        sum += diff;
    }
    d.mean_abs = n > 0 ? sum / static_cast<double>(n) : 0.0;
    return d;
}

} // namespace

auto GpuReuseTest::run(const TestConfig& cfg, Reporter& rep) -> int {
    const int concurrency = std::max(1, cfg.concurrency);

    Workload wl;
    NvmlProbe nvml;
    bool has_nvml = nvml.start();
    if (!has_nvml) {
        LOG_WARNING("Perf", "NVML unavailable; GPU metrics absent, timing-only mode.");
    }

    // ---- Build N engines for Mode A (identical to GpuConcurrencyTest). ----
    auto init = init_vulkan_engines(concurrency, cfg);
    if (init.exit_code != 0) {
        nvml.stop();
        return init.exit_code;
    }
    auto& engines = init.engines;
    for (auto& engine : engines) {
        engine->set_scale_factor(cfg.scale);
    }

    // ---- Build N ReuseContexts for Mode B (own ncnn::Net per thread). ----
    std::vector<std::unique_ptr<ReuseContext>> contexts;
    contexts.reserve(static_cast<size_t>(concurrency));
    for (int i = 0; i < concurrency; ++i) {
        auto ctx = build_reuse_context(cfg);
        if (!ctx) {
            LOG_ERROR("Perf", "gpu-reuse: failed to build reuse context " +
                              std::to_string(i));
            nvml.stop();
            return 4;
        }
        contexts.push_back(std::move(ctx));
    }

    Engine& e0 = *engines.front();
    const std::string gpu_name = resolve_gpu_name(nvml, has_nvml, e0);
    auto mem = e0.get_memory_info();

    char meta[512];
    int n = std::snprintf(meta, sizeof(meta),
        "\"test\":\"gpu-reuse\",\"model\":\"%s\",\"scale\":%d,"
        "\"tile_w\":%d,\"tile_h\":%d,\"channels\":%d,\"concurrency\":%d,"
        "\"duration_s\":%.1f,\"warmup_s\":%.1f,\"device\":\"%s\",\"vram_mb\":%zu,\"nvml\":%s",
        cfg.model_name.c_str(), cfg.scale,
        cfg.tile_width, cfg.tile_height, cfg.channels, concurrency,
        cfg.duration_s, cfg.warmup_s, gpu_name.c_str(), mem.first,
        has_nvml ? "true" : "false");
    if (n > 0) {
        rep.emit_meta(std::string_view(meta, std::min(static_cast<size_t>(n), sizeof(meta) - 1)));
    }

    std::print("\n═══ GPU VkCompute Reuse A/B Test ═══\n");
    std::print("model: {} ({}x), tile {}x{}x{}, concurrency {}\n",
               cfg.model_name, cfg.scale, cfg.tile_width, cfg.tile_height, cfg.channels,
               concurrency);
    std::print("warmup {:.1f}s, duration {:.1f}s per phase\n", cfg.warmup_s, cfg.duration_s);
    std::print("GPU: {}, VRAM {:.0f} MB, NVML {}\n",
               gpu_name, static_cast<double>(mem.first), has_nvml ? "active" : "absent");

    // ================ CORRECTNESS GATE (run before any timing) ================
    // Same synthetic tile through Mode A (engine.process) and Mode B (reuse loop).
    // If they disagree beyond fp16 tolerance, reuse is unsafe — abort.
    std::print("\n── correctness gate ──\n");
    {
        auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        const size_t out_w = static_cast<size_t>(cfg.tile_width) * static_cast<size_t>(cfg.scale);
        const size_t out_h = static_cast<size_t>(cfg.tile_height) * static_cast<size_t>(cfg.scale);
        const size_t out_elems = out_w * out_h * static_cast<size_t>(cfg.channels);
        std::vector<float> out_a(tp.output.get(), tp.output.get() + out_elems);
        std::vector<float> out_b(out_elems);
        // zero both so any uninitialized tail is visible
        std::fill(out_a.begin(), out_a.end(), 0.0f);
        std::fill(out_b.begin(), out_b.end(), 0.0f);

        std::atomic<bool> cancel{false};
        auto res_a = engines[0]->process(tp.input.get(), out_a.data(),
                                         cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
        if (!res_a) {
            LOG_ERROR("Perf", "correctness: Mode A process failed: {}", res_a.error().message);
            nvml.stop();
            return 5;
        }
        int ret_b = reuse_forward(*contexts[0], tp.input.get(), out_b.data(),
                                  cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        if (ret_b != 0) {
            LOG_ERROR("Perf", "correctness: Mode B forward failed (ncnn err " +
                              std::to_string(ret_b) + ")");
            nvml.stop();
            return 5;
        }

        // A second Mode B pass to confirm reset() leaves the cmd reusable.
        std::vector<float> out_b2(out_elems, 0.0f);
        int ret_b2 = reuse_forward(*contexts[0], tp.input.get(), out_b2.data(),
                                   cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        if (ret_b2 != 0) {
            LOG_ERROR("Perf", "correctness: Mode B 2nd forward (after reset) failed: " +
                              std::to_string(ret_b2));
            nvml.stop();
            return 5;
        }

        size_t nelems = out_elems;
        DiffResult d_ab = compare_buffers(out_a.data(), out_b.data(), nelems);
        DiffResult d_bb = compare_buffers(out_b.data(), out_b2.data(), nelems);

        char cbuf[512];
        int cn = std::snprintf(cbuf, sizeof(cbuf),
            "\"event\":\"correctness\",\"mode_a_vs_b_max_abs\":%.3e,\"mode_a_vs_b_mean_abs\":%.3e,"
            "\"mode_b_b_max_abs\":%.3e,\"mode_b_b_mean_abs\":%.3e,\"elements\":%zu",
            d_ab.max_abs, d_ab.mean_abs, d_bb.max_abs, d_bb.mean_abs, nelems);
        if (cn > 0) {
            rep.emit_summary(std::string_view(cbuf, std::min(static_cast<size_t>(cn), sizeof(cbuf) - 1)));
        }

        std::print("  Mode A vs Mode B : max_abs {:.3e} | mean_abs {:.3e}  ({} elements)\n",
                   d_ab.max_abs, d_ab.mean_abs, nelems);
        std::print("  Mode B vs Mode B : max_abs {:.3e} | mean_abs {:.3e}  (reset() stability)\n",
                   d_bb.max_abs, d_bb.mean_abs);

        // Tolerance: fp16 storage + arithmetic is nondeterministic across runs
        // due to reduction order, but A-vs-B and B-vs-B should both be tiny.
        // Use 1e-3 absolute (outputs are ~[0,1]) — comfortably above fp16 noise,
        // well below any real divergence.
        constexpr double kTol = 1e-3;
        bool ab_ok = d_ab.max_abs <= kTol;
        bool bb_ok = d_bb.max_abs <= kTol;
        std::print("  tolerance        : {:.0e} (fp16 nondeterminism guard)\n", kTol);
        std::print("  A vs B           : {}\n", ab_ok ? "PASS" : "FAIL");
        std::print("  B vs B (reset)   : {}\n", bb_ok ? "PASS" : "FAIL");
        if (!ab_ok || !bb_ok) {
            LOG_ERROR("Perf", "gpu-reuse: CORRECTNESS GATE FAILED — reuse output differs "
                              "from baseline; refusing to report a speed number.");
            std::print("\n  >> CORRECTNESS GATE FAILED — reuse is unsafe. Aborting. <<\n");
            nvml.stop();
            return 6;
        }
        std::print("  >> correctness PASS — proceeding to timing. <<\n");
    }

    // ================ WARMUP (both modes, honoring cfg.warmup_s) ================
    {
        auto tp = wl.make_tile(cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
        std::atomic<bool> cancel{false};
        Timer warm_timer;
        while (cfg.warmup_s > 0 && warm_timer.elapsed_seconds() < cfg.warmup_s) {
            auto res_a = engines[0]->process(tp.input.get(), tp.output.get(),
                                             cfg.tile_width, cfg.tile_height, cfg.channels, cancel);
            if (!res_a) {
                LOG_WARNING("Perf", "gpu-reuse warmup A failed: {}", res_a.error().message);
                break;
            }
            int ret_b = reuse_forward(*contexts[0], tp.input.get(), tp.output.get(),
                                      cfg.tile_width, cfg.tile_height, cfg.channels, cfg.scale);
            if (ret_b != 0) {
                LOG_WARNING("Perf", "gpu-reuse warmup B failed (ncnn err " +
                                    std::to_string(ret_b) + ")");
                break;
            }
        }
    }

    // ================ PHASE A: baseline (production Engine::process) ================
    std::print("\n── phase A: baseline (production Engine::process) ──\n");
    PhaseSummary sa = run_phase(cfg, concurrency, rep, nvml, has_nvml,
        [&](std::stop_token stop, int idx, WorkerStats& st) {
            run_engine_worker(stop, *engines[static_cast<size_t>(idx)], cfg, wl, st,
                              "gpu-reuse mode A process failed");
        }, "A_baseline");
    std::print("  tiles/sec : {:.2f}\n", sa.tiles_per_s);
    std::print("  latency   : avg {:.3f} ms | p50 {:.3f} ms | p99 {:.3f} ms\n",
               sa.ms_avg, sa.ms_p50, sa.ms_p99);
    if (has_nvml) {
        std::print("  GPU util  : avg {:.1f}% | p50 {:.1f}% | peak {:.1f}%\n",
                   sa.gpu_util_avg, sa.gpu_util_p50, sa.gpu_util_peak);
    }

    // Release Mode A engines before Mode B so their GPU resources/allocators do
    // not remain resident alongside Mode B.
    engines.clear();

    // ================ PHASE B: reuse (one VkCompute per thread, reset() between) ================
    for (auto& ctx : contexts) {
        ctx->phase_timing.reset();
    }
    std::print("\n── phase B: VkCompute reuse (cmd.reset() per tile) ──\n");
    PhaseSummary sb = run_phase(cfg, concurrency, rep, nvml, has_nvml,
        [&](std::stop_token stop, int idx, WorkerStats& st) {
            mode_b_worker(stop, *contexts[static_cast<size_t>(idx)], cfg, wl, st);
        }, "B_reuse");
    std::print("  tiles/sec : {:.2f}\n", sb.tiles_per_s);
    std::print("  latency   : avg {:.3f} ms | p50 {:.3f} ms | p99 {:.3f} ms\n",
               sb.ms_avg, sb.ms_p50, sb.ms_p99);
    if (reuse_phase_timing_enabled()) {
        ReusePhaseTiming total;
        for (const auto& ctx : contexts) {
            total.tiles += ctx->phase_timing.tiles;
            total.staging_ns += ctx->phase_timing.staging_ns;
            total.record_ns += ctx->phase_timing.record_ns;
            total.fence_wait_ns += ctx->phase_timing.fence_wait_ns;
            total.output_copy_ns += ctx->phase_timing.output_copy_ns;
            total.reset_ns += ctx->phase_timing.reset_ns;
        }
        if (total.tiles > 0) {
            const double denom = static_cast<double>(total.tiles) * 1e6;
            std::print("  phases    : staging {:.3f} ms | record {:.3f} ms | fence {:.3f} ms | "
                       "copy {:.3f} ms | reset {:.3f} ms\n",
                       static_cast<double>(total.staging_ns) / denom,
                       static_cast<double>(total.record_ns) / denom,
                       static_cast<double>(total.fence_wait_ns) / denom,
                       static_cast<double>(total.output_copy_ns) / denom,
                       static_cast<double>(total.reset_ns) / denom);
        }
    }
    if (has_nvml) {
        std::print("  GPU util  : avg {:.1f}% | p50 {:.1f}% | peak {:.1f}%\n",
                   sb.gpu_util_avg, sb.gpu_util_p50, sb.gpu_util_peak);
    }

    // ================ VERDICT ================
    double dtps = sb.tiles_per_s - sa.tiles_per_s;
    double pct = sa.tiles_per_s > 0.0 ? (dtps / sa.tiles_per_s) * 100.0 : 0.0;
    double dlat = sa.ms_avg - sb.ms_avg;  // positive = reuse is faster
    double dlat_pct = sa.ms_avg > 0.0 ? (dlat / sa.ms_avg) * 100.0 : 0.0;

    // Overlap efficiency: at concurrency 2, ideal is 2x the single-thread rate.
    // We don't have a single-thread reference here, so report the speedup of B
    // over A as the reuse efficiency delta directly.
    std::print("\n── verdict (concurrency {}) ──\n", concurrency);
    std::print("  tiles/sec : A {:.2f} → B {:.2f}  ({:+.2f}%, {:+.2f} tiles/s)\n",
               sa.tiles_per_s, sb.tiles_per_s, pct, dtps);
    std::print("  avg latency: A {:.3f} ms → B {:.3f} ms  ({:+.2f}%)\n",
               sa.ms_avg, sb.ms_avg, dlat_pct);

    char vbuf[512];
    int vn = std::snprintf(vbuf, sizeof(vbuf),
        "\"event\":\"verdict\",\"a_tiles_per_s\":%.4f,\"b_tiles_per_s\":%.4f,"
        "\"delta_pct\":%.4f,\"a_ms_avg\":%.3f,\"b_ms_avg\":%.3f,\"lat_delta_pct\":%.4f",
        sa.tiles_per_s, sb.tiles_per_s, pct, sa.ms_avg, sb.ms_avg, dlat_pct);
    if (vn > 0) {
        rep.emit_summary(std::string_view(vbuf, std::min(static_cast<size_t>(vn), sizeof(vbuf) - 1)));
    }

    if (pct > 1.0) {
        std::print("  >> reuse HELPED: {:.1f}% faster than production Engine::process(). <<\n", pct);
    } else if (pct < -1.0) {
        std::print("  >> reuse HURT: {:.1f}% slower than production Engine::process(). <<\n", -pct);
    } else {
        std::print("  >> reuse NEUTRAL: within ±1% of production Engine::process(). <<\n");
    }

    nvml.stop();
    return 0;
}

} // namespace upix::perf
