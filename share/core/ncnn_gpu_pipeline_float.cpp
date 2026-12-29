// GPU float tile-processing pipeline (layout-order row-band ring + pooled async slots + CPU-crop fallback).
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "band_geometry.hpp"
#include "tta.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace upix {

#if NCNN_VULKAN
namespace detail {

struct FloatTileRuntimeState {
    // Command buffers are declared BEFORE watchdog_submitter so
    // ~WatchdogSubmitter() always joins its 2 worker threads before any
    // VkCompute is destroyed.
    std::unique_ptr<ncnn::VkCompute> init_cmd;
    std::array<std::unique_ptr<ncnn::VkCompute>, 2> chunk_cmds;
    WatchdogSubmitter watchdog_submitter;

    explicit FloatTileRuntimeState(const ncnn::VulkanDevice* vkdev)
        : watchdog_submitter(2, acquire_vulkan_device_submit_mutex(vkdev)) {}
};

void FloatTileRuntimeStateDeleter::operator()(FloatTileRuntimeState* ptr) const noexcept { delete ptr; }

} // namespace detail

void NCNNEngineImpl::teardown_float_tile_runtime_state() { float_tile_runtime_.reset(); }
#endif

auto NCNNEngineImpl::process_tiles_gpu(const float* input_data, float* output_data, int input_width, int input_height,
                                       int channels, const std::vector<TileRegion>& regions, const TileConfig& config,
                                       std::function<void(const ProcessingProgress&)> progress_callback,
                                       const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
#if NCNN_VULKAN
    if (!supports_gpu_tile_pipeline()) {
        return std::unexpected(EngineError{201, "GPU tile pipeline not available"});
    }
    if (channels <= 0 || input_width <= 0 || input_height <= 0) {
        return std::unexpected(EngineError{202, "Invalid input dimensions"});
    }
    if (cancel_flag) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

    const int out_width = input_width * scale_factor_;
    const int out_height = input_height * scale_factor_;
    const size_t out_total =
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) * static_cast<size_t>(channels);
    const size_t out_total_pixels = static_cast<size_t>(out_width) * static_cast<size_t>(out_height);
    if (out_total > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        out_total_pixels > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(EngineError{203, "Output image too large for Vulkan tile pipeline"});
    }

    const size_t in_total_full =
        static_cast<size_t>(input_width) * static_cast<size_t>(input_height) * static_cast<size_t>(channels);
    if (in_total_full > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
    }

    if (normalize_output_pipeline_ == nullptr) {
        return std::unexpected(EngineError{212, "Vulkan normalize pipeline not available"});
    }

    const bool use_gpu_crop = gpu_crop_pipeline_ready_;
    if (config.tta_mode && !use_gpu_crop) {
        return std::unexpected(EngineError{201, "GPU float TTA requires GPU crop pipeline"});
    }
    if (use_gpu_crop && preproc_hwc_crop_to_chw_ == nullptr) {
        return std::unexpected(EngineError{211, "GPU crop pipeline unavailable"});
    }

    if (regions.empty()) {
        std::fill_n(output_data, out_total, 0.0f);
        return {};
    }

    // Row-band merging (shared geometry with host and u8 queue pipelines):
    // output rows are grouped into bands and tiles are blended strictly in
    // layout order. Once a band's last intersecting region is blended, the band
    // is normalized and downloaded inline directly into output_data, then its
    // ring slot is recycled. Blend weights use absolute out_x/out_y coordinates
    // so accumulated results match full-frame float blending.
    const auto band_geo = band_geometry::compute(regions, scale_factor_, config, out_height);
    const int band_rows = band_geo.band_rows;
    const int band_count = band_geo.band_count;
    const std::vector<int>& band_last_region = band_geo.last_region;
    const size_t band_ring_slots = band_geo.ring_slots;

    struct BandSlot {
        int band = -1;                  // band currently held, -1 = flushed / free
        bool needs_clear = false;       // set after flush (or when not pre-cleared in init_cmd)
        uint8_t inflight_slot_mask = 0; // 2-bit bitmask of chunk slots (bit 0 / bit 1) touching this slot
        ncnn::VkMat acc;
        ncnn::VkMat weight;
    };
    std::vector<BandSlot> band_slots(band_ring_slots);
    int next_band_to_flush = 0;

    const int max_band_rows = std::min(band_rows, out_height);
    const int band_acc_elems = max_band_rows * out_width * channels;
    const int band_weight_elems = max_band_rows * out_width;

    // OOM preflight: bounded band ring + float input upload + per-tile working set.
    const size_t accumulator_bytes =
        band_ring_slots * (static_cast<size_t>(band_acc_elems) + static_cast<size_t>(band_weight_elems)) * 4u;
    if (auto oom = detail::check_gpu_memory_budget(
            *this,
            accumulator_bytes + (use_gpu_crop ? (in_total_full * sizeof(float)) : size_t{0}) +
                detail::tile_working_set_bytes(config, channels, model_prepadding_),
            "float tile pipeline")) {
        return std::unexpected(*oom);
    }

    const size_t staging_pass_bytes =
        ((use_gpu_crop ? in_total_full : size_t{0}) + static_cast<size_t>(band_acc_elems)) * sizeof(float);

    detail::VkPipelineContext vk_ctx{vkdev_, net_->opt, staging_pass_bytes};
    std::array<std::optional<detail::VkPipelineContext>, 2> slot_vk_ctx;
    if (use_gpu_crop) {
        slot_vk_ctx[0].emplace(vkdev_, net_->opt, staging_pass_bytes);
        slot_vk_ctx[1].emplace(vkdev_, net_->opt, staging_pass_bytes);
    }

    struct StagingErrorGuard {
        detail::VkAllocGuard& guard;
        detail::VkAllocGuard* slot0_guard;
        detail::VkAllocGuard* slot1_guard;
        std::unique_ptr<detail::FloatTileRuntimeState, detail::FloatTileRuntimeStateDeleter>& runtime;
        bool committed = false;
        ~StagingErrorGuard() {
            if (!committed) {
                guard.force_clear_staging = true;
                if (slot0_guard != nullptr) {
                    slot0_guard->force_clear_staging = true;
                }
                if (slot1_guard != nullptr) {
                    slot1_guard->force_clear_staging = true;
                }
                // Discard any partially recorded / unsubmitted command buffers
                // on abnormal exit (PendingSlotsGuard has already drained all
                // in-flight submits or leaked the runtime on watchdog stall).
                if (runtime) {
                    runtime->init_cmd.reset();
                    runtime->chunk_cmds[0].reset();
                    runtime->chunk_cmds[1].reset();
                }
            }
        }
    } staging_error_guard{
        vk_ctx.alloc_guard,
        slot_vk_ctx[0].has_value() ? &slot_vk_ctx[0]->alloc_guard : nullptr,
        slot_vk_ctx[1].has_value() ? &slot_vk_ctx[1]->alloc_guard : nullptr,
        float_tile_runtime_,
    };

    ncnn::VkAllocator* blob_vkallocator = vk_ctx.blob;
    ncnn::VkAllocator* staging_vkallocator = vk_ctx.staging;
    ncnn::Option& opt = vk_ctx.opt;

    if (!float_tile_runtime_) {
        float_tile_runtime_.reset(new detail::FloatTileRuntimeState(vkdev_));
    }
    detail::FloatTileRuntimeState* runtime = float_tile_runtime_.get();

    for (auto& slot : band_slots) {
        slot.acc.create(band_acc_elems, 4u, blob_vkallocator);
        slot.weight.create(band_weight_elems, 4u, blob_vkallocator);
        if (auto oom = detail::check_vkmat_allocated(slot.acc, "float tile band output accumulator")) {
            return std::unexpected(*oom);
        }
        if (auto oom = detail::check_vkmat_allocated(slot.weight, "float tile band weight map")) {
            return std::unexpected(*oom);
        }
        slot.needs_clear = !use_gpu_crop;
    }

    struct ChunkSlot {
        std::vector<ncnn::VkMat> keepalive;
        std::vector<ncnn::VkMat> in_chw_pool;
        std::vector<ncnn::VkMat> in_chw_used;
        size_t region_begin = 0;
        size_t region_end = 0;
        bool all_tiles_scheduled = false;
        bool pending = false;
        std::future<int> pending_future;
    };

    ncnn::VkMat in_gpu_full;
    std::vector<ncnn::VkMat> float_upload_staging;
    bool init_pending = false;
    std::future<int> init_future;
    ChunkSlot chunk_slots[2];

    auto leak_float_resources = [&](std::unique_ptr<ncnn::VkCompute> hung_cmd, std::vector<ncnn::VkMat> extra_mats) {
        struct StalledFloatContext {
            std::unique_ptr<detail::FloatTileRuntimeState, detail::FloatTileRuntimeStateDeleter> runtime;
            std::vector<std::unique_ptr<ncnn::VkCompute>> cmds;
            std::vector<ncnn::VkMat> mats;
        };
        auto* leaked = new StalledFloatContext();
        if (hung_cmd) {
            leaked->cmds.push_back(std::move(hung_cmd));
        }
        leaked->mats = std::move(extra_mats);
        init_pending = false;
        for (auto& m : float_upload_staging) {
            leaked->mats.push_back(std::move(m));
        }
        float_upload_staging.clear();
        leaked->mats.push_back(std::move(in_gpu_full));
        for (auto& cs : chunk_slots) {
            cs.pending = false;
            for (auto& m : cs.keepalive)
                leaked->mats.push_back(std::move(m));
            for (auto& m : cs.in_chw_pool)
                leaked->mats.push_back(std::move(m));
            for (auto& m : cs.in_chw_used)
                leaked->mats.push_back(std::move(m));
            cs.keepalive.clear();
            cs.in_chw_pool.clear();
            cs.in_chw_used.clear();
        }
        for (auto& slot : band_slots) {
            leaked->mats.push_back(std::move(slot.acc));
            leaked->mats.push_back(std::move(slot.weight));
        }
        if (float_tile_runtime_) {
            leaked->runtime = std::move(float_tile_runtime_);
        }
        runtime = nullptr;
        vk_ctx.disarm();
        if (slot_vk_ctx[0].has_value()) {
            slot_vk_ctx[0]->disarm();
        }
        if (slot_vk_ctx[1].has_value()) {
            slot_vk_ctx[1]->disarm();
        }
    };

    size_t last_submitted_slot = 1;
    auto drain_pending_slots = [&]() -> std::optional<EngineError> {
        if (runtime == nullptr) {
            return std::nullopt;
        }
        if (init_pending) {
            auto wait_res = runtime->watchdog_submitter.wait_inflight(init_future);
            if (!wait_res.has_value()) {
                leak_float_resources({}, {});
                return wait_res.error();
            }
            init_pending = false;
            float_upload_staging.clear();
            if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
                runtime->init_cmd.reset();
            }
        }
        // Drain older submitted slot first so watchdog timeout applies per-slot.
        for (size_t offset = 1; offset <= 2; ++offset) {
            ChunkSlot& slot = chunk_slots[(last_submitted_slot + offset) & 1];
            if (!slot.pending) {
                continue;
            }
            auto wait_res = runtime->watchdog_submitter.wait_inflight(slot.pending_future);
            if (!wait_res.has_value()) {
                leak_float_resources({}, {});
                return wait_res.error();
            }
            slot.pending = false;
        }
        return std::nullopt;
    };

    // Declared AFTER band_slots, in_gpu_full, float_upload_staging, and
    // chunk_slots so any unwinding exit drains every pending GPU submit via
    // bounded wait_inflight() (+ leak on timeout) before any VkMat or allocator
    // is destroyed.
    struct PendingSlotsGuard {
        decltype(drain_pending_slots)& drain;
        ~PendingSlotsGuard() { (void)drain(); }
    } pending_slots_guard{drain_pending_slots};

    auto fail_with_drain = [&](EngineError err) -> std::expected<void, EngineError> {
        auto stall = drain_pending_slots();
        if (stall) {
            return std::unexpected(*stall);
        }
        return std::unexpected(std::move(err));
    };

    ProcessingProgress progress;
    progress.total_tiles = static_cast<int>(regions.size());
    progress.completed_tiles = 0;

    const detail::NetIoIndexes net_io = detail::resolve_net_io_indexes(*net_);
    const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;

    auto blend_tile_into_bands = [&](ncnn::VkCompute& cmd, const TileRegion& region, const ncnn::VkMat& src_gpu,
                                     detail::BlendTileParams blend_params,
                                     bool claim_bands_inline) -> std::expected<void, EngineError> {
        // Blend into every band the tile's output rect intersects. The
        // shader's out_x/out_y/out_w/out_h stay absolute (they drive the
        // weight ramps); dst_row0/clip_y select the destination band window.
        const int first_band =
            std::clamp(band_geometry::first_band(region.y, scale_factor_, band_rows), 0, band_count - 1);
        const int last_band =
            std::clamp(band_geometry::last_band(region.y, region.height, scale_factor_, band_rows), 0, band_count - 1);
        for (int b = first_band; b <= last_band; ++b) {
            BandSlot& slot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
            if (slot.band != b) {
                if (!claim_bands_inline) {
                    return std::unexpected(EngineError{206, "float tile band slot not claimed before blend"});
                }
                if (slot.band >= 0) {
                    return std::unexpected(EngineError{206, "tile band slot reuse before flush"});
                }
                if (slot.needs_clear) {
                    detail::record_clear_acc_weight(cmd, clear_output_pipeline_.get(), slot.acc, band_acc_elems,
                                                    slot.weight, band_weight_elems);
                    slot.needs_clear = false;
                }
                slot.band = b;
            }

            const int clip_y0 = b * band_rows;
            blend_params.dst_row0 = clip_y0;
            blend_params.clip_y0 = clip_y0;
            blend_params.clip_y1 = std::min((b + 1) * band_rows, out_height);
            detail::record_blend_tile(cmd, blend_tile_pipeline_.get(), src_gpu, slot.acc, slot.weight, blend_params);
        }
        return {};
    };

    auto record_tile_outputs = [&](ncnn::VkCompute& cmd, const detail::VkPipelineContext& tile_ctx,
                                   const TileRegion& region, const detail::TilePadInfo& pad_info,
                                   ncnn::VkMat& in_gpu_chw, std::vector<ncnn::VkMat>& batch_keepalive,
                                   bool claim_bands_inline, int transform_id = 0,
                                   float weight_scale = 1.0f) -> std::expected<void, EngineError> {
        auto extracted = detail::extract_tile_for_blend(*net_, vkdev_, cmd, tile_ctx, net_io, in_gpu_chw, region,
                                                        pad_info, channels, out_width, out_height, config.overlap,
                                                        scale_factor_, transform_id, weight_scale, &batch_keepalive);
        if (!extracted.has_value()) {
            return std::unexpected(extracted.error());
        }
        ncnn::VkMat out_gpu = std::move(extracted->out_gpu);
        if (auto blended = blend_tile_into_bands(cmd, region, out_gpu, extracted->blend_params, claim_bands_inline);
            !blended.has_value()) {
            return std::unexpected(blended.error());
        }
        batch_keepalive.emplace_back(std::move(out_gpu));
        return {};
    };

    auto flush_float_band = [&](ncnn::VkCompute& cmd, ncnn::Option& dl_opt, int b, int owner_chunk_slot,
                                bool* depends_on_other_slot,
                                const char* mismatch_msg) -> std::expected<void, EngineError> {
        BandSlot& slot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
        if (slot.band != b) {
            return std::unexpected(EngineError{206, mismatch_msg});
        }
        if (owner_chunk_slot >= 0) {
            const uint8_t owner_bit = static_cast<uint8_t>(1u << owner_chunk_slot);
            const uint8_t other_bit = static_cast<uint8_t>(1u << (owner_chunk_slot ^ 1));
            if ((slot.inflight_slot_mask & other_bit) != 0 && depends_on_other_slot != nullptr) {
                *depends_on_other_slot = true;
            }
            slot.inflight_slot_mask |= owner_bit;
        }
        const int row0 = b * band_rows;
        const int rows = std::min(band_rows, out_height - row0);
        std::vector<ncnn::VkMat> band_bindings(2);
        band_bindings[0] = slot.acc;
        band_bindings[1] = slot.weight;
        std::vector<ncnn::vk_constant_type> band_constants(2);
        band_constants[0].i = rows * out_width;
        band_constants[1].i = channels;
        ncnn::VkMat band_dispatcher;
        band_dispatcher.w = rows * out_width;
        band_dispatcher.h = 1;
        band_dispatcher.c = 1;
        cmd.record_pipeline(normalize_output_pipeline_.get(), band_bindings, band_constants, band_dispatcher);
        // Flat 1-D Mat: ncnn writes total() elements, and a plain
        // Mat(w, ptr, 4u) reports total() == cstep (w rounded up to 16
        // bytes), which writes up to 3 elements past the caller's band
        // buffer.
        const size_t band_elems =
            static_cast<size_t>(rows) * static_cast<size_t>(out_width) * static_cast<size_t>(channels);
        float* band_dst =
            output_data + static_cast<size_t>(row0) * static_cast<size_t>(out_width) * static_cast<size_t>(channels);
        ncnn::Mat band_cpu = detail::flat_1d_mat(band_elems, band_dst);
        // Download only this band's valid prefix: the slot is sized for
        // max_band_rows, and a capacity-vs-band shape mismatch makes
        // record_clone reallocate the destination, silently losing the
        // whole band.
        cmd.record_clone(detail::flat_1d_vkmat_prefix(slot.acc, band_elems), band_cpu, dl_opt);
        if (band_cpu.data != static_cast<void*>(band_dst)) {
            return std::unexpected(EngineError{215, "Vulkan output staging replaced the caller's buffer"});
        }
        slot.band = -1; // released: the ring may reuse it
        slot.needs_clear = true;
        return {};
    };

    if (use_gpu_crop) {
        // Coalesce initial band-slot clears and whole-image float input upload
        // into an async init_cmd that overlaps with Chunk 0 CPU recording and
        // is awaited before Chunk 0 submits so in_gpu_full and initial band
        // slots are ready before any tile chunk executes.
        {
            if (!runtime->init_cmd) {
                runtime->init_cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& init_cmd = *runtime->init_cmd;
            for (auto& slot : band_slots) {
                detail::record_clear_acc_weight(init_cmd, clear_output_pipeline_.get(), slot.acc, band_acc_elems,
                                                slot.weight, band_weight_elems);
                slot.needs_clear = false;
            }
            if (!detail::stage_raw_input(init_cmd, staging_vkallocator, input_data, in_total_full * sizeof(float), 4u,
                                         opt, in_gpu_full, float_upload_staging)) {
                return std::unexpected(EngineError{210, "Vulkan input upload failed (staging)"});
            }
            init_future = runtime->watchdog_submitter.submit_async(init_cmd);
            init_pending = true;
        }

        // Adaptive per-submit chunk sizing: cap per-VkCompute command buffers
        // by VRAM working set, layer dispatches, and input pixels (matching
        // process_tiles_gpu_u8_queue) rather than allowing 64-tile chunks.
        const size_t t_in = static_cast<size_t>(config.tile_size) +
                            2u * static_cast<size_t>(std::max(0, config.overlap)) +
                            2u * static_cast<size_t>(std::max(0, model_prepadding_));
        const size_t t_out = t_in * static_cast<size_t>(std::max(1, scale_factor_));
        const size_t in_px = t_in * t_in;
        const size_t in_buf_mult = config.tta_mode ? size_t{2} : size_t{1};
        const size_t max_keepalive_per_tile =
            std::max<size_t>(1, (in_px * in_buf_mult + t_out * t_out) * static_cast<size_t>(channels) * in_elemsize);
        const size_t pixel_scale = config.tta_mode ? size_t{2} : size_t{1};
        const size_t max_tile_in_pixels = std::max<size_t>(1, in_px * pixel_scale);

        const size_t avail_mb = get_device_memory_budget_mb();
        const size_t layer_count = std::max<size_t>(1, net_->layers().size());
        const size_t submit_budget =
            detail::compute_gpu_chunk_submit_budget(max_keepalive_per_tile, max_tile_in_pixels, avail_mb, layer_count,
                                                    config.tta_mode, static_cast<size_t>(tta::kNumTransforms));

        std::vector<detail::TilePadInfo> pad_infos;
        pad_infos.reserve(regions.size());
        for (const auto& region : regions) {
            pad_infos.emplace_back(detail::compute_tile_pad(region, input_width, input_height, config.overlap,
                                                            scale_factor_, model_prepadding_));
        }

        for (auto& cs : chunk_slots) {
            cs.keepalive.reserve(submit_budget);
        }

        auto acquire_slot_in_chw = [&](ChunkSlot& cs, ncnn::VkAllocator* slot_blob, int w, int h,
                                       int c) -> std::expected<ncnn::VkMat, EngineError> {
            for (size_t i = 0; i < cs.in_chw_pool.size(); ++i) {
                ncnn::VkMat& cand = cs.in_chw_pool[i];
                if (cand.w == w && cand.h == h && cand.c == c && cand.elemsize == in_elemsize && cand.elempack == 1) {
                    ncnn::VkMat reused = std::move(cand);
                    if (i + 1 < cs.in_chw_pool.size()) {
                        cand = std::move(cs.in_chw_pool.back());
                    }
                    cs.in_chw_pool.pop_back();
                    return reused;
                }
            }
            ncnn::VkMat fresh;
            fresh.create(w, h, c, in_elemsize, 1, slot_blob);
            if (auto oom = detail::check_vkmat_allocated(fresh, "tile net input")) {
                return std::unexpected(*oom);
            }
            return fresh;
        };

        auto flush_chunk_slot = [&](size_t s) -> std::expected<void, EngineError> {
            ChunkSlot& cs = chunk_slots[s];
            if (!cs.pending) {
                return {};
            }
            auto wait_res = runtime->watchdog_submitter.wait_inflight(cs.pending_future);
            if (!wait_res.has_value()) {
                leak_float_resources({}, {});
                return std::unexpected(wait_res.error());
            }
            cs.pending = false;
            const uint8_t completed_bit = static_cast<uint8_t>(1u << s);
            for (auto& bslot : band_slots) {
                bslot.inflight_slot_mask &= static_cast<uint8_t>(~completed_bit);
            }
            const int submit_ret = wait_res.value();
            if (submit_ret != 0) {
                if (cs.all_tiles_scheduled) {
                    return std::unexpected(
                        EngineError{214, std::format("Vulkan normalize/download failed (error {})", submit_ret),
                                    /*transient_gpu=*/true});
                }
                return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret),
                                                   /*transient_gpu=*/true});
            }

            // Fence signaled: return in_chw_used back to this slot's scratch pool
            // and release out_gpu keepalives before resetting the command buffer.
            const size_t pool_cap = submit_budget * (config.tta_mode ? size_t{2} : size_t{1});
            for (auto& m : cs.in_chw_used) {
                if (cs.in_chw_pool.size() < pool_cap) {
                    cs.in_chw_pool.push_back(std::move(m));
                }
            }
            cs.in_chw_used.clear();
            cs.keepalive.clear();
            if (runtime->chunk_cmds[s]) {
                const int reset_ret = runtime->chunk_cmds[s]->reset();
                if (reset_ret != 0) {
                    runtime->chunk_cmds[s].reset();
                    return std::unexpected(
                        EngineError{210, std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                                    /*transient_gpu=*/true});
                }
            }

            detail::report_tile_progress_range(regions, cs.region_begin, cs.region_end, progress, progress_callback);
            return {};
        };

        size_t region_cursor = 0;
        size_t chunk_counter = 0;
        while (region_cursor < regions.size()) {
            if (cancel_flag) {
                return fail_with_drain(EngineError{3, "Processing cancelled"});
            }

            const size_t slot_idx = chunk_counter & 1;
            chunk_counter++;
            if (auto flushed = flush_chunk_slot(slot_idx); !flushed.has_value()) {
                return fail_with_drain(flushed.error());
            }

            ChunkSlot& cs = chunk_slots[slot_idx];
            if (!runtime->chunk_cmds[slot_idx]) {
                runtime->chunk_cmds[slot_idx] = std::make_unique<ncnn::VkCompute>(vkdev_);
            }
            ncnn::VkCompute& cmd = *runtime->chunk_cmds[slot_idx];
            detail::VkPipelineContext& slot_ctx = *slot_vk_ctx[slot_idx];
            cs.keepalive.clear();
            cs.in_chw_used.clear();
            cs.region_begin = region_cursor;
            cs.region_end = region_cursor;
            cs.all_tiles_scheduled = false;

            size_t scheduled_tiles = 0;
            bool depends_on_other_slot = false;
            const size_t other_slot = slot_idx ^ 1;
            const uint8_t slot_bit = static_cast<uint8_t>(1u << slot_idx);
            const uint8_t other_bit = static_cast<uint8_t>(1u << other_slot);

            while (region_cursor < regions.size() && scheduled_tiles < submit_budget) {
                const auto& region = regions[region_cursor];
                const auto& pad_info = pad_infos[region_cursor];
                const size_t tile_in_total = static_cast<size_t>(pad_info.in_w) * static_cast<size_t>(pad_info.in_h) *
                                             static_cast<size_t>(channels);
                if (tile_in_total == 0) {
                    return fail_with_drain(EngineError{206, "Invalid tile dimensions"});
                }

                // Check logical ring-slot availability before touching the
                // command buffer so a chunk never overwrites an un-flushed band
                // or a band slot whose deferred download is still pending in
                // this same VkCompute command buffer (on mappable/ReBAR VRAM,
                // record_clone reads slot.acc on CPU after submit_and_wait).
                const int first_band =
                    std::clamp(band_geometry::first_band(region.y, scale_factor_, band_rows), 0, band_count - 1);
                const int last_band = std::clamp(
                    band_geometry::last_band(region.y, region.height, scale_factor_, band_rows), 0, band_count - 1);
                bool band_conflict = false;
                for (int b = first_band; b <= last_band; ++b) {
                    const BandSlot& bslot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
                    if (bslot.band != b && (bslot.band >= 0 || (bslot.inflight_slot_mask & slot_bit) != 0)) {
                        band_conflict = true;
                        break;
                    }
                }
                if (band_conflict) {
                    if (scheduled_tiles == 0) {
                        return fail_with_drain(EngineError{206, "tile band slot reuse before flush"});
                    }
                    break;
                }

                // Claim bands and batch any pending recycle clears into this
                // chunk's command buffer before the tile executes/blends.
                // If the other chunk slot still owns a band slot, defer the
                // fence wait until right before GPU submission.
                for (int b = first_band; b <= last_band; ++b) {
                    BandSlot& bslot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
                    if ((bslot.inflight_slot_mask & other_bit) != 0) {
                        depends_on_other_slot = true;
                    }
                    if (bslot.band != b) {
                        if (bslot.needs_clear) {
                            detail::record_clear_acc_weight(cmd, clear_output_pipeline_.get(), bslot.acc,
                                                            band_acc_elems, bslot.weight, band_weight_elems);
                            bslot.needs_clear = false;
                        }
                        bslot.band = b;
                    }
                    bslot.inflight_slot_mask |= slot_bit;
                }

                if (!config.tta_mode) {
                    auto in_chw_res =
                        acquire_slot_in_chw(cs, slot_ctx.blob, pad_info.net_in_w, pad_info.net_in_h, channels);
                    if (!in_chw_res.has_value()) {
                        return fail_with_drain(in_chw_res.error());
                    }
                    ncnn::VkMat in_gpu_chw = std::move(in_chw_res.value());
                    detail::record_crop_to_chw(cmd, preproc_hwc_crop_to_chw_.get(), in_gpu_full, in_gpu_chw,
                                               input_width, input_height, channels, pad_info, model_prepadding_ > 0, 0);
                    auto record_result = record_tile_outputs(cmd, slot_ctx, region, pad_info, in_gpu_chw, cs.keepalive,
                                                             /*claim_bands_inline=*/false, 0, 1.0f);
                    if (!record_result.has_value()) {
                        return fail_with_drain(record_result.error());
                    }
                    cs.in_chw_used.emplace_back(std::move(in_gpu_chw));
                } else {
                    constexpr std::array<int, tta::kNumTransforms> kTtaOrder{0, 2, 4, 6, 1, 3, 5, 7};
                    constexpr float kTtaWeightScale = 1.0f / static_cast<float>(tta::kNumTransforms);
                    const detail::BlendTileParams base_blend_params = detail::make_blend_tile_params(
                        region, pad_info, channels, out_width, out_height, config.overlap, scale_factor_);
                    auto acc_res =
                        detail::allocate_tta_tile_acc(base_blend_params.tile_out_inner_w,
                                                      base_blend_params.tile_out_inner_h, channels, slot_ctx.blob);
                    if (!acc_res.has_value()) {
                        return fail_with_drain(acc_res.error());
                    }
                    ncnn::VkMat tta_tile_acc = std::move(acc_res.value());

                    const bool is_square = (pad_info.net_in_w == pad_info.net_in_h);
                    ncnn::VkMat in_gpu_chw_even;
                    ncnn::VkMat in_gpu_chw_odd;
                    for (size_t pass = 0; pass < kTtaOrder.size(); ++pass) {
                        const int t = kTtaOrder[pass];
                        const bool use_odd = tta::swaps_dimensions(t) && !is_square;
                        ncnn::VkMat& in_chw = use_odd ? in_gpu_chw_odd : in_gpu_chw_even;
                        if (in_chw.empty()) {
                            const auto [net_w, net_h] = tta::transformed_dims(t, pad_info.net_in_w, pad_info.net_in_h);
                            auto in_chw_res = acquire_slot_in_chw(cs, slot_ctx.blob, net_w, net_h, channels);
                            if (!in_chw_res.has_value()) {
                                return fail_with_drain(in_chw_res.error());
                            }
                            in_chw = std::move(in_chw_res.value());
                        }
                        detail::record_crop_to_chw(cmd, preproc_hwc_crop_to_chw_.get(), in_gpu_full, in_chw,
                                                   input_width, input_height, channels, pad_info, model_prepadding_ > 0,
                                                   t);
                        auto extracted = detail::extract_tile_for_blend(
                            *net_, vkdev_, cmd, slot_ctx, net_io, in_chw, region, pad_info, channels, out_width,
                            out_height, config.overlap, scale_factor_, t, kTtaWeightScale);
                        if (!extracted.has_value()) {
                            return fail_with_drain(extracted.error());
                        }
                        detail::record_accumulate_tta_tile(cmd, accumulate_tta_tile_pipeline_.get(), extracted->out_gpu,
                                                           tta_tile_acc, extracted->blend_params, t, pass > 0,
                                                           kTtaWeightScale);
                    }
                    if (auto blended = blend_tile_into_bands(
                            cmd, region, tta_tile_acc,
                            detail::make_tta_blend_params(base_blend_params, tta_tile_acc.w, tta_tile_acc.h),
                            /*claim_bands_inline=*/false);
                        !blended.has_value()) {
                        return fail_with_drain(blended.error());
                    }
                    cs.keepalive.emplace_back(std::move(tta_tile_acc));
                    if (!in_gpu_chw_even.empty()) {
                        cs.in_chw_used.emplace_back(std::move(in_gpu_chw_even));
                    }
                    if (!in_gpu_chw_odd.empty()) {
                        cs.in_chw_used.emplace_back(std::move(in_gpu_chw_odd));
                    }
                }

                // Flush bands that became final with this tile inline inside
                // this chunk's command buffer.
                while (next_band_to_flush < band_count &&
                       band_geometry::is_final(band_last_region, next_band_to_flush, static_cast<int>(region_cursor))) {
                    const int b = next_band_to_flush++;
                    if (auto flushed =
                            flush_float_band(cmd, slot_ctx.opt, b, static_cast<int>(slot_idx), &depends_on_other_slot,
                                             "tile band flush before its last region");
                        !flushed.has_value()) {
                        return fail_with_drain(flushed.error());
                    }
                }

                region_cursor++;
                scheduled_tiles++;
            }

            cs.region_end = region_cursor;
            cs.all_tiles_scheduled = (region_cursor >= regions.size());

            // Ensure initial band clears and in_gpu_full upload have completed
            // before submitting Chunk 0 so concurrent Chunk 0 / Chunk 1 queues
            // never read uninitialized input pixels.
            if (init_pending) {
                auto init_res = runtime->watchdog_submitter.wait_inflight(init_future);
                if (!init_res.has_value()) {
                    leak_float_resources({}, {});
                    return std::unexpected(init_res.error());
                }
                init_pending = false;
                float_upload_staging.clear();
                if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
                    runtime->init_cmd.reset();
                }
                if (init_res.value() != 0) {
                    return fail_with_drain(
                        EngineError{210, std::format("Vulkan input upload failed (error {})", init_res.value()),
                                    /*transient_gpu=*/true});
                }
            }

            // Wait for the prior chunk's GPU fence only when this chunk touches
            // a band slot still owned by `other_slot`, after CPU recording has
            // already overlapped with `other_slot`'s GPU execution.
            if (depends_on_other_slot && chunk_slots[other_slot].pending) {
                if (auto flushed = flush_chunk_slot(other_slot); !flushed.has_value()) {
                    return fail_with_drain(flushed.error());
                }
            }

            // TEST-ONLY (UPIX_TEST_INJECT_FLOAT_TILE_SUBMIT_STALL=1, default off):
            // simulate a hung GPU submit in the watchdog worker so tests can
            // verify leak_float_resources detaches pooled runtime state cleanly.
            static const bool inject_float_stall = []() {
                const char* v = std::getenv("UPIX_TEST_INJECT_FLOAT_TILE_SUBMIT_STALL");
                return v != nullptr && v[0] == '1';
            }();
            if (inject_float_stall) {
                cs.pending_future = runtime->watchdog_submitter.submit_async_fn([]() -> int {
                    std::this_thread::sleep_for(std::chrono::seconds(30));
                    return 0;
                });
            } else {
                cs.pending_future = runtime->watchdog_submitter.submit_async(cmd);
            }
            cs.pending = true;
            last_submitted_slot = slot_idx;
        }

        // Drain both double-buffered slots, older chunk first.
        if (auto flushed = flush_chunk_slot(chunk_counter & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }
        if (auto flushed = flush_chunk_slot((chunk_counter + 1) & 1); !flushed.has_value()) {
            return fail_with_drain(flushed.error());
        }
    } else {
        const bool use_direct_staging = detail::should_use_direct_staging_shaders(vkdev_->info);
        auto batch_res = detail::run_prefetched_tile_batches<float>(
            input_data, input_width, input_height, channels, regions, config, scale_factor_, model_prepadding_,
            cancel_flag, [&](const detail::BatchWork<float>& current_batch) -> std::expected<void, EngineError> {
                if (!runtime->chunk_cmds[0]) {
                    runtime->chunk_cmds[0] = std::make_unique<ncnn::VkCompute>(vkdev_);
                }
                ncnn::VkCompute& cmd = *runtime->chunk_cmds[0];
                std::vector<ncnn::VkMat> batch_keepalive;
                batch_keepalive.reserve(current_batch.input_buffers.size() * 4);
                for (size_t idx = 0; idx < current_batch.input_buffers.size(); ++idx) {
                    const size_t region_idx = current_batch.begin + idx;
                    const auto& region = regions[region_idx];
                    auto prep = detail::prepare_cpu_crop_tile<float>(
                        cmd, preproc_hwc_to_chw_.get(), current_batch.input_buffers[idx].data(), region, input_width,
                        input_height, channels, config.overlap, scale_factor_, model_prepadding_, in_elemsize, vk_ctx,
                        batch_keepalive, use_direct_staging);
                    if (!prep.has_value()) {
                        return std::unexpected(prep.error());
                    }
                    auto record_result =
                        record_tile_outputs(cmd, vk_ctx, region, prep->pad_info, prep->in_gpu_chw, batch_keepalive,
                                            /*claim_bands_inline=*/true);
                    if (!record_result.has_value()) {
                        return std::unexpected(record_result.error());
                    }
                    batch_keepalive.emplace_back(std::move(prep->in_gpu_chw));
                    while (
                        next_band_to_flush < band_count &&
                        band_geometry::is_final(band_last_region, next_band_to_flush, static_cast<int>(region_idx))) {
                        const int b = next_band_to_flush++;
                        if (auto flushed = flush_float_band(cmd, opt, b, /*owner_chunk_slot=*/-1,
                                                            /*depends_on_other_slot=*/nullptr,
                                                            "tile band flush before its last region");
                            !flushed.has_value()) {
                            return std::unexpected(flushed.error());
                        }
                    }
                }

                auto submit_res = runtime->watchdog_submitter.submit(cmd);
                if (!submit_res.has_value()) {
                    leak_float_resources({}, std::move(batch_keepalive));
                    return std::unexpected(submit_res.error());
                }
                if (runtime->chunk_cmds[0]) {
                    const int reset_ret = runtime->chunk_cmds[0]->reset();
                    if (reset_ret != 0) {
                        runtime->chunk_cmds[0].reset();
                        return std::unexpected(
                            EngineError{210, std::format("Vulkan command buffer reset failed (error {})", reset_ret),
                                        /*transient_gpu=*/true});
                    }
                }
                const int submit_ret = submit_res.value();
                if (submit_ret != 0) {
                    return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret),
                                                       /*transient_gpu=*/true});
                }

                detail::report_tile_progress_range(regions, current_batch.begin, current_batch.end, progress,
                                                   progress_callback);
                return {};
            });
        if (!batch_res.has_value()) {
            return std::unexpected(batch_res.error());
        }
    }

    // Defensive tail: flush any band the scheduling loops could not reach.
    if (next_band_to_flush < band_count) {
        if (!runtime->init_cmd) {
            runtime->init_cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
        }
        ncnn::VkCompute& tail_cmd = *runtime->init_cmd;
        while (next_band_to_flush < band_count) {
            const int b = next_band_to_flush++;
            if (auto flushed =
                    flush_float_band(tail_cmd, opt, b, /*owner_chunk_slot=*/-1,
                                     /*depends_on_other_slot=*/nullptr, "tile band tail flush before its last region");
                !flushed.has_value()) {
                return std::unexpected(flushed.error());
            }
        }
        auto submit_res = runtime->watchdog_submitter.submit(tail_cmd);
        if (!submit_res.has_value()) {
            leak_float_resources({}, {});
            return std::unexpected(submit_res.error());
        }
        if (runtime->init_cmd && runtime->init_cmd->reset() != 0) {
            runtime->init_cmd.reset();
        }
        const int submit_ret = submit_res.value();
        if (submit_ret != 0) {
            return std::unexpected(EngineError{214,
                                               std::format("Vulkan normalize/download failed (error {})", submit_ret),
                                               /*transient_gpu=*/true});
        }
    }

    staging_error_guard.committed = true;
    size_t retained_count = 0;
    if (vk_ctx.alloc_guard.will_retain_staging()) ++retained_count;
    if (slot_vk_ctx[0].has_value() && slot_vk_ctx[0]->alloc_guard.will_retain_staging()) ++retained_count;
    if (slot_vk_ctx[1].has_value() && slot_vk_ctx[1]->alloc_guard.will_retain_staging()) ++retained_count;
    if (retained_count > 0) {
        staging_cache_dirty_ = true;
        retained_staging_high_water_ = std::max(retained_staging_high_water_, retained_count);
    }
    return {};
#else
    (void)input_data;
    (void)output_data;
    (void)input_width;
    (void)input_height;
    (void)channels;
    (void)regions;
    (void)config;
    (void)progress_callback;
    (void)cancel_flag;
    return std::unexpected(EngineError{200, "Vulkan not available"});
#endif
}

} // namespace upix
