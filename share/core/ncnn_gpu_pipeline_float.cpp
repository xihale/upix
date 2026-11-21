// GPU float tile-processing pipeline (4-pass disjoint batching + CPU fallback).
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "band_geometry.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <thread>
#include <utility>
#include <vector>

namespace upix {

    auto NCNNEngineImpl::process_tiles_gpu(
        const float* input_data,
        float* output_data,
        int input_width,
        int input_height,
        int channels,
        const std::vector<TileRegion>& regions,
        const TileConfig& config,
        std::function<void(const ProcessingProgress&)> progress_callback,
        const std::atomic<bool>& cancel_flag
    ) -> expected<void, EngineError> {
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
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(channels);
        const size_t out_total_pixels =
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height);
        if (out_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{203, "Output image too large for Vulkan tile pipeline"});
        }

        ncnn::VkAllocator* blob_vkallocator = vkdev_->acquire_blob_allocator();
        ncnn::VkAllocator* staging_vkallocator = vkdev_->acquire_staging_allocator();
        detail::VkAllocGuard alloc_guard{vkdev_, blob_vkallocator, staging_vkallocator};

        ncnn::Option opt = net_->opt;
        opt.blob_vkallocator = blob_vkallocator;
        opt.workspace_vkallocator = blob_vkallocator;
        opt.staging_vkallocator = staging_vkallocator;

        // Row-band merging (mirrors tile_processor.cpp's host pipeline): the
        // full-image float accumulator + weight map were the dominant VRAM
        // term on large 4x inputs. Output rows are grouped into bands; each
        // band cycles clear -> blend its intersecting tiles -> normalize ->
        // download straight into the caller's output, then its VkMats are
        // reused for later bands. Tiles are blended strictly in layout order,
        // so once a band's "last intersecting region" has been blended the
        // band is final. Blend weights keep using absolute tile positions
        // (out_x/out_y vs the full image), so accumulated values and the
        // normalize math match the full-image pipeline bit for bit.
        // The parity-pass branch below blends tiles out of layout order, so the
        // band ring's "bands complete in order" premise only holds for the
        // sequential branches. That branch keeps the original full-image
        // accumulator (same memory profile as before this rework).
        const bool full_image_accumulator = gpu_crop_pipeline_ready_ && config.overlap > 0;

        // Band height / count / per-band last-region / ring size: shared with
        // the host pipeline and the u8 queue pipeline (band_geometry.hpp), so
        // the ring arithmetic is exercised by the host unit tests.
        const auto band_geo = band_geometry::compute(regions, scale_factor_, config, out_height);
        const int band_rows = band_geo.band_rows;
        const int band_count = band_geo.band_count;
        const std::vector<int>& band_last_region = band_geo.last_region;
        // Bands complete in order and a region spans at most max_band_span
        // bands, so a ring of max_band_span + 1 slots always has a flushed
        // slot available for the next band (proof in band_geometry.hpp).
        const size_t band_ring_slots = band_geo.ring_slots;
        struct BandSlot {
            int band = -1;  // band currently held, -1 = flushed / free
            ncnn::VkMat acc;
            ncnn::VkMat weight;
        };
        std::vector<BandSlot> band_slots(band_ring_slots);
        int next_band_to_flush = 0;

        const int max_band_rows = std::min(band_rows, out_height);
        const int band_acc_elems = max_band_rows * out_width * channels;
        const int band_weight_elems = max_band_rows * out_width;

        // OOM preflight (band accumulator ring + weight maps, or the full-image
        // accumulator in the parity-pass branch + float input upload +
        // per-tile working set) — before any big allocation.
        const size_t accumulator_bytes = full_image_accumulator
            ? detail::full_output_gpu_bytes(static_cast<size_t>(out_width),
                                            static_cast<size_t>(out_height), channels, false)
            : static_cast<size_t>(band_ring_slots) *
                  (static_cast<size_t>(band_acc_elems) + static_cast<size_t>(band_weight_elems)) * 4;
        if (auto oom = detail::check_gpu_memory_budget(
                *this,
                accumulator_bytes +
                    static_cast<size_t>(input_width) * static_cast<size_t>(input_height) *
                        static_cast<size_t>(channels) * 4 +
                    detail::tile_working_set_bytes(config, channels, model_prepadding_),
                "float tile pipeline")) {
            return std::unexpected(*oom);
        }

        if (!full_image_accumulator) {
            for (auto& slot : band_slots) {
                slot.acc.create(band_acc_elems, 4u, blob_vkallocator);
                slot.weight.create(band_weight_elems, 4u, blob_vkallocator);
                if (auto oom = detail::check_vkmat_allocated(slot.acc, "float tile band output accumulator")) {
                    return std::unexpected(*oom);
                }
                if (auto oom = detail::check_vkmat_allocated(slot.weight, "float tile band weight map")) {
                    return std::unexpected(*oom);
                }
            }
        }

        ProcessingProgress progress;
        progress.total_tiles = static_cast<int>(regions.size());
        progress.completed_tiles = 0;

        // 4-Pass Disjoint Tile Batching:
        // Tiles with grid coordinates of the same parity (gx % 2, gy % 2) have strictly non-overlapping
        // inner and output blending areas. All tiles within the same pass can be safely recorded and
        // executed in the SAME VkCompute command buffer without memory hazards.
        const size_t in_total_full =
            static_cast<size_t>(input_width) * static_cast<size_t>(input_height) *
            static_cast<size_t>(channels);
        if (in_total_full > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{205, "Input image too large for Vulkan tile pipeline"});
        }
        if (normalize_quantize_output_pipeline_ == nullptr) {
            return std::unexpected(EngineError{212, "Vulkan normalize+quantize pipeline not available"});
        }

        struct TilePadInfo {
            int in_w = 0;
            int in_h = 0;
            int pad_left = 0;
            int pad_top = 0;
            int pad_right = 0;
            int pad_bottom = 0;
            int tile_x = 0;
            int tile_y = 0;
            // Net input rect (blend-space tile grown by model_prepadding_ on
            // every side): what actually goes into the model. Its internal
            // border crops shrink the output back to in_w x in_h, so every
            // blend / shape check below keeps using the fields above.
            int net_in_w = 0;
            int net_in_h = 0;
            int net_tile_x = 0;
            int net_tile_y = 0;
        };

        const int pad = std::max(0, config.overlap);
        const int align = (scale_factor_ == 2 || scale_factor_ == 4) ? 2 : 4;
        auto compute_pad = [&](const TileRegion& region) -> TilePadInfo {
            TilePadInfo info;
            const int rx = static_cast<int>(region.x);
            const int ry = static_cast<int>(region.y);
            const int rw = static_cast<int>(region.width);
            const int rh = static_cast<int>(region.height);

            info.pad_left = (rx == 0) ? pad : 0;
            info.pad_top = (ry == 0) ? pad : 0;
            info.pad_right = (rx + rw >= input_width) ? pad : 0;
            info.pad_bottom = (ry + rh >= input_height) ? pad : 0;

            int tile_in_w = rw + info.pad_left + info.pad_right;
            int tile_in_h = rh + info.pad_top + info.pad_bottom;

            if (align > 1) {
                int aligned_w = (tile_in_w + align - 1) / align * align;
                int aligned_h = (tile_in_h + align - 1) / align * align;
                info.pad_right += aligned_w - tile_in_w;
                info.pad_bottom += aligned_h - tile_in_h;
                tile_in_w = aligned_w;
                tile_in_h = aligned_h;
            }

            info.in_w = tile_in_w;
            info.in_h = tile_in_h;
            info.tile_x = rx - info.pad_left;
            info.tile_y = ry - info.pad_top;
            // Pre-padding models: the net needs a replicate-border margin.
            // Growing the crop rect into real neighboring pixels provides it
            // in the interior; the shader clamps (replicates) at the image
            // border. The 2*prepad the internal crops remove brings the
            // output back to in_w*scale, so blend math is unaffected.
            const int prepad = model_prepadding_;
            info.net_in_w = tile_in_w + 2 * prepad;
            info.net_in_h = tile_in_h + 2 * prepad;
            info.net_tile_x = info.tile_x - prepad;
            info.net_tile_y = info.tile_y - prepad;
            return info;
        };

        bool use_gpu_crop = gpu_crop_pipeline_ready_;
        ncnn::VkMat in_gpu_full;
        if (use_gpu_crop) {
            ncnn::VkCompute cmd(vkdev_);
            std::vector<ncnn::VkMat> float_upload_staging;
            if (!detail::stage_raw_input(cmd, staging_vkallocator,
                                 input_data, in_total_full * sizeof(float), 4u,
                                 opt, in_gpu_full, float_upload_staging)) {
                return std::unexpected(EngineError{210, "Vulkan input upload failed (staging)"});
            }
            int submit_ret = cmd.submit_and_wait();
            if (submit_ret != 0) {
                return std::unexpected(EngineError{210, std::format("Vulkan input upload failed (error {})", submit_ret)});
            }
        }

        // Full-image accumulator for the parity-pass branch (use_gpu_crop &&
        // overlap > 0): that dispatch blends tiles out of layout order, so the
        // band ring's "bands complete in order" premise does not hold there.
        // Declared before the per-tile lambda so the blend record and the
        // finalize below both see it; the sequential branches never touch it.
        ncnn::VkMat full_acc;
        ncnn::VkMat full_weight;
        if (full_image_accumulator) {
            full_acc.create(static_cast<int>(out_total), 4u, blob_vkallocator);
            full_weight.create(static_cast<int>(out_total_pixels), 4u, blob_vkallocator);
            if (auto oom = detail::check_vkmat_allocated(full_acc, "float tile output accumulator")) {
                return std::unexpected(*oom);
            }
            if (auto oom = detail::check_vkmat_allocated(full_weight, "float tile weight map")) {
                return std::unexpected(*oom);
            }
            ncnn::VkCompute clear_cmd(vkdev_);
            std::vector<ncnn::vk_constant_type> clear_constants(1);
            ncnn::VkMat clear_dispatcher{};
            clear_constants[0].i = static_cast<int>(out_total);
            clear_dispatcher.w = static_cast<int>(out_total);
            clear_dispatcher.h = 1;
            clear_dispatcher.c = 1;
            std::vector<ncnn::VkMat> acc_bindings(1);
            acc_bindings[0] = full_acc;
            clear_cmd.record_pipeline(clear_output_pipeline_.get(), acc_bindings, clear_constants,
                                      clear_dispatcher);
            clear_constants[0].i = static_cast<int>(out_total_pixels);
            clear_dispatcher.w = static_cast<int>(out_total_pixels);
            std::vector<ncnn::VkMat> weight_bindings(1);
            weight_bindings[0] = full_weight;
            clear_cmd.record_pipeline(clear_output_pipeline_.get(), weight_bindings, clear_constants,
                                      clear_dispatcher);
            int clear_ret = clear_cmd.submit_and_wait();
            if (clear_ret != 0) {
                return std::unexpected(EngineError{204, std::format("Vulkan clear failed (error {})", clear_ret)});
            }
        }

        int input_idx = -1;
        int output_idx = -1;
        if (!net_->input_indexes().empty()) {
            input_idx = net_->input_indexes()[0];
        }
        if (!net_->output_indexes().empty()) {
            output_idx = net_->output_indexes()[0];
        }

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        auto record_tile_outputs = [&](ncnn::VkCompute& cmd,
                                       const TileRegion& region,
                                       const TilePadInfo& pad_info,
                                       ncnn::VkMat& in_gpu_chw,
                                       std::vector<ncnn::VkMat>& batch_keepalive,
                                       int tile_in_w,
                                       int tile_in_h) -> expected<void, EngineError> {
            const int tile_out_full_w = tile_in_w * scale_factor_;
            const int tile_out_full_h = tile_in_h * scale_factor_;
            const int tile_out_inner_w = static_cast<int>(region.width) * scale_factor_;
            const int tile_out_inner_h = static_cast<int>(region.height) * scale_factor_;
            const int src_offset_x = pad_info.pad_left * scale_factor_;
            const int src_offset_y = pad_info.pad_top * scale_factor_;
            if (tile_out_full_w <= 0 || tile_out_full_h <= 0) {
                return std::unexpected(EngineError{206, "Invalid tile dimensions"});
            }

            ncnn::Extractor ex = net_->create_extractor();
            ex.set_light_mode(true);
            ex.set_blob_vkallocator(blob_vkallocator);
            ex.set_workspace_vkallocator(blob_vkallocator);
            ex.set_staging_vkallocator(staging_vkallocator);

            int ret = 0;
            if (input_idx >= 0) {
                ret = ex.input(input_idx, in_gpu_chw);
            } else {
                ret = ex.input("data", in_gpu_chw);
            }
            if (ret != 0) {
                return std::unexpected(EngineError{207, std::format("Failed to set Vulkan input (error {})", ret)});
            }

            ncnn::VkMat out_gpu;
            if (output_idx >= 0) {
                ret = ex.extract(output_idx, out_gpu, cmd);
            } else {
                ret = ex.extract("output", out_gpu, cmd);
                if (ret != 0) {
                    ret = ex.extract("out", out_gpu, cmd);
                    if (ret != 0) {
                        return std::unexpected(EngineError{208, std::format("Failed to extract Vulkan output (error {})", ret)});
                    }
                }
            }

            if (out_gpu.elempack != 1) {
                ncnn::VkMat out_unpacked;
                vkdev_->convert_packing(out_gpu, out_unpacked, 1, cmd, opt);
                if (out_unpacked.data == nullptr) {
                    // The packing utility shader can fail (allocation refused,
                    // unsupported pack). Without this check the successfully
                    // extracted blob was overwritten by the empty destination,
                    // and the shape check below then reported a bogus "out of
                    // GPU memory" for a failure that is not OOM.
                    return std::unexpected(EngineError{211, "Vulkan output unpacking failed"});
                }
                out_gpu = out_unpacked;
            }

            if (out_gpu.w != tile_out_full_w || out_gpu.h != tile_out_full_h || out_gpu.c != channels) {
                if (auto oom = empty_gpu_output_error(out_gpu.w, out_gpu.h, out_gpu.c)) {
                    return std::unexpected(*oom);
                }
                return std::unexpected(EngineError{209, std::format("Vulkan output shape mismatch (got {}x{}x{}, want {}x{}x{})", out_gpu.w, out_gpu.h, out_gpu.c, tile_out_full_w, tile_out_full_h, channels)});
            }

            // Blend into the destination window: the full-image accumulator in
            // the parity-pass branch, or every band the tile's output rect
            // intersects in the sequential branches. The shader's
            // out_x/out_y/out_w/out_h stay absolute (they drive the weight
            // ramps); dst_row0/clip_y select the destination window.
            auto record_blend = [&](const ncnn::VkMat& acc, const ncnn::VkMat& weight,
                                    int dst_row0, int clip_y0, int clip_y1) {
                const int out_y = static_cast<int>(region.y) * scale_factor_;
                const int y_start = std::max(0, clip_y0 - out_y);
                const int y_end = std::min(tile_out_inner_h, clip_y1 - out_y);
                const int clipped_h = y_end - y_start;
                if (clipped_h <= 0) {
                    return;
                }

                std::vector<ncnn::VkMat> blend_bindings(3);
                blend_bindings[0] = out_gpu;
                blend_bindings[1] = acc;
                blend_bindings[2] = weight;

                std::vector<ncnn::vk_constant_type> blend_constants(16);
                blend_constants[0].i = tile_out_inner_w;
                blend_constants[1].i = tile_out_inner_h;
                blend_constants[2].i = channels;
                blend_constants[3].i = out_width;
                blend_constants[4].i = out_height;
                blend_constants[5].i = static_cast<int>(region.x) * scale_factor_;
                blend_constants[6].i = out_y;
                blend_constants[7].i = config.overlap * scale_factor_;
                blend_constants[8].i = tile_out_full_w;
                blend_constants[9].i = tile_out_full_h;
                blend_constants[10].i = src_offset_x;
                blend_constants[11].i = src_offset_y;
                blend_constants[12].i = static_cast<int>(out_gpu.cstep);
                blend_constants[13].i = dst_row0;
                blend_constants[14].i = y_start;
                blend_constants[15].i = clipped_h;

                ncnn::VkMat blend_dispatcher;
                blend_dispatcher.w = tile_out_inner_w;
                blend_dispatcher.h = clipped_h;
                blend_dispatcher.c = 1;
                cmd.record_pipeline(blend_tile_pipeline_.get(), blend_bindings, blend_constants,
                                    blend_dispatcher);
            };

            if (full_image_accumulator) {
                record_blend(full_acc, full_weight, 0, 0, out_height);
            } else {
                const int first_band = static_cast<int>(
                    static_cast<int64_t>(region.y) * scale_factor_ / band_rows);
                const int last_band = static_cast<int>(
                    (static_cast<int64_t>(region.y + region.height) * scale_factor_ - 1) / band_rows);
                for (int b = first_band; b <= last_band; ++b) {
                    BandSlot& slot = band_slots[static_cast<size_t>(b) % band_ring_slots];
                    if (slot.band != b) {
                        // First use after construction or after a flush: clear
                        // inside this cmd so the blends below start from zero.
                        // The ring invariant (bands complete in order; a region
                        // spans at most max_band_span bands) guarantees a held
                        // slot is never claimed by a different band.
                        if (slot.band >= 0) {
                            return std::unexpected(
                                EngineError{206, "tile band slot reuse before flush"});
                        }
                        std::vector<ncnn::VkMat> clear_bindings(1);
                        clear_bindings[0] = slot.acc;
                        std::vector<ncnn::vk_constant_type> clear_constants(1);
                        clear_constants[0].i = band_acc_elems;
                        ncnn::VkMat clear_dispatcher{};
                        clear_dispatcher.w = band_acc_elems;
                        clear_dispatcher.h = 1;
                        clear_dispatcher.c = 1;
                        cmd.record_pipeline(clear_output_pipeline_.get(), clear_bindings,
                                            clear_constants, clear_dispatcher);
                        clear_bindings[0] = slot.weight;
                        clear_constants[0].i = band_weight_elems;
                        clear_dispatcher.w = band_weight_elems;
                        cmd.record_pipeline(clear_output_pipeline_.get(), clear_bindings,
                                            clear_constants, clear_dispatcher);
                        slot.band = b;
                    }

                    record_blend(slot.acc, slot.weight, b * band_rows,
                                 b * band_rows, std::min((b + 1) * band_rows, out_height));
                }
            }
            batch_keepalive.emplace_back(in_gpu_chw);
            batch_keepalive.emplace_back(std::move(out_gpu));

            return {};
        };
        if (use_gpu_crop && preproc_hwc_crop_to_chw_ == nullptr) {
            return std::unexpected(EngineError{211, "GPU crop pipeline unavailable"});
        }

        if (use_gpu_crop) {
            const int tile_step = std::max(1, config.tile_size - config.overlap);
            std::array<std::vector<size_t>, 4> pass_indices;
            if (config.overlap > 0) {
                // views::enumerate is unavailable on NDK29 libc++; index+range
                // pattern keeps the same pairing portably.
                for (auto i : std::views::iota(size_t{0}, regions.size())) {
                    const auto& reg = regions[i];
                    int gx = static_cast<int>(reg.x) / tile_step;
                    int gy = static_cast<int>(reg.y) / tile_step;
                    const size_t pass_id = static_cast<size_t>(((gy & 1) << 1) | (gx & 1));
                    pass_indices[pass_id].push_back(i);
                }
            } else {
                pass_indices[0].reserve(regions.size());
                for (auto i : std::views::iota(size_t{0}, regions.size())) {
                    pass_indices[0].push_back(i);
                }
            }

            const size_t heap_budget_mb = static_cast<size_t>(vkdev_->get_heap_budget());
            const size_t max_tiles_per_submit = (heap_budget_mb > 2000) ? 64 : 16;

            for (size_t pass_id = 0; pass_id < 4; ++pass_id) {
                const auto& p_indices = pass_indices[pass_id];
                if (p_indices.empty()) continue;

                size_t pass_cursor = 0;
                while (pass_cursor < p_indices.size()) {
                    if (cancel_flag) {
                        return std::unexpected(EngineError{3, "Processing cancelled"});
                    }

                    size_t chunk_end = std::min(p_indices.size(), pass_cursor + max_tiles_per_submit);
                    size_t chunk_size = chunk_end - pass_cursor;

                    ncnn::VkCompute cmd(vkdev_);
                    std::vector<ncnn::VkMat> batch_keepalive;
                    batch_keepalive.reserve(chunk_size * 2);

                    for (size_t i = pass_cursor; i < chunk_end; ++i) {
                        size_t r_idx = p_indices[i];
                        const auto& region = regions[r_idx];
                        const TilePadInfo pad_info = compute_pad(region);
                        const int tile_in_w = pad_info.in_w;
                        const int tile_in_h = pad_info.in_h;
                        const size_t tile_in_total =
                            static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                            static_cast<size_t>(channels);
                        if (tile_in_total == 0) {
                            return std::unexpected(EngineError{206, "Invalid tile dimensions"});
                        }

                        // Net input: blend-space tile grown by model_prepadding_.
                        ncnn::VkMat in_gpu_chw;
                        in_gpu_chw.create(pad_info.net_in_w, pad_info.net_in_h, channels, in_elemsize, 1, blob_vkallocator);
                        if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, "tile net input")) {
                            return std::unexpected(*oom);
                        }

                        std::vector<ncnn::VkMat> pre_bindings(2);
                        pre_bindings[0] = in_gpu_full;
                        pre_bindings[1] = in_gpu_chw;

                        std::vector<ncnn::vk_constant_type> pre_constants(9);
                        pre_constants[0].i = input_width;
                        pre_constants[1].i = input_height;
                        pre_constants[2].i = channels;
                        pre_constants[3].i = pad_info.net_tile_x;
                        pre_constants[4].i = pad_info.net_tile_y;
                        pre_constants[5].i = pad_info.net_in_w;
                        pre_constants[6].i = pad_info.net_in_h;
                        pre_constants[7].i = static_cast<int>(in_gpu_chw.cstep);
                        pre_constants[8].i = (model_prepadding_ > 0) ? 1 : 0;  // border replicate

                        ncnn::VkMat pre_dispatcher;
                        pre_dispatcher.w = (pad_info.net_in_w + 1) / 2;
                        pre_dispatcher.h = pad_info.net_in_h;
                        pre_dispatcher.c = 1;
                        cmd.record_pipeline(preproc_hwc_crop_to_chw_.get(), pre_bindings, pre_constants, pre_dispatcher);

                        auto record_result = record_tile_outputs(cmd, region, pad_info, in_gpu_chw, batch_keepalive,
                                                                 tile_in_w, tile_in_h);
                        if (!record_result.has_value()) {
                            return std::unexpected(record_result.error());
                        }
                        // Flush bands that became final with this tile: their last
                        // intersecting region was just blended, so accumulate + weight are
                        // final. Normalize and download straight into the caller's output at
                        // the band's row offset — same shaders and math as the old
                        // full-image finalize, dispatched band-sized.
                        if (!full_image_accumulator) {
                            while (next_band_to_flush < band_count &&
                                   band_geometry::is_final(band_last_region, next_band_to_flush,
                                                           static_cast<int>(r_idx))) {
                                const int b = next_band_to_flush++;
                                BandSlot& slot = band_slots[static_cast<size_t>(b) % band_ring_slots];
                                if (slot.band != b) {
                                    return std::unexpected(EngineError{206, "tile band flush before its last region"});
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
                                band_dispatcher.c = channels;
                                cmd.record_pipeline(normalize_output_pipeline_.get(), band_bindings, band_constants,
                                                    band_dispatcher);
                                // Flat 1-D Mat: ncnn writes total() elements, and a
                                // plain Mat(w, ptr, 4u) reports total() == cstep
                                // (w rounded up to 16 bytes), which writes up to 3
                                // elements past the caller's band buffer.
                                const size_t band_elems =
                                    static_cast<size_t>(rows) * static_cast<size_t>(out_width) *
                                    static_cast<size_t>(channels);
                                ncnn::Mat band_cpu = detail::flat_1d_mat(
                                    band_elems,
                                    output_data + static_cast<size_t>(row0) *
                                                      static_cast<size_t>(out_width) *
                                                      static_cast<size_t>(channels));
                                // Download only this band's valid prefix: the slot is sized
                                // for max_band_rows, and a capacity-vs-band shape mismatch makes
                                // record_clone reallocate the destination, silently losing the
                                // whole band.
                                cmd.record_clone(
                                    detail::flat_1d_vkmat_prefix(slot.acc, band_elems),
                                    band_cpu, opt);
                                slot.band = -1;  // released: the ring may reuse it
                            }
                        }
                    }

                    int submit_ret = cmd.submit_and_wait();
                    if (submit_ret != 0) {
                        return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret)});
                    }

                    for (size_t i = pass_cursor; i < chunk_end; ++i) {
                        size_t r_idx = p_indices[i];
                        const auto& region = regions[r_idx];
                        progress.completed_tiles++;
                        progress.current_tile_x = region.x;
                        progress.current_tile_y = region.y;
                        if (progress_callback) {
                            progress_callback(progress);
                        }
                    }

                    pass_cursor = chunk_end;
                }
            }

            if (full_image_accumulator) {
                // Whole-image finalize, as the pre-band implementation did:
                // all four passes contributed above, so normalize once and
                // download the full output in one clone.
                ncnn::VkCompute finalize_cmd(vkdev_);
                std::vector<ncnn::VkMat> normalize_bindings(2);
                normalize_bindings[0] = full_acc;
                normalize_bindings[1] = full_weight;
                std::vector<ncnn::vk_constant_type> normalize_constants(2);
                normalize_constants[0].i = static_cast<int>(out_total_pixels);
                normalize_constants[1].i = channels;
                ncnn::VkMat normalize_dispatcher;
                normalize_dispatcher.w = static_cast<int>(out_total_pixels);
                normalize_dispatcher.h = 1;
                normalize_dispatcher.c = channels;
                finalize_cmd.record_pipeline(normalize_output_pipeline_.get(), normalize_bindings,
                                             normalize_constants, normalize_dispatcher);
                // Flat 1-D Mat: ncnn writes total() elements, and a plain
                // Mat(w, ptr, 4u) reports total() == cstep (w rounded up to
                // 16 bytes), which writes up to 3 elements past the output
                // buffer.
                ncnn::Mat out_cpu = detail::flat_1d_mat(out_total, output_data);
                finalize_cmd.record_clone(full_acc, out_cpu, opt);
                if (out_cpu.data != static_cast<void*>(output_data)) {
                    return std::unexpected(EngineError{215,
                        "Vulkan output staging replaced the caller's buffer"});
                }
                int finalize_ret = finalize_cmd.submit_and_wait();
                if (finalize_ret != 0) {
                    return std::unexpected(EngineError{214, std::format("Vulkan normalize/download failed (error {})", finalize_ret)});
                }
            }
        } else {
            const size_t tiles_per_cmd = static_cast<size_t>(std::max(1, config.batch_size));
            struct BatchWork {
                size_t begin = 0;
                size_t end = 0;
                std::vector<std::vector<float>> input_buffers;
            };

            auto build_batch = [&](size_t start_idx) -> std::optional<BatchWork> {
                if (start_idx >= regions.size() || cancel_flag) {
                    return std::nullopt;
                }

                BatchWork batch;
                batch.begin = start_idx;
                batch.end = std::min(regions.size(), start_idx + tiles_per_cmd);
                batch.input_buffers.reserve(batch.end - batch.begin);

                for (size_t i = batch.begin; i < batch.end; ++i) {
                    const auto& region = regions[i];
                    const TilePadInfo pad_info = compute_pad(region);
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(channels);
                    if (tile_in_total == 0) {
                        return std::nullopt;
                    }

                    // Net input: blend-space tile grown by model_prepadding_,
                    // replicate (clamp) at the image border like the GPU
                    // crop shader; mirror everywhere else, as before.
                    const bool replicate = model_prepadding_ > 0;
                    std::vector<float> tile_input(
                        static_cast<size_t>(pad_info.net_in_w) *
                        static_cast<size_t>(pad_info.net_in_h) * static_cast<size_t>(channels));
                    for (int y = 0; y < pad_info.net_in_h; ++y) {
                        int src_y = pad_info.net_tile_y + y;
                        src_y = replicate ? std::clamp(src_y, 0, input_height - 1)
                                          : (input_height - 1) - std::abs(std::abs(src_y) - (input_height - 1));
                        for (int x = 0; x < pad_info.net_in_w; ++x) {
                            int src_x = pad_info.net_tile_x + x;
                            src_x = replicate ? std::clamp(src_x, 0, input_width - 1)
                                              : (input_width - 1) - std::abs(std::abs(src_x) - (input_width - 1));
                            const size_t src_idx =
                                (static_cast<size_t>(src_y) * static_cast<size_t>(input_width) +
                                 static_cast<size_t>(src_x)) *
                                static_cast<size_t>(channels);
                            const size_t dst_idx =
                                (static_cast<size_t>(y) * static_cast<size_t>(pad_info.net_in_w) +
                                 static_cast<size_t>(x)) *
                                static_cast<size_t>(channels);
                            std::memcpy(
                                tile_input.data() + dst_idx,
                                input_data + src_idx,
                                static_cast<size_t>(channels) * sizeof(float)
                            );
                        }
                    }
                    batch.input_buffers.emplace_back(std::move(tile_input));
                }

                return batch;
            };

            struct BatchPrefetch {
                std::optional<BatchWork> result;
                std::exception_ptr exc;
                std::jthread thread;
            };

            auto current_batch = build_batch(0);
            while (current_batch.has_value()) {
                BatchPrefetch next_batch;
                if (current_batch->end < regions.size()) {
                    size_t next_start = current_batch->end;
                    next_batch.thread = std::jthread([&, next_start]() {
                        try {
                            next_batch.result = build_batch(next_start);
                        } catch (...) {
                            next_batch.exc = std::current_exception();
                        }
                    });
                }

                ncnn::VkCompute cmd(vkdev_);
                std::vector<ncnn::VkMat> batch_keepalive;
                batch_keepalive.reserve(current_batch->input_buffers.size() * 3);
                for (size_t idx = 0; idx < current_batch->input_buffers.size(); ++idx) {
                    const size_t region_idx = current_batch->begin + idx;
                    const auto& region = regions[region_idx];
                    const TilePadInfo pad_info = compute_pad(region);
                    const int tile_in_w = pad_info.in_w;
                    const int tile_in_h = pad_info.in_h;
                    const size_t tile_in_total =
                        static_cast<size_t>(tile_in_w) * static_cast<size_t>(tile_in_h) *
                        static_cast<size_t>(channels);
                    if (tile_in_total == 0) {
                        return std::unexpected(EngineError{206, "Invalid tile dimensions"});
                    }

                    // Net input: blend-space tile grown by model_prepadding_.
                    const size_t net_in_total =
                        static_cast<size_t>(pad_info.net_in_w) *
                        static_cast<size_t>(pad_info.net_in_h) * static_cast<size_t>(channels);
                    ncnn::VkMat in_gpu_hwc;
                    if (!detail::stage_raw_input(cmd, staging_vkallocator,
                                         current_batch->input_buffers[idx].data(),
                                         net_in_total * sizeof(float), 4u,
                                         opt, in_gpu_hwc, batch_keepalive)) {
                        return std::unexpected(EngineError{210, "Vulkan input upload failed (staging)"});
                    }

                    ncnn::VkMat in_gpu_chw;
                    in_gpu_chw.create(pad_info.net_in_w, pad_info.net_in_h, channels, in_elemsize, 1, blob_vkallocator);
                    if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, "tile net input")) {
                        return std::unexpected(*oom);
                    }

                    std::vector<ncnn::VkMat> pre_bindings(2);
                    pre_bindings[0] = in_gpu_hwc;
                    pre_bindings[1] = in_gpu_chw;

                    std::vector<ncnn::vk_constant_type> pre_constants(4);
                    pre_constants[0].i = pad_info.net_in_w;
                    pre_constants[1].i = pad_info.net_in_h;
                    pre_constants[2].i = channels;
                    pre_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

                    ncnn::VkMat pre_dispatcher;
                    pre_dispatcher.w = (channels * static_cast<int>(in_gpu_chw.cstep) + 1) / 2;
                    pre_dispatcher.h = 1;
                    pre_dispatcher.c = 1;
                    cmd.record_pipeline(preproc_hwc_to_chw_.get(), pre_bindings, pre_constants, pre_dispatcher);
                    auto record_result = record_tile_outputs(cmd, region, pad_info, in_gpu_chw, batch_keepalive,
                                                             tile_in_w, tile_in_h);
                    if (!record_result.has_value()) {
                        return std::unexpected(record_result.error());                    }
                    batch_keepalive.emplace_back(in_gpu_hwc);
                    // Flush bands that became final with this tile: their last
                    // intersecting region was just blended, so accumulate + weight are
                    // final. Normalize and download straight into the caller's output at
                    // the band's row offset — same shaders and math as the old
                    // full-image finalize, dispatched band-sized.
                    while (next_band_to_flush < band_count &&
                           band_geometry::is_final(band_last_region, next_band_to_flush,
                                                   static_cast<int>(region_idx))) {
                        const int b = next_band_to_flush++;
                        BandSlot& slot = band_slots[band_geometry::slot_index(b, band_ring_slots)];
                        if (slot.band != b) {
                            return std::unexpected(EngineError{206, "tile band flush before its last region"});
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
                        band_dispatcher.c = channels;
                        cmd.record_pipeline(normalize_output_pipeline_.get(), band_bindings, band_constants,
                                            band_dispatcher);
                        // Flat 1-D Mat: ncnn writes total() elements, and a
                        // plain Mat(w, ptr, 4u) reports total() == cstep
                        // (w rounded up to 16 bytes), which writes up to 3
                        // elements past the caller's band buffer.
                        const size_t band_elems =
                            static_cast<size_t>(rows) * static_cast<size_t>(out_width) *
                            static_cast<size_t>(channels);
                        ncnn::Mat band_cpu = detail::flat_1d_mat(
                            band_elems,
                            output_data + static_cast<size_t>(row0) *
                                              static_cast<size_t>(out_width) *
                                              static_cast<size_t>(channels));
                        // Download only this band's valid prefix: the slot is sized
                        // for max_band_rows, and a capacity-vs-band shape mismatch makes
                        // record_clone reallocate the destination, silently losing the
                        // whole band.
                        cmd.record_clone(
                            detail::flat_1d_vkmat_prefix(slot.acc, band_elems),
                            band_cpu, opt);
                        slot.band = -1;  // released: the ring may reuse it
                    }
                }

                int submit_ret = cmd.submit_and_wait();
                if (submit_ret != 0) {
                    return std::unexpected(EngineError{210, std::format("Vulkan submit failed (error {})", submit_ret)});
                }

                for (size_t i = current_batch->begin; i < current_batch->end; ++i) {
                    const auto& region = regions[i];
                    progress.completed_tiles++;
                    progress.current_tile_x = region.x;
                    progress.current_tile_y = region.y;
                    if (progress_callback) {
                        progress_callback(progress);
                    }
                }

                if (next_batch.thread.joinable()) {
                    next_batch.thread.join();
                    if (next_batch.exc) {
                        std::rethrow_exception(next_batch.exc);
                    }
                    current_batch = std::move(next_batch.result);
                } else {
                    current_batch = std::nullopt;
                }
            }
        }

        // Defensive tail: flush any band the scheduling loops could not reach
        // (only reachable when the layout produced no tiles; on a normal run
        // the last tile flushed the final band inside its own submit). Same
        // math as the in-loop flush.
        if (!full_image_accumulator && next_band_to_flush < band_count) {
            ncnn::VkCompute cmd(vkdev_);
            while (next_band_to_flush < band_count) {
                const int b = next_band_to_flush++;
                BandSlot& slot = band_slots[static_cast<size_t>(b) % band_ring_slots];
                if (slot.band != b) {
                    return std::unexpected(EngineError{206, "tile band tail flush before its last region"});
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
                band_dispatcher.c = channels;
                cmd.record_pipeline(normalize_output_pipeline_.get(), band_bindings, band_constants,
                                    band_dispatcher);
                // Flat 1-D Mat: ncnn writes total() elements, and a plain
                // Mat(w, ptr, 4u) reports total() == cstep (w rounded up to
                // 16 bytes), which writes up to 3 elements past the caller's
                // band buffer.
                const size_t band_elems =
                    static_cast<size_t>(rows) * static_cast<size_t>(out_width) *
                    static_cast<size_t>(channels);
                ncnn::Mat band_cpu = detail::flat_1d_mat(
                    band_elems,
                    output_data + static_cast<size_t>(row0) * static_cast<size_t>(out_width) *
                                      static_cast<size_t>(channels));
                // Download only this band's valid prefix: the slot is sized
                // for max_band_rows, and a capacity-vs-band shape mismatch makes
                // record_clone reallocate the destination, silently losing the
                // whole band.
                cmd.record_clone(
                    detail::flat_1d_vkmat_prefix(slot.acc, band_elems),
                    band_cpu, opt);
                slot.band = -1;  // released: the ring may reuse it
            }
            int submit_ret = cmd.submit_and_wait();
            if (submit_ret != 0) {
                return std::unexpected(EngineError{214, std::format("Vulkan normalize/download failed (error {})", submit_ret)});
            }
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
