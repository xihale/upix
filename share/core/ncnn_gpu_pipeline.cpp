// Shared Vulkan staging/budget helpers and whole-image Vulkan GPU layout path.
// Split into ncnn_gpu_pipeline_{queue,float,u8,init}.cpp for readability; the
// function bodies are preserved from the pre-split implementation.

#include "engine.hpp"
#include "gpu_retry.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#endif
#include "tile_types.hpp"
#include "tta.hpp"
#include "utils/logger.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <expected>

namespace upix {

namespace detail {

TilePadInfo compute_tile_pad(const TileRegion& region,
                             int input_width,
                             int input_height,
                             int overlap,
                             int scale_factor,
                             int model_prepadding) {
    TilePadInfo info;
    const int rx = static_cast<int>(region.x);
    const int ry = static_cast<int>(region.y);
    const int rw = static_cast<int>(region.width);
    const int rh = static_cast<int>(region.height);
    const int pad = std::max(0, overlap);
    const int align = (scale_factor == 2 || scale_factor == 4) ? 2 : 4;

    info.pad_left = (rx == 0) ? pad : 0;
    info.pad_top = (ry == 0) ? pad : 0;
    info.pad_right = (rx + rw >= input_width) ? pad : 0;
    info.pad_bottom = (ry + rh >= input_height) ? pad : 0;

    int tile_in_w = rw + info.pad_left + info.pad_right;
    int tile_in_h = rh + info.pad_top + info.pad_bottom;

    if (align > 1) {
        const int aligned_w = (tile_in_w + align - 1) / align * align;
        const int aligned_h = (tile_in_h + align - 1) / align * align;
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
    const int prepad = model_prepadding;
    info.net_in_w = tile_in_w + 2 * prepad;
    info.net_in_h = tile_in_h + 2 * prepad;
    info.net_tile_x = info.tile_x - prepad;
    info.net_tile_y = info.tile_y - prepad;
    return info;
}

std::array<std::vector<size_t>, 4> partition_disjoint_tile_passes(
    const std::vector<TileRegion>& regions, const TileConfig& config) {
    const int tile_step = std::max(1, config.tile_size - config.overlap);
    std::array<std::vector<size_t>, 4> pass_indices;
    if (config.overlap > 0) {
        for (size_t i = 0; i < regions.size(); ++i) {
            const int gx = static_cast<int>(regions[i].x) / tile_step;
            const int gy = static_cast<int>(regions[i].y) / tile_step;
            pass_indices[static_cast<size_t>(((gy & 1) << 1) | (gx & 1))].push_back(i);
        }
    } else {
        pass_indices[0].reserve(regions.size());
        for (size_t i = 0; i < regions.size(); ++i) pass_indices[0].push_back(i);
    }
    return pass_indices;
}

bool should_use_direct_staging_shaders_from(int device_type, bool has_unified_memory,
                                            const char* env_value_or_null) noexcept {
    if (env_value_or_null != nullptr && env_value_or_null[0] != '\0') {
        if (env_value_or_null[0] == '0' && env_value_or_null[1] == '\0') {
            return false;
        }
        if (env_value_or_null[0] == '1' && env_value_or_null[1] == '\0') {
            return true;
        }
    }
    return device_type == 1 && has_unified_memory;
}

#if NCNN_VULKAN
NetIoIndexes resolve_net_io_indexes(const ncnn::Net& net) {
    NetIoIndexes io;
    if (!net.input_indexes().empty()) {
        io.input_idx = net.input_indexes()[0];
    }
    if (!net.output_indexes().empty()) {
        io.output_idx = net.output_indexes()[0];
    }
    return io;
}

auto extract_and_unpack_tile(ncnn::Net& net, ncnn::VulkanDevice* vkdev, ncnn::VkCompute& cmd,
                             ncnn::VkAllocator* blob_vkallocator, ncnn::VkAllocator* staging_vkallocator,
                             const ncnn::Option& opt, const NetIoIndexes& io, const ncnn::VkMat& in_gpu_chw,
                             int expected_w, int expected_h, int expected_c,
                             const ExtractUnpackOptions& options) -> std::expected<ncnn::VkMat, EngineError> {
    ncnn::Extractor ex = net.create_extractor();
    ex.set_light_mode(true);
    ex.set_blob_vkallocator(blob_vkallocator);
    ex.set_workspace_vkallocator(blob_vkallocator);
    ex.set_staging_vkallocator(staging_vkallocator);

    int ret = 0;
    if (io.input_idx >= 0) {
        ret = ex.input(io.input_idx, in_gpu_chw);
    } else {
        ret = ex.input("data", in_gpu_chw);
    }
    if (ret != 0) {
        return std::unexpected(EngineError{
            options.input_error_code, std::format("Failed to set Vulkan input (error {})", ret)});
    }

    if (options.cancel_flag != nullptr && options.cancel_flag->load()) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

    ncnn::VkMat out_gpu;
    if (io.output_idx >= 0) {
        ret = ex.extract(io.output_idx, out_gpu, cmd);
    } else {
        ret = ex.extract("output", out_gpu, cmd);
        if (ret != 0) {
            ret = ex.extract("out", out_gpu, cmd);
            if (ret != 0) {
                return std::unexpected(EngineError{
                    options.extract_error_code,
                    std::format("Failed to extract Vulkan output (error {})", ret)});
            }
        }
    }

    if (options.cancel_flag != nullptr && options.cancel_flag->load()) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

    if (out_gpu.data != nullptr && out_gpu.elempack != 1) {
        ncnn::VkMat out_unpacked;
        vkdev->convert_packing(out_gpu, out_unpacked, 1, cmd, opt);
        if (out_unpacked.data == nullptr) {
            // The packing utility shader can fail (allocation refused,
            // unsupported pack). Without this check the successfully
            // extracted blob was overwritten by the empty destination,
            // and the shape check below then reported a bogus "out of
            // GPU memory" for a failure that is not OOM.
            return std::unexpected(EngineError{
                options.unpack_error_code, options.unpack_error_message});
        }
        if (options.unpack_keepalive != nullptr) {
            options.unpack_keepalive->push_back(std::move(out_gpu));
        }
        out_gpu = std::move(out_unpacked);
    }

    if (out_gpu.w != expected_w || out_gpu.h != expected_h || out_gpu.c != expected_c) {
        if (auto oom = empty_gpu_output_error(out_gpu.w, out_gpu.h, out_gpu.c)) {
            return std::unexpected(*oom);
        }
        return std::unexpected(EngineError{options.shape_error_code,
            std::format("Vulkan output shape mismatch (got {}x{}x{}, want {}x{}x{})",
                        out_gpu.w, out_gpu.h, out_gpu.c, expected_w, expected_h, expected_c)});
    }

    return out_gpu;
}

void record_clear_acc_weight(ncnn::VkCompute& cmd,
                             const ncnn::Pipeline* clear_pipeline,
                             const ncnn::VkMat& acc,
                             int acc_elems,
                             const ncnn::VkMat& weight,
                             int weight_elems) {
    // ncnn::VkCompute uses an opaque deferred recorder without a raw
    // vkCmdFillBuffer API; use the fused kClearComp fallback to zero both
    // acc and weight in a single 4-wide compute dispatch.
    const int acc_groups = (acc_elems > 0) ? (acc_elems + 3) / 4 : 0;
    const int weight_groups = (weight_elems > 0) ? (weight_elems + 3) / 4 : 0;
    const int dispatch_w = std::max(acc_groups, weight_groups);
    if (dispatch_w <= 0) {
        return;
    }

    std::vector<ncnn::VkMat> bindings(2);
    bindings[0] = acc;
    bindings[1] = weight;

    std::vector<ncnn::vk_constant_type> constants(2);
    constants[0].i = acc_elems;
    constants[1].i = weight_elems;

    ncnn::VkMat dispatcher{};
    dispatcher.w = dispatch_w;
    dispatcher.h = 1;
    dispatcher.c = 1;
    cmd.record_pipeline(clear_pipeline, bindings, constants, dispatcher);
}

void record_crop_to_chw(ncnn::VkCompute& cmd, const ncnn::Pipeline* crop_pipeline, const ncnn::VkMat& in_gpu_full,
                        const ncnn::VkMat& in_gpu_chw, int input_width, int input_height, int channels,
                        const TilePadInfo& pad_info, bool border_replicate, int transform_id, int src_channels) {
    const int t = transform_id & 7;
    const int effective_src_channels = (src_channels > 0) ? src_channels : channels;
    const auto [dst_w, dst_h] = tta::transformed_dims(t, pad_info.net_in_w, pad_info.net_in_h);

    std::vector<ncnn::VkMat> pre_bindings(2);
    pre_bindings[0] = in_gpu_full;
    pre_bindings[1] = in_gpu_chw;

    std::vector<ncnn::vk_constant_type> pre_constants(11);
    pre_constants[0].i = input_width;
    pre_constants[1].i = input_height;
    pre_constants[2].i = channels;
    pre_constants[3].i = pad_info.net_tile_x;
    pre_constants[4].i = pad_info.net_tile_y;
    pre_constants[5].i = pad_info.net_in_w;
    pre_constants[6].i = pad_info.net_in_h;
    pre_constants[7].i = static_cast<int>(in_gpu_chw.cstep);
    pre_constants[8].i = border_replicate ? 1 : 0;
    pre_constants[9].i = t;
    pre_constants[10].i = effective_src_channels;

    const bool use_tiled_transpose = ((t & 1) != 0) && ((dst_w & 1) == 0) && (channels <= 4);
    ncnn::VkMat pre_dispatcher;
    if (use_tiled_transpose) {
        // 32x32 shared-memory tiled transpose with local_size = (32, 8, 1).
        pre_dispatcher.w = dst_w;
        pre_dispatcher.h = ((dst_h + 31) / 32) * 8;
    } else {
        pre_dispatcher.w = (dst_w + 1) / 2;
        pre_dispatcher.h = dst_h;
    }
    pre_dispatcher.c = 1;
    cmd.record_pipeline(crop_pipeline, pre_bindings, pre_constants, pre_dispatcher);
}

void record_normalize_quantize_by_weight(ncnn::VkCompute& cmd, const ncnn::Pipeline* normalize_quantize_pipeline,
                                         const ncnn::VkMat& acc, const ncnn::VkMat& weight, const ncnn::VkMat& out_u8,
                                         int total_pixels, int channels, int out_channels) {
    const int effective_out_channels = (out_channels > 0) ? out_channels : channels;

    std::vector<ncnn::VkMat> bindings(3);
    bindings[0] = acc;
    bindings[1] = weight;
    bindings[2] = out_u8;

    std::vector<ncnn::vk_constant_type> constants(3);
    constants[0].i = total_pixels;
    constants[1].i = channels;
    constants[2].i = effective_out_channels;

    // RGB fast path (channels == 3, out_ch in {3, 4}) covers 1024 pixels per
    // 256-thread workgroup -> dispatch (total_pixels + 3) / 4.
    // RGBA fast path (channels == 4, out_ch == 4) covers 256 pixels per
    // 256-thread workgroup -> dispatch total_pixels, which equals
    // (total_pixels * effective_out_channels + 3) / 4.
    ncnn::VkMat dispatcher;
    dispatcher.w = (channels == 3 && (effective_out_channels == 3 || effective_out_channels == 4))
                       ? ((total_pixels + 3) / 4)
                       : ((total_pixels * effective_out_channels + 3) / 4);
    dispatcher.h = 1;
    dispatcher.c = 1;
    cmd.record_pipeline(normalize_quantize_pipeline, bindings, constants, dispatcher);
}

void record_hwc_to_chw(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* hwc_to_chw_pipeline,
                       const ncnn::VkMat& in_gpu_hwc,
                       const ncnn::VkMat& in_gpu_chw,
                       int width,
                       int height,
                       int channels) {
    std::vector<ncnn::VkMat> pre_bindings(2);
    pre_bindings[0] = in_gpu_hwc;
    pre_bindings[1] = in_gpu_chw;

    std::vector<ncnn::vk_constant_type> pre_constants(4);
    pre_constants[0].i = width;
    pre_constants[1].i = height;
    pre_constants[2].i = channels;
    pre_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

    ncnn::VkMat pre_dispatcher;
    pre_dispatcher.w = (width * height + 1) / 2;
    pre_dispatcher.h = 1;
    pre_dispatcher.c = 1;
    cmd.record_pipeline(hwc_to_chw_pipeline, pre_bindings, pre_constants, pre_dispatcher);
}

void record_hwc_u8_to_chw(ncnn::VkCompute& cmd,
                          const ncnn::Pipeline* hwc_u8_to_chw_pipeline,
                          const ncnn::VkMat& in_gpu_hwc_u8,
                          const ncnn::VkMat& in_gpu_chw,
                          int width,
                          int height,
                          int channels) {
    std::vector<ncnn::VkMat> pre_bindings(2);
    pre_bindings[0] = in_gpu_hwc_u8;
    pre_bindings[1] = in_gpu_chw;

    std::vector<ncnn::vk_constant_type> pre_constants(4);
    pre_constants[0].i = width;
    pre_constants[1].i = height;
    pre_constants[2].i = channels;
    pre_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

    ncnn::VkMat pre_dispatcher;
    pre_dispatcher.w = (channels == 3) ? (width * height + 3) / 4 : (width * height + 1) / 2;
    pre_dispatcher.h = 1;
    pre_dispatcher.c = 1;
    cmd.record_pipeline(hwc_u8_to_chw_pipeline, pre_bindings, pre_constants, pre_dispatcher);
}

void record_chw_to_hwc(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* chw_to_hwc_pipeline,
                       const ncnn::VkMat& in_gpu_chw,
                       const ncnn::VkMat& out_gpu_hwc,
                       int width,
                       int height,
                       int channels) {
    std::vector<ncnn::VkMat> post_bindings(2);
    post_bindings[0] = in_gpu_chw;
    post_bindings[1] = out_gpu_hwc;

    std::vector<ncnn::vk_constant_type> post_constants(4);
    post_constants[0].i = width;
    post_constants[1].i = height;
    post_constants[2].i = channels;
    post_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

    ncnn::VkMat post_dispatcher;
    post_dispatcher.w = (width * height + 1) / 2;
    post_dispatcher.h = 1;
    post_dispatcher.c = 1;
    cmd.record_pipeline(chw_to_hwc_pipeline, post_bindings, post_constants, post_dispatcher);
}

void record_chw_to_hwc_u8(ncnn::VkCompute& cmd,
                          const ncnn::Pipeline* chw_to_hwc_u8_pipeline,
                          const ncnn::VkMat& in_gpu_chw,
                          const ncnn::VkMat& out_gpu_hwc_u8,
                          int width,
                          int height,
                          int channels) {
    std::vector<ncnn::VkMat> post_bindings(2);
    post_bindings[0] = in_gpu_chw;
    post_bindings[1] = out_gpu_hwc_u8;

    std::vector<ncnn::vk_constant_type> post_constants(4);
    post_constants[0].i = width;
    post_constants[1].i = height;
    post_constants[2].i = channels;
    post_constants[3].i = static_cast<int>(in_gpu_chw.cstep);

    ncnn::VkMat post_dispatcher;
    post_dispatcher.w =
        (channels == 3) ? (width * height + 3) / 4 : (width * height * channels + 3) / 4;
    post_dispatcher.h = 1;
    post_dispatcher.c = 1;
    cmd.record_pipeline(chw_to_hwc_u8_pipeline, post_bindings, post_constants, post_dispatcher);
}

void record_blend_tile(ncnn::VkCompute& cmd,
                       const ncnn::Pipeline* blend_pipeline,
                       const ncnn::VkMat& out_gpu,
                       const ncnn::VkMat& acc,
                       const ncnn::VkMat& weight,
                       const BlendTileParams& params) {
    const int y_start = std::max(0, params.clip_y0 - params.out_y);
    const int y_end = std::min(params.tile_out_inner_h, params.clip_y1 - params.out_y);
    const int clipped_h = y_end - y_start;
    if (clipped_h <= 0) {
        return;
    }

    std::vector<ncnn::VkMat> blend_bindings(3);
    blend_bindings[0] = out_gpu;
    blend_bindings[1] = acc;
    blend_bindings[2] = weight;

    std::vector<ncnn::vk_constant_type> blend_constants(18);
    blend_constants[0].i = params.tile_out_inner_w;
    blend_constants[1].i = params.tile_out_inner_h;
    blend_constants[2].i = params.channels;
    blend_constants[3].i = params.out_width;
    blend_constants[4].i = params.out_height;
    blend_constants[5].i = params.out_x;
    blend_constants[6].i = params.out_y;
    blend_constants[7].i = params.overlap_scaled;
    blend_constants[8].i = params.tile_out_full_w;
    blend_constants[9].i = params.tile_out_full_h;
    blend_constants[10].i = params.src_offset_x;
    blend_constants[11].i = params.src_offset_y;
    blend_constants[12].i = static_cast<int>(out_gpu.cstep);
    blend_constants[13].i = params.dst_row0;
    blend_constants[14].i = y_start;
    blend_constants[15].i = clipped_h;
    blend_constants[16].i = params.transform_id & 7;
    blend_constants[17].f = params.weight_scale;

    ncnn::VkMat blend_dispatcher;
    blend_dispatcher.w = (params.tile_out_inner_w + 1) / 2;
    blend_dispatcher.h = clipped_h;
    blend_dispatcher.c = 1;
    cmd.record_pipeline(blend_pipeline, blend_bindings, blend_constants, blend_dispatcher);
}

auto allocate_tta_tile_acc(int tile_out_inner_w, int tile_out_inner_h, int channels,
                           ncnn::VkAllocator* blob_vkallocator) -> std::expected<ncnn::VkMat, EngineError> {
    if (tile_out_inner_w <= 0 || tile_out_inner_h <= 0 || channels <= 0) {
        return std::unexpected(EngineError{206, "Invalid TTA tile accumulator dimensions"});
    }
    // Round width up to even so every row starts on a whole uint32 word
    // boundary in CHW fp16-as-u32-words layout, avoiding cross-row word
    // splitting in both kAccumulateTtaTileComp and kBlendTileComp.
    const int acc_w = (tile_out_inner_w + 1) & ~1;
    ncnn::VkMat acc;
    acc.create(acc_w, tile_out_inner_h, channels, 2u, 1, blob_vkallocator);
    if (auto oom = check_vkmat_allocated(acc, "TTA tile scratch accumulator")) {
        return std::unexpected(*oom);
    }
    return acc;
}

void record_accumulate_tta_tile(ncnn::VkCompute& cmd, const ncnn::Pipeline* accumulate_pipeline,
                                const ncnn::VkMat& out_gpu, const ncnn::VkMat& tta_tile_acc,
                                const BlendTileParams& params, int transform_id, bool accumulate, float scale) {
    const int t = transform_id & 7;
    std::vector<ncnn::VkMat> acc_bindings(2);
    acc_bindings[0] = out_gpu;
    acc_bindings[1] = tta_tile_acc;

    std::vector<ncnn::vk_constant_type> acc_constants(13);
    acc_constants[0].i = params.tile_out_inner_w;
    acc_constants[1].i = params.tile_out_inner_h;
    acc_constants[2].i = tta_tile_acc.w;
    acc_constants[3].i = params.channels;
    acc_constants[4].i = params.tile_out_full_w;
    acc_constants[5].i = params.tile_out_full_h;
    acc_constants[6].i = params.src_offset_x;
    acc_constants[7].i = params.src_offset_y;
    acc_constants[8].i = static_cast<int>(out_gpu.cstep);
    acc_constants[9].i = static_cast<int>(tta_tile_acc.cstep);
    acc_constants[10].i = t;
    acc_constants[11].i = accumulate ? 1 : 0;
    acc_constants[12].f = scale;

    ncnn::VkMat acc_dispatcher;
    if ((t & 1) != 0) {
        // 32x32 shared-memory tiled transpose with local_size = (32, 8, 1).
        acc_dispatcher.w = params.tile_out_inner_w;
        acc_dispatcher.h = ((params.tile_out_inner_h + 31) / 32) * 8;
    } else {
        acc_dispatcher.w = (params.tile_out_inner_w + 1) / 2;
        acc_dispatcher.h = params.tile_out_inner_h;
    }
    acc_dispatcher.c = 1;
    cmd.record_pipeline(accumulate_pipeline, acc_bindings, acc_constants, acc_dispatcher);

    // ncnn does not reference-track VkBufferMemory: emit an explicit compute
    // barrier on out_gpu's sub-range before the caller releases it back to the
    // blob allocator so a subsequent TTA pass reusing that range within this
    // VkCompute cannot overwrite it before kAccumulateTtaTileComp finishes.
    if (out_gpu.data != nullptr) {
        struct VkComputeBarrierHelper : ncnn::VkCompute {
            static void emit_readwrite_barrier(ncnn::VkCompute& c, const ncnn::VkMat& mat) {
                using Fn = void (ncnn::VkCompute::*)(const ncnn::VkMat&);
                const Fn fn = &VkComputeBarrierHelper::barrier_readwrite;
                (c.*fn)(mat);
            }
        };
        out_gpu.data->access_flags = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        out_gpu.data->stage_flags = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        VkComputeBarrierHelper::emit_readwrite_barrier(cmd, out_gpu);
    }
}

auto extract_tile_for_blend(ncnn::Net& net, ncnn::VulkanDevice* vkdev, ncnn::VkCompute& cmd,
                            const VkPipelineContext& vk_ctx, const NetIoIndexes& io, const ncnn::VkMat& in_gpu_chw,
                            const TileRegion& region, const TilePadInfo& pad_info, int channels, int out_width,
                            int out_height, int overlap, int scale_factor, int transform_id, float weight_scale,
                            std::vector<ncnn::VkMat>* unpack_keepalive) -> std::expected<ExtractedTile, EngineError> {
    BlendTileParams blend_params = make_blend_tile_params(
        region, pad_info, channels, out_width, out_height, overlap, scale_factor);
    if (blend_params.tile_out_full_w <= 0 || blend_params.tile_out_full_h <= 0) {
        return std::unexpected(EngineError{206, "Invalid tile dimensions"});
    }
    blend_params.transform_id = transform_id;
    blend_params.weight_scale = weight_scale;
    const auto [expected_out_w, expected_out_h] =
        tta::transformed_dims(transform_id, blend_params.tile_out_full_w, blend_params.tile_out_full_h);
    ExtractUnpackOptions unpack_opt{};
    unpack_opt.unpack_keepalive = unpack_keepalive;
    auto out_res = extract_and_unpack_tile(net, vkdev, cmd, vk_ctx.blob, vk_ctx.staging, vk_ctx.opt, io, in_gpu_chw,
                                           expected_out_w, expected_out_h, channels, unpack_opt);
    if (!out_res.has_value()) return std::unexpected(out_res.error());
    return ExtractedTile{std::move(out_res.value()), blend_params};
}

auto allocate_tile_net_input(const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                             int scale_factor, int model_prepadding, size_t in_elemsize,
                             ncnn::VkAllocator* blob_vkallocator) -> std::expected<PreparedTile, EngineError> {
    const TilePadInfo pad_info = compute_tile_pad(
        region, input_width, input_height, overlap, scale_factor, model_prepadding);
    if (static_cast<size_t>(pad_info.in_w) * static_cast<size_t>(pad_info.in_h) * static_cast<size_t>(channels) == 0) {
        return std::unexpected(EngineError{206, "Invalid tile dimensions"});
    }
    ncnn::VkMat in_gpu_chw;
    in_gpu_chw.create(pad_info.net_in_w, pad_info.net_in_h, channels, in_elemsize, 1, blob_vkallocator);
    if (auto oom = check_vkmat_allocated(in_gpu_chw, "tile net input")) return std::unexpected(*oom);
    return PreparedTile{pad_info, std::move(in_gpu_chw)};
}

auto prepare_gpu_crop_tile(ncnn::VkCompute& cmd, const ncnn::Pipeline* crop_pipeline, const ncnn::VkMat& in_gpu_full,
                           const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                           int scale_factor, int model_prepadding, size_t in_elemsize,
                           ncnn::VkAllocator* blob_vkallocator) -> std::expected<PreparedTile, EngineError> {
    auto prep = allocate_tile_net_input(region, input_width, input_height, channels, overlap, scale_factor,
                                        model_prepadding, in_elemsize, blob_vkallocator);
    if (!prep.has_value()) return std::unexpected(prep.error());
    record_crop_to_chw(cmd, crop_pipeline, in_gpu_full, prep->in_gpu_chw, input_width, input_height, channels,
                       prep->pad_info, model_prepadding > 0);
    return prep;
}

bool should_use_direct_staging_shaders(const ncnn::GpuInfo& info) noexcept {
    const auto& mem_props = info.physicalDeviceMemoryProperties();
    constexpr VkMemoryPropertyFlags kUnifiedFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t unified_heap_index = UINT32_MAX;
    uint32_t device_local_heap_index = UINT32_MAX;
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags flags = mem_props.memoryTypes[i].propertyFlags;
        if (unified_heap_index == UINT32_MAX && (flags & kUnifiedFlags) == kUnifiedFlags) {
            unified_heap_index = mem_props.memoryTypes[i].heapIndex;
        }
        if (device_local_heap_index == UINT32_MAX && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 &&
            (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
            device_local_heap_index = mem_props.memoryTypes[i].heapIndex;
        }
    }
    bool has_unified_memory = unified_heap_index < mem_props.memoryHeapCount;
    if (has_unified_memory && device_local_heap_index < mem_props.memoryHeapCount &&
        device_local_heap_index < unified_heap_index &&
        mem_props.memoryHeaps[device_local_heap_index].size > mem_props.memoryHeaps[unified_heap_index].size) {
        has_unified_memory = false;
    }
    return should_use_direct_staging_shaders_from(info.type(), has_unified_memory,
                                                  std::getenv("UPIX_GPU_DIRECT_STAGING"));
}

// Raw upload, bypassing VkCompute::record_upload entirely. record_upload's
// delivered element type is device-dependent: discrete GPUs CPU-cast fp32 to
// fp16 (and pass u8 through), while integrated GPUs request an on-the-fly
// device cast that ncnn cannot perform for int8 (convert_packing rejects
// int8 -> fp16/fp32) and may silently skip for fp32 — so a pipeline bound to
// the "wrong" type reads mismatched bits on one device class or the other
// (the Adreno all-zero / garbage hazards). Staging the bytes ourselves with
// the same HOST_WRITE bookkeeping record_upload uses, then record_clone()
// to device memory (a plain vkCmdCopyBuffer with proper barriers) makes the
// bound buffer's contents exactly what we memcpy'd, on every device.
bool stage_raw_input_direct(ncnn::VkAllocator* staging_vkallocator, const void* bytes, size_t total_bytes,
                            size_t elemsize, ncnn::VkMat& dst) {
    if (staging_vkallocator == nullptr || bytes == nullptr || total_bytes == 0 || elemsize == 0) {
        return false;
    }
    // Round the staged payload up to a whole number of uint32 words: the
    // word-addressed custom shaders read src_data[e >> 1] / [e >> 2], and a
    // trailing partial word must stay inside both the allocation and the
    // descriptor range. The pad bytes themselves are never consumed.
    const size_t padded_bytes = (total_bytes + 3u) & ~size_t(3u);
    const int expected_w = static_cast<int>(padded_bytes / elemsize);
    const bool reuse_dst = !dst.empty() && dst.data != nullptr && dst.mapped_ptr() != nullptr && dst.dims == 1 &&
                           dst.w == expected_w && dst.elemsize == elemsize && dst.elempack == 1 &&
                           dst.allocator == staging_vkallocator && (dst.refcount == nullptr || *dst.refcount == 1);
    if (!reuse_dst) {
        dst.release();
        dst.create(expected_w, elemsize, 1, staging_vkallocator);
        if (dst.empty() || dst.data == nullptr || dst.mapped_ptr() == nullptr) {
            return false;
        }
    }
    std::memcpy(dst.mapped_ptr(), bytes, total_bytes);
    if (padded_bytes > total_bytes) {
        std::memset(static_cast<uint8_t*>(dst.mapped_ptr()) + total_bytes, 0, padded_bytes - total_bytes);
    }
    dst.allocator->flush(dst.data);
    dst.data->access_flags = VK_ACCESS_HOST_WRITE_BIT;
    dst.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
    return true;
}

bool stage_u8_input_direct(ncnn::VkAllocator* staging_vkallocator, const uint8_t* bytes, size_t total,
                           ncnn::VkMat& dst) {
    return stage_raw_input_direct(staging_vkallocator, bytes, total, 1u, dst);
}

bool stage_raw_input(ncnn::VkCompute& cmd, ncnn::VkAllocator* staging_vkallocator, const void* bytes,
                     size_t total_bytes, size_t elemsize, ncnn::Option& opt, ncnn::VkMat& dst,
                     std::vector<ncnn::VkMat>& keepalive, ncnn::VkMat* reusable_staging) {
    ncnn::VkMat local_staged;
    ncnn::VkMat& staged = reusable_staging != nullptr ? *reusable_staging : local_staged;
    if (!stage_raw_input_direct(staging_vkallocator, bytes, total_bytes, elemsize, staged)) {
        return false;
    }
    const bool reuse_dst = !dst.empty() && dst.data != nullptr && dst.dims == 1 && dst.w == staged.w &&
                           dst.elemsize == elemsize && dst.elempack == 1 && dst.allocator == opt.blob_vkallocator &&
                           (dst.refcount == nullptr || *dst.refcount == 1);
    if (!reuse_dst) {
        dst = ncnn::VkMat();
    }
    cmd.record_clone(staged, dst, opt);
    if (reusable_staging == nullptr) {
        keepalive.push_back(std::move(local_staged));
    }
    return !dst.empty() && dst.data != nullptr;
}

bool stage_u8_input(ncnn::VkCompute& cmd,
                    ncnn::VkAllocator* staging_vkallocator,
                    const uint8_t* bytes,
                    size_t total,
                    ncnn::Option& opt,
                    ncnn::VkMat& dst,
                    std::vector<ncnn::VkMat>& keepalive)
{
    return stage_raw_input(cmd, staging_vkallocator, bytes, total, 1u, opt, dst, keepalive);
}

bool stage_raw_input_for_device(ncnn::VkCompute* cmd, ncnn::VkAllocator* staging_vkallocator, const void* bytes,
                                size_t total_bytes, size_t elemsize, ncnn::Option& opt, ncnn::VkMat& dst,
                                std::vector<ncnn::VkMat>* keepalive, bool use_direct_staging,
                                ncnn::VkMat* reusable_staging) {
    if (use_direct_staging) {
        return stage_raw_input_direct(staging_vkallocator, bytes, total_bytes, elemsize, dst);
    }
    if (cmd == nullptr || (reusable_staging == nullptr && keepalive == nullptr)) {
        return false;
    }
    std::vector<ncnn::VkMat> unused_keepalive;
    return stage_raw_input(*cmd, staging_vkallocator, bytes, total_bytes, elemsize, opt, dst,
                           keepalive != nullptr ? *keepalive : unused_keepalive, reusable_staging);
}

bool stage_u8_input_for_device(ncnn::VkCompute* cmd, ncnn::VkAllocator* staging_vkallocator, const uint8_t* bytes,
                               size_t total, ncnn::Option& opt, ncnn::VkMat& dst, std::vector<ncnn::VkMat>* keepalive,
                               bool use_direct_staging) {
    if (use_direct_staging) {
        return stage_u8_input_direct(staging_vkallocator, bytes, total, dst);
    }
    if (cmd == nullptr || keepalive == nullptr) {
        return false;
    }
    return stage_u8_input(*cmd, staging_vkallocator, bytes, total, opt, dst, *keepalive);
}

// Download plumbing for word-backed u8 outputs (retained for unit tests).
// record_clone only reuses a wrapped CPU Mat when dims match bit-exactly, so
// stage through a scratch and copy the logical bytes out — the copy MUST happen
// only after submit_and_wait (downloads execute inside the submit).
ncnn::Mat record_u8_download(ncnn::VkCompute& cmd, const ncnn::VkMat& gpu_u8, ncnn::Option& opt) {
    const int words = static_cast<int>(gpu_u8.total());
    ncnn::Mat tmp;
    tmp.create(words, static_cast<size_t>(4), 1);
    if (tmp.empty() || tmp.data == nullptr) {
        return tmp;
    }
    cmd.record_clone(gpu_u8, tmp, opt);
    return tmp;
}

// Record a pure device-to-staging VkMat clone for word-backed u8 outputs on
// discrete GPUs so submit_and_wait() completes on GPU fence signal without a
// synchronous CPU memcpy, and the caller reads bytes once from mapped_ptr().
auto record_u8_download_staging(ncnn::VkCompute& cmd, const ncnn::VkMat& gpu_u8, ncnn::VkAllocator* staging_vkallocator,
                                const ncnn::Option& opt, std::string_view alloc_label,
                                std::string_view map_error_message) -> std::expected<ncnn::VkMat, EngineError> {
    if (staging_vkallocator == nullptr || gpu_u8.empty() || gpu_u8.data == nullptr) {
        return std::unexpected(
            EngineError{kErrOutOfMemory, "out of GPU memory allocating " + std::string(alloc_label)});
    }
    const int words = (gpu_u8.dims == 1) ? gpu_u8.w : static_cast<int>(gpu_u8.total());
    if (words <= 0) {
        return std::unexpected(
            EngineError{kErrOutOfMemory, "out of GPU memory allocating " + std::string(alloc_label)});
    }

    ncnn::VkMat out_staging;
    out_staging.create(words, 4u, 1, staging_vkallocator);
    if (auto oom = check_vkmat_allocated(out_staging, alloc_label)) {
        return std::unexpected(*oom);
    }
    if (out_staging.mapped_ptr() == nullptr) {
        return std::unexpected(EngineError{kErrOutOfMemory, std::string(map_error_message)});
    }

    ncnn::Option opt_staging = opt;
    opt_staging.blob_vkallocator = staging_vkallocator;
    cmd.record_clone(gpu_u8, out_staging, opt_staging);
    if (auto oom = check_vkmat_allocated(out_staging, alloc_label)) {
        return std::unexpected(*oom);
    }
    if (out_staging.mapped_ptr() == nullptr) {
        return std::unexpected(EngineError{kErrOutOfMemory, std::string(map_error_message)});
    }
    return out_staging;
}

// Full-output GPU buffers shared by all tile pipelines: a float HWC
// accumulator, a float weight map, optionally the u8 output staging. They
// scale with the OUTPUT image, not the tile size — this term is what makes
// x4 on large inputs unrunnable on small heaps.
size_t full_output_gpu_bytes(size_t out_width, size_t out_height, int channels,
                             bool with_u8_staging) {
    const size_t px = out_width * out_height;
    const auto ch = static_cast<size_t>(channels);
    return px * ch * 4 + px * 4 + (with_u8_staging ? px * ch : 0);
}

// Per-tile inference working set: input tile + fp16 feature maps tiered by
// model layer_count (64ch x 16 blobs for heavy RRDB / unknown, smaller tiers
// for mid-size and compact/SPAN graphs), times the in-flight batch. Rough, on
// purpose — the runtime fallback ladder catches underestimates. For
// pre-padding models the net consumes (tile + 2*prepad)², not tile².
size_t tile_working_set_bytes(const TileConfig& config, int channels, int prepadding, size_t layer_count) {
    return tile_working_set_bytes_for_layers(config.tile_size, config.overlap, config.batch_size, channels, prepadding,
                                             layer_count);
}

// Preflight device allocations before anything big is created: refuse with a
// clean OOM error (nothing allocated yet) instead of letting VkMat::create
// silently return empty mats that later dispatch garbage.
auto check_gpu_memory_budget(const NCNNEngineImpl& engine, size_t need_bytes,
                             std::string_view what) -> std::optional<EngineError> {
    const size_t budget_mb = engine.get_device_memory_budget_mb();
    if (budget_mb == 0) return std::nullopt;  // unknown budget → let the device decide
    if (need_bytes <= budget_mb * 1024 * 1024) return std::nullopt;
    return EngineError{kErrOutOfMemory,
        std::format("out of GPU memory for {}: need ~{}MB, heap budget {}MB",
                    what, need_bytes / (1024 * 1024), budget_mb)};
}

// VkMat::create fails silently (empty mat) when the allocator refuses — turn
// that into the same OOM error so callers can fall back. Tests `data`, not
// buffer(): VkMat::buffer() dereferences data unconditionally.
auto check_vkmat_allocated(const ncnn::VkMat& mat, std::string_view what)
    -> std::optional<EngineError> {
    if (mat.data != nullptr) return std::nullopt;
    return EngineError{kErrOutOfMemory, "out of GPU memory allocating " + std::string(what)};
}

#endif
} // namespace detail

#if NCNN_VULKAN
namespace {

// Replicate-border pad an HWC interleaved float buffer by `pad` pixels.
void replicate_pad_hwc(const float* src, int w, int h, int c, int pad,
                       std::vector<float>& dst) {
    const int ow = w + 2 * pad;
    const int oh = h + 2 * pad;
    dst.resize(static_cast<size_t>(ow) * static_cast<size_t>(oh) * static_cast<size_t>(c));
    const auto w_u = static_cast<size_t>(w);
    const auto ow_u = static_cast<size_t>(ow);
    const auto c_u = static_cast<size_t>(c);
    for (int y = 0; y < oh; ++y) {
        const int sy = std::clamp(y - pad, 0, h - 1);
        for (int x = 0; x < ow; ++x) {
            const int sx = std::clamp(x - pad, 0, w - 1);
            std::memcpy(dst.data() + (static_cast<size_t>(y) * ow_u + static_cast<size_t>(x)) * c_u,
                        src + (static_cast<size_t>(sy) * w_u + static_cast<size_t>(sx)) * c_u,
                        c_u * sizeof(float));
        }
    }
}

}  // namespace

namespace detail {

struct FloatPhaseTimingStats {
    std::atomic<uint64_t> tiles{0};
    std::atomic<uint64_t> staging_ns{0};
    std::atomic<uint64_t> record_ns{0};
    std::atomic<uint64_t> fence_wait_ns{0};
    std::atomic<uint64_t> output_copy_ns{0};
    std::atomic<uint64_t> reset_ns{0};
};

struct FloatStreamSlot {
    std::unique_ptr<ncnn::VkCompute> cmd;
    ncnn::VkAllocator* blob_allocator = nullptr;
    ncnn::VkAllocator* staging_allocator = nullptr;
    bool blob_pass_active = false;
    bool staging_needs_clear = false;
    std::vector<ncnn::VkMat> staging_keepalive;
    std::vector<ncnn::VkMat> device_keepalive;
    ncnn::VkMat pending_out_staging;
    ncnn::VkMat reusable_in_staging;
    ncnn::VkMat reusable_in_hwc;
    ncnn::VkMat reusable_in_chw;
    ncnn::VkMat reusable_out_hwc;
    ncnn::VkMat reusable_out_staging;
    float* pending_output = nullptr;
    size_t pending_out_bytes = 0;
    bool pending_use_direct_staging = false;
    bool pending_dims_changed = false;
    std::vector<float> prepad_scratch;
    // Declared AFTER cmd and keepalives so ~SlotSubmitter() always joins its
    // worker thread before any VkCompute or VkMat in this slot is destroyed.
    SlotSubmitter submitter;
    bool pending = false;
    bool cleanup_pending = false;
    size_t staging_pass_bytes = 0;
    int last_width = 0;
    int last_height = 0;
    int last_channels = 0;
    bool has_last_dims = false;
};

struct FloatStreamState {
    FloatStreamSlot slots[2];
    size_t head = 0;
    size_t tail = 0;
    size_t inflight = 0;
    size_t sync_next_slot = 0;
    bool stalled = false;
    FloatPhaseTimingStats phase_timing;
};

void FloatStreamStateDeleter::operator()(FloatStreamState* ptr) const noexcept {
    delete ptr;
}

} // namespace detail

namespace {

// TEST-ONLY (default off): inject a simulated VK_ERROR_DEVICE_LOST (-4) or
// hung fence stall on slot 0 or slot 1 of the two-deep float stream. Parsed
// once per process (no per-tile getenv).
int parse_test_slot_env(const char* name) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0') {
        return -1;
    }
    if (raw[0] == '0' && raw[1] == '\0') {
        return 0;
    }
    if (raw[0] == '1' && raw[1] == '\0') {
        return 1;
    }
    return -1;
}

int test_inject_float_stream_fail_slot() {
    static const int slot = parse_test_slot_env("UPIX_TEST_INJECT_FLOAT_STREAM_FAIL");
    return slot;
}

int test_inject_float_stream_stall_slot() {
    static const int slot = parse_test_slot_env("UPIX_TEST_INJECT_FLOAT_STREAM_STALL");
    return slot;
}

bool ensure_slot_allocators(ncnn::VulkanDevice* vkdev, detail::FloatStreamSlot& slot) {
    if (vkdev == nullptr) {
        return false;
    }
    if (slot.blob_allocator == nullptr) {
        slot.blob_allocator = detail::acquire_budgeted_blob_allocator(vkdev);
    }
    if (slot.staging_allocator == nullptr) {
        slot.staging_allocator = vkdev->acquire_staging_allocator();
    }
    return slot.blob_allocator != nullptr && slot.staging_allocator != nullptr;
}

bool float_phase_timing_enabled() noexcept {
    static const bool enabled = []() {
        const char* raw = std::getenv("UPIX_GPU_FLOAT_PHASE_TIMING");
        return raw != nullptr && raw[0] == '1' && raw[1] == '\0';
    }();
    return enabled;
}

void log_and_reset_float_phase_timing(detail::FloatPhaseTimingStats& stats, const char* reason) {
    const uint64_t tiles = stats.tiles.exchange(0, std::memory_order_acq_rel);
    if (tiles == 0) {
        return;
    }
    const uint64_t staging_ns = stats.staging_ns.exchange(0, std::memory_order_acq_rel);
    const uint64_t record_ns = stats.record_ns.exchange(0, std::memory_order_acq_rel);
    const uint64_t fence_ns = stats.fence_wait_ns.exchange(0, std::memory_order_acq_rel);
    const uint64_t copy_ns = stats.output_copy_ns.exchange(0, std::memory_order_acq_rel);
    const uint64_t reset_ns = stats.reset_ns.exchange(0, std::memory_order_acq_rel);
    const double denom = static_cast<double>(tiles) * 1e6;
    LOG_INFO("Engine",
             "Vulkan float phase timing ({}, {} tiles): staging={:.3f}ms record={:.3f}ms fence_wait={:.3f}ms "
             "output_copy={:.3f}ms deferred_reset={:.3f}ms",
             reason, tiles, static_cast<double>(staging_ns) / denom, static_cast<double>(record_ns) / denom,
             static_cast<double>(fence_ns) / denom, static_cast<double>(copy_ns) / denom,
             static_cast<double>(reset_ns) / denom);
}

ncnn::VkMat take_vkmat(ncnn::VkMat& src) {
    ncnn::VkMat out = src;
    src.release();
    return out;
}

void clear_slot_reusable_staging_mats(detail::FloatStreamSlot& slot) {
    slot.reusable_in_staging = ncnn::VkMat();
    slot.reusable_out_staging = ncnn::VkMat();
}

void clear_slot_reusable_device_mats(detail::FloatStreamSlot& slot) {
    slot.reusable_in_hwc = ncnn::VkMat();
    slot.reusable_in_chw = ncnn::VkMat();
    slot.reusable_out_hwc = ncnn::VkMat();
}

void clear_slot_all_reusable_mats(detail::FloatStreamSlot& slot) {
    clear_slot_reusable_staging_mats(slot);
    clear_slot_reusable_device_mats(slot);
}

void wait_slot_cleanup_noexcept(detail::FloatStreamSlot& slot) noexcept {
    if (!slot.cleanup_pending) {
        return;
    }
    try {
        (void)slot.submitter.wait_inflight();
    } catch (...) {
    }
    slot.cleanup_pending = false;
}

void quiescent_cleanup_slot_allocators(detail::FloatStreamSlot& slot, bool force_clear_staging = false,
                                       bool force_trim_blob = false) {
    if (force_clear_staging) {
        slot.staging_needs_clear = true;
    }
    if (slot.staging_needs_clear) {
        clear_slot_reusable_staging_mats(slot);
        if (slot.staging_allocator != nullptr) {
            slot.staging_allocator->clear();
        }
        slot.staging_needs_clear = false;
    }
    if (slot.blob_pass_active && slot.blob_allocator != nullptr) {
        if (force_trim_blob || !detail::is_budgeted_blob_allocator_within_high_watermark(slot.blob_allocator)) {
            clear_slot_reusable_device_mats(slot);
            detail::end_budgeted_blob_pass(slot.blob_allocator);
            detail::trim_budgeted_blob_allocator(slot.blob_allocator);
            slot.blob_pass_active = false;
        }
    } else if (force_trim_blob) {
        clear_slot_reusable_device_mats(slot);
    }
}

void release_slot_allocators(ncnn::VulkanDevice* vkdev, detail::FloatStreamSlot& slot) {
    slot.pending_out_staging = ncnn::VkMat();
    clear_slot_all_reusable_mats(slot);
    slot.pending_output = nullptr;
    slot.pending_out_bytes = 0;
    slot.pending_use_direct_staging = false;
    slot.pending_dims_changed = false;
    slot.has_last_dims = false;
    slot.staging_keepalive.clear();
    slot.device_keepalive.clear();
    slot.cmd.reset();
    if (slot.staging_allocator != nullptr) {
        slot.staging_allocator->clear();
        if (vkdev != nullptr) {
            vkdev->reclaim_staging_allocator(slot.staging_allocator);
        }
        slot.staging_allocator = nullptr;
    }
    if (slot.blob_allocator != nullptr) {
        if (slot.blob_pass_active) {
            detail::end_budgeted_blob_pass(slot.blob_allocator);
            slot.blob_pass_active = false;
        }
        detail::trim_budgeted_blob_allocator(slot.blob_allocator);
        if (vkdev != nullptr) {
            vkdev->reclaim_blob_allocator(slot.blob_allocator);
        }
        slot.blob_allocator = nullptr;
    }
    slot.staging_needs_clear = false;
}

} // namespace

void NCNNEngineImpl::teardown_float_stream_state() {
    if (!float_stream_) {
        return;
    }
    if (!float_stream_->stalled && float_stream_->inflight > 0) {
        (void)flush_float_stream();
    }
    // If a watchdog stall occurred, abandon_stalled_float_stream already moved
    // all pending slots' VkCompute / VkMat objects to a leaked heap context,
    // detached their submitter threads, and disarmed their allocators, so
    // releasing only non-pending slots and resetting float_stream_ is safe.
    for (auto& slot : float_stream_->slots) {
        if (!slot.pending) {
            wait_slot_cleanup_noexcept(slot);
            release_slot_allocators(vkdev_, slot);
        }
    }
    if (float_phase_timing_enabled()) {
        log_and_reset_float_phase_timing(float_stream_->phase_timing, "teardown");
    }
    float_stream_.reset();
}

size_t NCNNEngineImpl::float_stream_depth() const {
    if (current_device_ == DeviceType::GPU_VULKAN && vkdev_ != nullptr && gpu_layout_pipeline_ready_) {
        return 2;
    }
    return 1;
}

const void* NCNNEngineImpl::float_stream_reusable_in_staging_ptr(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return nullptr;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    const auto& mat = slot.reusable_in_staging;
    if (mat.empty() || mat.data == nullptr) {
        return nullptr;
    }
    return mat.mapped_ptr();
}

const void* NCNNEngineImpl::float_stream_reusable_in_hwc_data(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return nullptr;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    const auto& mat = slot.reusable_in_hwc;
    if (mat.empty() || mat.data == nullptr) {
        return nullptr;
    }
    return static_cast<const void*>(mat.data);
}

const void* NCNNEngineImpl::float_stream_reusable_in_chw_data(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return nullptr;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    const auto& mat = slot.reusable_in_chw;
    if (mat.empty() || mat.data == nullptr) {
        return nullptr;
    }
    return static_cast<const void*>(mat.data);
}

const void* NCNNEngineImpl::float_stream_reusable_out_hwc_data(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return nullptr;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    const auto& mat = slot.reusable_out_hwc;
    if (mat.empty() || mat.data == nullptr) {
        return nullptr;
    }
    return static_cast<const void*>(mat.data);
}

const void* NCNNEngineImpl::float_stream_reusable_out_staging_ptr(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return nullptr;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    const auto& mat = slot.reusable_out_staging;
    if (mat.empty() || mat.data == nullptr) {
        return nullptr;
    }
    return mat.mapped_ptr();
}

bool NCNNEngineImpl::float_stream_blob_pass_active(size_t slot_idx) const noexcept {
    if (!float_stream_ || slot_idx >= 2) {
        return false;
    }
    auto& slot = float_stream_->slots[slot_idx];
    wait_slot_cleanup_noexcept(slot);
    return slot.blob_pass_active;
}

namespace {

auto check_whole_image_device_preflight(const NCNNEngineImpl& engine,
                                        bool is_mobile_gpu,
                                        int width,
                                        int height,
                                        int channels,
                                        int scale_factor) -> std::optional<EngineError> {
    size_t budget_mb = engine.get_device_memory_budget_mb();
    if (budget_mb == 0) {
        return std::nullopt;
    }
    bool clamped = false;
    if (is_mobile_gpu) {
        const size_t host_avail_mb = engine.get_memory_info().second;
        if (host_avail_mb > 0 && host_avail_mb < budget_mb) {
            budget_mb = host_avail_mb;
            clamped = true;
        }
    }
    const size_t in_total =
        static_cast<size_t>(width) * static_cast<size_t>(height) *
        static_cast<size_t>(channels);
    const size_t out_total =
        in_total * static_cast<size_t>(scale_factor) * static_cast<size_t>(scale_factor);
    const size_t device_need =
        static_cast<size_t>(width) * static_cast<size_t>(height) * 64 * 2 * 4 +
        (in_total + out_total) * 2;
    if (device_need > budget_mb * 1024 * 1024) {
        return EngineError{kErrOutOfMemory,
            std::format("out of GPU memory for whole-image Vulkan path: need ~{}MB, budget {}MB{}",
                        device_need / (1024 * 1024), budget_mb,
                        clamped ? " (clamped to host availability)" : "")};
    }
    return std::nullopt;
}

void abandon_stalled_float_stream(ncnn::VulkanDevice* vkdev, detail::FloatStreamState& stream) {
    struct StalledFloatStreamContext {
        std::vector<std::unique_ptr<ncnn::VkCompute>> cmds;
        std::vector<ncnn::VkMat> mats;
    };
    auto* leaked = new StalledFloatStreamContext();
    auto leak_mat = [leaked](ncnn::VkMat& mat) {
        if (!mat.empty()) {
            leaked->mats.push_back(std::move(mat));
        }
        mat = ncnn::VkMat();
    };
    for (auto& s : stream.slots) {
        if (s.pending || s.cleanup_pending) {
            s.pending = false;
            s.cleanup_pending = false;
            s.submitter.abandon_and_leak();
            if (s.cmd) {
                leaked->cmds.push_back(std::move(s.cmd));
            }
            leak_mat(s.pending_out_staging);
            leak_mat(s.reusable_in_staging);
            leak_mat(s.reusable_in_hwc);
            leak_mat(s.reusable_in_chw);
            leak_mat(s.reusable_out_hwc);
            leak_mat(s.reusable_out_staging);
            s.pending_output = nullptr;
            s.pending_out_bytes = 0;
            s.pending_use_direct_staging = false;
            s.pending_dims_changed = false;
            s.has_last_dims = false;
            for (auto& m : s.staging_keepalive) {
                leaked->mats.push_back(std::move(m));
            }
            for (auto& m : s.device_keepalive) {
                leaked->mats.push_back(std::move(m));
            }
            s.staging_keepalive.clear();
            s.device_keepalive.clear();
            // Abandon-and-leak policy: detached submit thread may still
            // reference buffers carved from this slot's allocators, so disarm
            // without clearing, trimming, or reclaiming them.
            s.blob_allocator = nullptr;
            s.staging_allocator = nullptr;
            s.blob_pass_active = false;
            s.staging_needs_clear = false;
        } else {
            release_slot_allocators(vkdev, s);
        }
    }
    (void)leaked;
    stream.inflight = 0;
    stream.stalled = true;
}

auto finish_deferred_slot_cleanup(ncnn::VulkanDevice* vkdev, detail::FloatStreamState& stream,
                                  detail::FloatStreamSlot& slot) -> std::expected<void, EngineError> {
    if (!slot.cleanup_pending) {
        return {};
    }
    auto wait_res = slot.submitter.wait_inflight();
    if (!wait_res.has_value()) {
        abandon_stalled_float_stream(vkdev, stream);
        return std::unexpected(wait_res.error());
    }
    slot.cleanup_pending = false;
    return {};
}

struct FloatSlotCleanupGuard {
    const NCNNEngineImpl* self = nullptr;
    void (NCNNEngineImpl::*invalidate_cache)() const = nullptr;
    detail::FloatStreamSlot* slot_ptr = nullptr;
    bool committed = false;

    ~FloatSlotCleanupGuard() {
        if (!committed) {
            slot_ptr->cmd.reset();
            slot_ptr->pending_out_staging = ncnn::VkMat();
            clear_slot_all_reusable_mats(*slot_ptr);
            slot_ptr->pending_output = nullptr;
            slot_ptr->pending_out_bytes = 0;
            slot_ptr->pending_use_direct_staging = false;
            slot_ptr->pending_dims_changed = false;
            slot_ptr->has_last_dims = false;
            slot_ptr->staging_keepalive.clear();
            slot_ptr->device_keepalive.clear();
            if (self != nullptr && invalidate_cache != nullptr) {
                (self->*invalidate_cache)();
            }
            quiescent_cleanup_slot_allocators(*slot_ptr, /*force_clear_staging=*/true, /*force_trim_blob=*/true);
        }
    }
};

} // namespace

namespace detail {

struct WholeImageRecordConfig {
    bool async_mode = false;
    int input_stage_error_code = 14;
    const char* input_stage_error_message = "Vulkan input upload failed (staging)";
    int unpack_error_code = 211;
    const char* unpack_error_message = "Vulkan output unpacking failed";
    const char* net_input_label = "whole-image net input";
    const char* output_staging_label = "whole-image output staging";
    const char* output_map_error_message = "out of GPU memory mapping whole-image output staging";
};

} // namespace detail

auto NCNNEngineImpl::record_whole_image_vulkan_layout(
    detail::FloatStreamSlot& slot, const float* input, float* output, int width, int height, int channels,
    const std::atomic<bool>& cancel_flag,
    const detail::WholeImageRecordConfig& config) -> std::expected<detail::RecordedWholeImagePass, EngineError> {
    if (auto oom = check_whole_image_device_preflight(
            *this, is_mobile_gpu_, width, height, channels, scale_factor_)) {
        invalidate_heap_budget_cache();
        return std::unexpected(*oom);
    }

    const int pad = model_prepadding_;
    const bool use_gpu_prepad =
        (pad > 0) && gpu_crop_pipeline_ready_ && preproc_hwc_crop_to_chw_ != nullptr;
    const int net_in_w = width + 2 * pad;
    const int net_in_h = height + 2 * pad;
    const int out_width = width * scale_factor_;
    const int out_height = height * scale_factor_;
    const size_t stage_total = use_gpu_prepad
        ? static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels)
        : static_cast<size_t>(net_in_w) * static_cast<size_t>(net_in_h) * static_cast<size_t>(channels);
    const size_t net_in_total =
        static_cast<size_t>(net_in_w) * static_cast<size_t>(net_in_h) * static_cast<size_t>(channels);
    const size_t out_total =
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) * static_cast<size_t>(channels);
    if (net_in_total > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        out_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::unexpected(EngineError{13, "Image too large for Vulkan layout path"});
    }

    const float* stage_input = input;
    if (pad > 0 && !use_gpu_prepad) {
        replicate_pad_hwc(input, width, height, channels, pad, slot.prepad_scratch);
        stage_input = slot.prepad_scratch.data();
    }

    if (!ensure_slot_allocators(vkdev_, slot)) {
        return std::unexpected(EngineError{kErrOutOfMemory, "Failed to acquire Vulkan allocators"});
    }
    const bool dims_changed = slot.has_last_dims && (slot.last_width != width || slot.last_height != height ||
                                                     slot.last_channels != channels);
    if (dims_changed) {
        quiescent_cleanup_slot_allocators(slot, /*force_clear_staging=*/true, /*force_trim_blob=*/true);
        slot.has_last_dims = false;
    }
    if (!slot.blob_pass_active) {
        detail::begin_budgeted_blob_pass(slot.blob_allocator);
        slot.blob_pass_active = true;
    }

    ncnn::Option opt = net_->opt;
    opt.blob_vkallocator = slot.blob_allocator;
    opt.workspace_vkallocator = slot.blob_allocator;
    opt.staging_vkallocator = slot.staging_allocator;

    if (!slot.cmd) {
        slot.cmd = std::make_unique<ncnn::VkCompute>(vkdev_);
    }
    slot.pending_out_staging = ncnn::VkMat();
    slot.pending_output = nullptr;
    slot.pending_out_bytes = 0;
    slot.pending_use_direct_staging = false;
    slot.pending_dims_changed = false;
    slot.staging_keepalive.clear();
    slot.device_keepalive.clear();
    slot.staging_pass_bytes = (stage_total + out_total) * sizeof(float);

    FloatSlotCleanupGuard record_cleanup{this, &NCNNEngineImpl::invalidate_heap_budget_cache, &slot};

    const bool use_direct_staging = detail::should_use_direct_staging_shaders(vkdev_->info);
    const bool phase_timing = float_phase_timing_enabled();
    const auto stage_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    ncnn::VkCompute& cmd = *slot.cmd;
    ncnn::VkMat in_hwc = use_direct_staging ? take_vkmat(slot.reusable_in_staging) : take_vkmat(slot.reusable_in_hwc);
    const bool staged_in = detail::stage_raw_input_for_device(
        &cmd, slot.staging_allocator, stage_input, stage_total * sizeof(float), 4u, opt, in_hwc,
        &slot.staging_keepalive, use_direct_staging, use_direct_staging ? nullptr : &slot.reusable_in_staging);
    if (!staged_in) {
        return std::unexpected(EngineError{config.input_stage_error_code, config.input_stage_error_message});
    }
    const auto record_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t staging_ns =
        phase_timing
            ? static_cast<uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(record_start - stage_start).count())
            : 0u;

    const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
    ncnn::VkMat in_gpu_chw;
    if (!slot.reusable_in_chw.empty() && slot.reusable_in_chw.data != nullptr && slot.reusable_in_chw.dims == 3 &&
        slot.reusable_in_chw.w == net_in_w && slot.reusable_in_chw.h == net_in_h &&
        slot.reusable_in_chw.c == channels && slot.reusable_in_chw.elemsize == in_elemsize &&
        slot.reusable_in_chw.elempack == 1 && slot.reusable_in_chw.allocator == slot.blob_allocator &&
        (slot.reusable_in_chw.refcount == nullptr || *slot.reusable_in_chw.refcount == 1)) {
        in_gpu_chw = take_vkmat(slot.reusable_in_chw);
    } else {
        slot.reusable_in_chw = ncnn::VkMat();
        in_gpu_chw.create(net_in_w, net_in_h, channels, in_elemsize, 1, slot.blob_allocator);
    }
    if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, config.net_input_label)) {
        return std::unexpected(*oom);
    }

    if (use_gpu_prepad) {
        detail::TilePadInfo pad_info{};
        pad_info.net_tile_x = -pad;
        pad_info.net_tile_y = -pad;
        pad_info.net_in_w = net_in_w;
        pad_info.net_in_h = net_in_h;
        detail::record_crop_to_chw(cmd, preproc_hwc_crop_to_chw_.get(), in_hwc, in_gpu_chw, width, height, channels,
                                   pad_info, /*border_replicate=*/true);
    } else {
        detail::record_hwc_to_chw(cmd, preproc_hwc_to_chw_.get(), in_hwc, in_gpu_chw, net_in_w, net_in_h, channels);
    }
    if (use_direct_staging) {
        slot.reusable_in_staging = take_vkmat(in_hwc);
    } else {
        slot.reusable_in_hwc = take_vkmat(in_hwc);
    }

    if (cancel_flag) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

    auto out_res = detail::extract_and_unpack_tile(*net_, vkdev_, cmd, slot.blob_allocator, slot.staging_allocator, opt,
                                                   cached_net_io_, in_gpu_chw, out_width, out_height, channels,
                                                   detail::ExtractUnpackOptions{
                                                       .input_error_code = 14,
                                                       .extract_error_code = 15,
                                                       .shape_error_code = 16,
                                                       .unpack_error_code = config.unpack_error_code,
                                                       .unpack_error_message = config.unpack_error_message,
                                                       .cancel_flag = &cancel_flag,
                                                       .unpack_keepalive = &slot.device_keepalive,
                                                   });
    if (!out_res.has_value()) {
        return std::unexpected(out_res.error());
    }
    ncnn::VkMat out_gpu = std::move(out_res.value());

    if (use_direct_staging) {
        ncnn::VkMat out_staging_hwc;
        if (!slot.reusable_out_staging.empty() && slot.reusable_out_staging.data != nullptr &&
            slot.reusable_out_staging.mapped_ptr() != nullptr && slot.reusable_out_staging.dims == 1 &&
            slot.reusable_out_staging.w == static_cast<int>(out_total) && slot.reusable_out_staging.elemsize == 4u &&
            slot.reusable_out_staging.elempack == 1 && slot.reusable_out_staging.allocator == slot.staging_allocator &&
            (slot.reusable_out_staging.refcount == nullptr || *slot.reusable_out_staging.refcount == 1)) {
            out_staging_hwc = take_vkmat(slot.reusable_out_staging);
        } else {
            slot.reusable_out_staging = ncnn::VkMat();
            out_staging_hwc.create(static_cast<int>(out_total), 4u, 1, slot.staging_allocator);
        }
        if (auto oom = detail::check_vkmat_allocated(out_staging_hwc, config.output_staging_label)) {
            return std::unexpected(*oom);
        }
        if (out_staging_hwc.mapped_ptr() == nullptr) {
            return std::unexpected(EngineError{kErrOutOfMemory, config.output_map_error_message});
        }

        detail::record_chw_to_hwc(cmd, postproc_chw_to_hwc_.get(), out_gpu, out_staging_hwc, out_width, out_height,
                                  channels);

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        slot.pending_out_staging = take_vkmat(out_staging_hwc);
        slot.pending_output = output;
        slot.pending_out_bytes = out_total * sizeof(float);
        slot.pending_use_direct_staging = true;
    } else {
        ncnn::VkMat out_gpu_hwc;
        if (!slot.reusable_out_hwc.empty() && slot.reusable_out_hwc.data != nullptr && slot.reusable_out_hwc.dims == 1 &&
            slot.reusable_out_hwc.w == static_cast<int>(out_total) && slot.reusable_out_hwc.elemsize == 4u &&
            slot.reusable_out_hwc.elempack == 1 && slot.reusable_out_hwc.allocator == slot.blob_allocator &&
            (slot.reusable_out_hwc.refcount == nullptr || *slot.reusable_out_hwc.refcount == 1)) {
            out_gpu_hwc = take_vkmat(slot.reusable_out_hwc);
        } else {
            slot.reusable_out_hwc = ncnn::VkMat();
            out_gpu_hwc.create(static_cast<int>(out_total), 4u, 1, slot.blob_allocator);
        }
        if (auto oom = detail::check_vkmat_allocated(out_gpu_hwc, config.output_staging_label)) {
            return std::unexpected(*oom);
        }

        detail::record_chw_to_hwc(cmd, postproc_chw_to_hwc_.get(), out_gpu, out_gpu_hwc, out_width, out_height,
                                  channels);

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        // Record a pure device-to-staging VkMat copy inside the command buffer
        // so submit_and_wait() finishes immediately on GPU fence signal without
        // blocking the worker thread on a synchronous CPU memcpy. Reuse the
        // slot's warm output staging VkMat when shape and allocator match.
        ncnn::VkMat out_staging_hwc;
        if (!slot.reusable_out_staging.empty() && slot.reusable_out_staging.data != nullptr &&
            slot.reusable_out_staging.mapped_ptr() != nullptr && slot.reusable_out_staging.dims == 1 &&
            slot.reusable_out_staging.w == static_cast<int>(out_total) && slot.reusable_out_staging.elemsize == 4u &&
            slot.reusable_out_staging.elempack == 1 && slot.reusable_out_staging.allocator == slot.staging_allocator &&
            (slot.reusable_out_staging.refcount == nullptr || *slot.reusable_out_staging.refcount == 1)) {
            out_staging_hwc = take_vkmat(slot.reusable_out_staging);
        } else {
            slot.reusable_out_staging = ncnn::VkMat();
            out_staging_hwc.create(static_cast<int>(out_total), 4u, 1, slot.staging_allocator);
        }
        if (auto oom = detail::check_vkmat_allocated(out_staging_hwc, config.output_staging_label)) {
            return std::unexpected(*oom);
        }
        if (out_staging_hwc.mapped_ptr() == nullptr) {
            return std::unexpected(EngineError{kErrOutOfMemory, config.output_map_error_message});
        }

        ncnn::Option opt_staging = opt;
        opt_staging.blob_vkallocator = slot.staging_allocator;
        cmd.record_clone(out_gpu_hwc, out_staging_hwc, opt_staging);
        if (auto oom = detail::check_vkmat_allocated(out_staging_hwc, config.output_staging_label)) {
            return std::unexpected(*oom);
        }
        if (out_staging_hwc.mapped_ptr() == nullptr) {
            return std::unexpected(EngineError{kErrOutOfMemory, config.output_map_error_message});
        }

        slot.pending_out_staging = take_vkmat(out_staging_hwc);
        slot.pending_output = output;
        slot.pending_out_bytes = out_total * sizeof(float);
        slot.pending_use_direct_staging = false;
        slot.reusable_out_hwc = take_vkmat(out_gpu_hwc);
    }

    slot.reusable_in_chw = take_vkmat(in_gpu_chw);
    slot.device_keepalive.push_back(std::move(out_gpu));
    slot.last_width = width;
    slot.last_height = height;
    slot.last_channels = channels;
    slot.has_last_dims = true;
    slot.pending_dims_changed = dims_changed;

    const uint64_t record_ns =
        phase_timing
            ? static_cast<uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - record_start)
                      .count())
            : 0u;

    record_cleanup.committed = true;
    return detail::RecordedWholeImagePass{
        .use_direct_staging = use_direct_staging,
        .dims_changed = dims_changed,
        .stage_total = stage_total,
        .out_total = out_total,
        .staging_ns = staging_ns,
        .record_ns = record_ns,
    };
}

auto NCNNEngineImpl::process_vulkan_with_gpu_layout(const float* input, float* output, int width, int height,
                                                    int channels, const std::atomic<bool>& cancel_flag)
    -> std::expected<void, EngineError> {
    if (vkdev_ == nullptr || preproc_hwc_to_chw_ == nullptr || postproc_chw_to_hwc_ == nullptr) {
        return std::unexpected(EngineError{10, "Vulkan layout pipeline not initialized"});
    }
    if (channels <= 0 || width <= 0 || height <= 0) {
        return std::unexpected(EngineError{11, "Invalid input dimensions"});
    }
    if (channels != 1 && channels != 3 && channels != 4) {
        return std::unexpected(EngineError{12, "Unsupported channel count for Vulkan layout path"});
    }
    if (cancel_flag) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }

    if (float_stream_) {
        if (float_stream_->stalled) {
            return std::unexpected(EngineError{
                kErrSubmitStalled,
                "Vulkan submit stalled (watchdog) — GPU restart required",
                /*transient_gpu=*/false,
                /*submit_stalled=*/true,
            });
        }
        if (float_stream_->inflight > 0) {
            if (auto drained = flush_float_stream(); !drained.has_value()) {
                return drained;
            }
        }
    } else {
        float_stream_.reset(new detail::FloatStreamState());
    }

    const size_t slot_idx = float_stream_->sync_next_slot;
    detail::FloatStreamSlot& slot = float_stream_->slots[slot_idx];
    if (auto cleaned = finish_deferred_slot_cleanup(vkdev_, *float_stream_, slot); !cleaned.has_value()) {
        return cleaned;
    }

    static constexpr detail::WholeImageRecordConfig kSyncRecordConfig{
        .async_mode = false,
        .input_stage_error_code = 14,
        .input_stage_error_message = "Vulkan input upload failed (staging)",
        .unpack_error_code = 211,
        .unpack_error_message = "Vulkan output unpacking failed",
        .net_input_label = "whole-image net input",
        .output_staging_label = "whole-image output staging",
        .output_map_error_message = "out of GPU memory mapping whole-image output staging",
    };

    auto recorded =
        record_whole_image_vulkan_layout(slot, input, output, width, height, channels, cancel_flag, kSyncRecordConfig);
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }

    FloatSlotCleanupGuard pass_cleanup{this, &NCNNEngineImpl::invalidate_heap_budget_cache, &slot};

    const bool phase_timing = float_phase_timing_enabled();
    const auto fence_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    ncnn::VkCompute& cmd = *slot.cmd;
    const int ret = cmd.submit_and_wait();
    if (ret != 0) {
        return std::unexpected(EngineError{17, std::format("Vulkan submit failed (error {})", ret),
                                           /*transient_gpu=*/true});
    }

    const auto copy_start = phase_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const size_t pass_staging_bytes = (recorded->stage_total + recorded->out_total) * sizeof(float);
    const size_t staging_cap = detail::gpu_staging_retention_budget_bytes();
    const bool retain_staging = staging_cap > 0 && pass_staging_bytes <= staging_cap;

    if (!slot.pending_out_staging.empty()) {
        slot.pending_out_staging.allocator->invalidate(slot.pending_out_staging.data);
        std::memcpy(output, slot.pending_out_staging.mapped_ptr(), recorded->out_total * sizeof(float));
        slot.pending_out_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
        slot.pending_out_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
    }

    if (phase_timing) {
        const auto copy_end = std::chrono::steady_clock::now();
        auto& stats = float_stream_->phase_timing;
        stats.tiles.fetch_add(1, std::memory_order_relaxed);
        stats.staging_ns.fetch_add(recorded->staging_ns, std::memory_order_relaxed);
        stats.record_ns.fetch_add(recorded->record_ns, std::memory_order_relaxed);
        stats.fence_wait_ns.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(copy_start - fence_start).count()),
            std::memory_order_relaxed);
        stats.output_copy_ns.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(copy_end - copy_start).count()),
            std::memory_order_relaxed);
    }

    const bool dims_changed = recorded->dims_changed;
    detail::FloatPhaseTimingStats* timing_stats = phase_timing ? &float_stream_->phase_timing : nullptr;
    float_stream_->sync_next_slot = (slot_idx + 1) & 1;
    pass_cleanup.committed = true;
    slot.cleanup_pending = true;
    slot.submitter.submit_async_fn([&slot, retain_staging, dims_changed, timing_stats]() -> int {
        const auto reset_start =
            timing_stats != nullptr ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (retain_staging && !slot.pending_out_staging.empty()) {
            slot.reusable_out_staging = take_vkmat(slot.pending_out_staging);
        } else {
            slot.pending_out_staging = ncnn::VkMat();
            slot.reusable_out_staging = ncnn::VkMat();
        }
        slot.pending_out_staging = ncnn::VkMat();
        slot.pending_output = nullptr;
        slot.pending_out_bytes = 0;
        slot.pending_use_direct_staging = false;
        slot.pending_dims_changed = false;

        slot.staging_keepalive.clear();
        slot.device_keepalive.clear();
        if (slot.cmd && slot.cmd->reset() != 0) {
            slot.cmd.reset();
        }
        quiescent_cleanup_slot_allocators(slot, /*force_clear_staging=*/!retain_staging,
                                          /*force_trim_blob=*/dims_changed);
        if (timing_stats != nullptr) {
            const auto reset_end = std::chrono::steady_clock::now();
            timing_stats->reset_ns.fetch_add(
                static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(reset_end - reset_start).count()),
                std::memory_order_relaxed);
        }
        return 0;
    });

    return {};
}

auto NCNNEngineImpl::submit_float_async(const float* input, float* output, int width, int height, int channels,
                                        const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
    if (!initialized_) {
        return std::unexpected(EngineError{1, "Engine not initialized"});
    }
    if (!model_loaded_) {
        return std::unexpected(EngineError{2, "No model loaded"});
    }
    if (cancel_flag) {
        return std::unexpected(EngineError{3, "Processing cancelled"});
    }
    if (input == nullptr || output == nullptr) {
        return std::unexpected(EngineError{18, "Null input/output buffer"});
    }
    if (width <= 0 || height <= 0 || channels <= 0) {
        return std::unexpected(EngineError{11, "Invalid input dimensions"});
    }

    if (current_device_ != DeviceType::GPU_VULKAN || vkdev_ == nullptr || !gpu_layout_pipeline_ready_) {
        return Engine::submit_float_async(input, output, width, height, channels, cancel_flag);
    }
    if (channels != 1 && channels != 3 && channels != 4) {
        return std::unexpected(EngineError{12, "Unsupported channel count for Vulkan layout path"});
    }

    if (!float_stream_) {
        float_stream_.reset(new detail::FloatStreamState());
    }
    detail::FloatStreamState& stream = *float_stream_;
    if (stream.stalled) {
        return std::unexpected(EngineError{
            kErrSubmitStalled,
            "Vulkan submit stalled (watchdog) — GPU restart required",
            /*transient_gpu=*/false,
            /*submit_stalled=*/true,
        });
    }
    if (stream.inflight >= 2) {
        return std::unexpected(EngineError{19, "Float stream queue full (await_next_float required)"});
    }

    const size_t slot_idx = stream.tail;
    detail::FloatStreamSlot& slot = stream.slots[slot_idx];
    if (auto cleaned = finish_deferred_slot_cleanup(vkdev_, stream, slot); !cleaned.has_value()) {
        return cleaned;
    }
    static constexpr detail::WholeImageRecordConfig kAsyncRecordConfig{
        .async_mode = true,
        .input_stage_error_code = kErrOutOfMemory,
        .input_stage_error_message = "out of GPU memory staging Vulkan float input",
        .unpack_error_code = kErrOutOfMemory,
        .unpack_error_message = "out of GPU memory unpacking Vulkan output",
        .net_input_label = "float stream net input",
        .output_staging_label = "float stream output staging",
        .output_map_error_message = "out of GPU memory mapping float stream output staging",
    };

    auto recorded =
        record_whole_image_vulkan_layout(slot, input, output, width, height, channels, cancel_flag, kAsyncRecordConfig);
    if (!recorded.has_value()) {
        return std::unexpected(recorded.error());
    }

    FloatSlotCleanupGuard submit_cleanup{this, &NCNNEngineImpl::invalidate_heap_budget_cache, &slot};

    // TEST-ONLY fault injection hooks (default -1 = disabled).
    if (test_inject_float_stream_stall_slot() == static_cast<int>(slot_idx)) {
        slot.submitter.submit_async_fn([]() -> int {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            return -1;
        });
    } else if (test_inject_float_stream_fail_slot() == static_cast<int>(slot_idx)) {
        slot.submitter.submit_async_fn([]() -> int {
            return -4; // VK_ERROR_DEVICE_LOST
        });
    } else {
        slot.submitter.submit_async(*slot.cmd);
    }

    slot.pending = true;
    stream.tail = (stream.tail + 1) & 1;
    ++stream.inflight;
    submit_cleanup.committed = true;
    return {};
}

auto NCNNEngineImpl::await_next_float() -> std::expected<void, EngineError> {
    if (current_device_ != DeviceType::GPU_VULKAN || vkdev_ == nullptr || !gpu_layout_pipeline_ready_) {
        return Engine::await_next_float();
    }
    if (!float_stream_) {
        return {};
    }
    detail::FloatStreamState& stream = *float_stream_;
    if (stream.stalled) {
        return std::unexpected(EngineError{
            kErrSubmitStalled,
            "Vulkan submit stalled (watchdog) — GPU restart required",
            /*transient_gpu=*/false,
            /*submit_stalled=*/true,
        });
    }
    if (stream.inflight == 0) {
        return {};
    }

    const size_t slot_idx = stream.head;
    detail::FloatStreamSlot& slot = stream.slots[slot_idx];
    stream.head = (stream.head + 1) & 1;
    --stream.inflight;

    auto wait_res = slot.submitter.wait_inflight();
    if (!wait_res.has_value()) {
        abandon_stalled_float_stream(vkdev_, stream);
        return std::unexpected(wait_res.error());
    }

    slot.pending = false;
    const int submit_ret = wait_res.value();
    const size_t staging_cap = detail::gpu_staging_retention_budget_bytes();
    const bool retain_staging = (submit_ret == 0) && staging_cap > 0 && slot.staging_pass_bytes <= staging_cap;
    const bool dims_changed = slot.pending_dims_changed;
    slot.pending_dims_changed = false;

    if (submit_ret == 0 && !slot.pending_out_staging.empty() && slot.pending_output != nullptr &&
        slot.pending_out_bytes > 0) {
        slot.pending_out_staging.allocator->invalidate(slot.pending_out_staging.data);
        std::memcpy(slot.pending_output, slot.pending_out_staging.mapped_ptr(), slot.pending_out_bytes);
        slot.pending_out_staging.data->access_flags = VK_ACCESS_HOST_READ_BIT;
        slot.pending_out_staging.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
        if (retain_staging) {
            slot.reusable_out_staging = take_vkmat(slot.pending_out_staging);
        }
    }
    slot.pending_out_staging = ncnn::VkMat();
    slot.pending_output = nullptr;
    slot.pending_out_bytes = 0;
    slot.pending_use_direct_staging = false;
    slot.staging_keepalive.clear();
    slot.device_keepalive.clear();

    if (submit_ret != 0) {
        slot.cmd.reset();
        clear_slot_all_reusable_mats(slot);
        slot.has_last_dims = false;
        invalidate_heap_budget_cache();
        quiescent_cleanup_slot_allocators(slot, /*force_clear_staging=*/true, /*force_trim_blob=*/true);
        return std::unexpected(EngineError{
            17,
            std::format("Vulkan submit failed (error {})", submit_ret),
            /*transient_gpu=*/true,
        });
    }

    if (slot.cmd && slot.cmd->reset() != 0) {
        slot.cmd.reset();
    }
    // This slot is now quiescent (submission completed, keepalives released,
    // command buffer reset); skip redundant blob trimming on steady-state tiles
    // within high watermark while retaining or clearing staging per budget.
    quiescent_cleanup_slot_allocators(slot, /*force_clear_staging=*/!retain_staging, /*force_trim_blob=*/dims_changed);
    return {};
}

auto NCNNEngineImpl::flush_float_stream() -> std::expected<void, EngineError> {
    if (current_device_ != DeviceType::GPU_VULKAN || vkdev_ == nullptr || !gpu_layout_pipeline_ready_) {
        return Engine::flush_float_stream();
    }
    if (!float_stream_) {
        return {};
    }
    std::optional<EngineError> first_err;
    while (float_stream_->inflight > 0) {
        auto res = await_next_float();
        if (!res.has_value()) {
            if (res.error().submit_stalled) {
                return res;
            }
            if (!first_err.has_value()) {
                first_err = std::move(res.error());
            }
        }
    }
    if (!float_stream_->stalled) {
        for (auto& slot : float_stream_->slots) {
            if (!slot.pending) {
                if (auto cleaned = finish_deferred_slot_cleanup(vkdev_, *float_stream_, slot); !cleaned.has_value()) {
                    return cleaned;
                }
                quiescent_cleanup_slot_allocators(slot, /*force_clear_staging=*/true, /*force_trim_blob=*/true);
                slot.has_last_dims = false;
            }
        }
        float_stream_->sync_next_slot = 0;
    }
    if (float_phase_timing_enabled()) {
        log_and_reset_float_phase_timing(float_stream_->phase_timing, "flush");
    }
    if (first_err.has_value()) {
        return std::unexpected(std::move(*first_err));
    }
    return {};
}

namespace detail {

struct WatchdogSubmitter::State {
    struct Job {
        ncnn::VkCompute* cmd = nullptr;
        std::function<int()> fn;
        std::promise<int> result;
    };
    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<Job> jobs;
    std::vector<std::jthread> threads;
};

WatchdogSubmitter::WatchdogSubmitter(size_t worker_count)
    : timeout_(std::chrono::duration_cast<std::chrono::milliseconds>(gpu_submit_watchdog_from_env())),
      worker_count_(std::max<size_t>(1, worker_count)) {}

WatchdogSubmitter::WatchdogSubmitter(size_t worker_count, std::chrono::milliseconds timeout_override)
    : timeout_(timeout_override), worker_count_(std::max<size_t>(1, worker_count)) {}

WatchdogSubmitter::~WatchdogSubmitter() {
    if (state_) {
        for (auto& thread : state_->threads) {
            thread.request_stop();
        }
        state_->cv.notify_all();
    }
}

void WatchdogSubmitter::ensure_threads_started() {
    if (state_) {
        return;
    }
    state_ = std::make_unique<State>();
    state_->threads.reserve(worker_count_);
    for (size_t i = 0; i < worker_count_; ++i) {
        state_->threads.emplace_back([&st = *state_](std::stop_token stop_tok) {
            while (true) {
                State::Job job{};
                {
                    std::unique_lock<std::mutex> lock(st.mutex);
                    st.cv.wait(lock, stop_tok, [&] { return !st.jobs.empty(); });
                    if (stop_tok.stop_requested() || st.jobs.empty()) {
                        // Discard any unpopped jobs on stop so a cancelled/wedged
                        // GPU never gets a second submit; resolve promises so
                        // wait_inflight() never trips on broken_promise.
                        std::deque<State::Job> discarded;
                        discarded.swap(st.jobs);
                        lock.unlock();
                        for (auto& dj : discarded) {
                            dj.result.set_value(-1);
                        }
                        return;
                    }
                    job = std::move(st.jobs.front());
                    st.jobs.pop_front();
                }
                const int rc = job.fn ? job.fn() : job.cmd->submit_and_wait();
                job.result.set_value(rc);
            }
        });
    }
}

auto WatchdogSubmitter::submit_async(ncnn::VkCompute& cmd) -> std::future<int> {
    ensure_threads_started();
    std::promise<int> promise;
    std::future<int> future = promise.get_future();
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->jobs.push_back(State::Job{&cmd, {}, std::move(promise)});
    }
    state_->cv.notify_one();
    return future;
}

auto WatchdogSubmitter::submit_async_fn(std::function<int()> fn) -> std::future<int> {
    ensure_threads_started();
    std::promise<int> promise;
    std::future<int> future = promise.get_future();
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->jobs.push_back(State::Job{nullptr, std::move(fn), std::move(promise)});
    }
    state_->cv.notify_one();
    return future;
}

auto WatchdogSubmitter::wait_inflight(std::future<int>& future) -> std::expected<int, EngineError> {
    if (timeout_.count() <= 0) {
        return future.get();
    }
    if (future.wait_for(timeout_) == std::future_status::ready) {
        return future.get();
    }

    LOG_ERROR("Engine",
              "Vulkan submit stalled for {}ms (watchdog) — the submit threads are "
              "abandoned and the GPU stack must be rebuilt by restarting the process",
              timeout_.count());
    if (state_) {
        for (auto& thread : state_->threads) {
            thread.request_stop();
        }
        state_->cv.notify_all();
        for (auto& thread : state_->threads) {
            if (thread.joinable()) {
                thread.detach();
            }
        }
        (void)state_.release();
    }
    return std::unexpected(EngineError{
        kErrSubmitStalled,
        "Vulkan submit stalled (watchdog) — GPU restart required",
        /*transient_gpu=*/false,
        /*submit_stalled=*/true,
    });
}

auto WatchdogSubmitter::submit(ncnn::VkCompute& cmd) -> std::expected<int, EngineError> {
    if (timeout_.count() <= 0 && !state_) {
        return cmd.submit_and_wait();
    }
    std::future<int> future = submit_async(cmd);
    return wait_inflight(future);
}

struct SlotSubmitter::State {
    static constexpr uint32_t kIdle = 0;
    static constexpr uint32_t kSubmitted = 1;
    static constexpr uint32_t kDone = 2;
    static constexpr uint32_t kStop = 3;

    std::atomic<uint32_t> phase{kIdle};
    std::binary_semaphore work_sem{0};
    std::binary_semaphore done_sem{0};
    ncnn::VkCompute* cmd = nullptr;
    std::function<int()> fn;
    int result = 0;
    std::thread worker;
};

SlotSubmitter::SlotSubmitter()
    : timeout_(std::chrono::duration_cast<std::chrono::milliseconds>(gpu_submit_watchdog_from_env())) {}

SlotSubmitter::SlotSubmitter(std::chrono::milliseconds timeout_override) : timeout_(timeout_override) {}

SlotSubmitter::~SlotSubmitter() {
    if (state_) {
        state_->phase.store(State::kStop, std::memory_order_release);
        state_->work_sem.release();
        if (state_->worker.joinable()) {
            state_->worker.join();
        }
    }
}

void SlotSubmitter::ensure_thread_started() {
    if (state_) {
        return;
    }
    state_ = std::make_unique<State>();
    State* st = state_.get();
    st->worker = std::thread([st]() {
        while (true) {
            st->work_sem.acquire();
            if (st->phase.load(std::memory_order_acquire) == State::kStop) {
                return;
            }
            const int rc = st->fn ? st->fn() : st->cmd->submit_and_wait();
            st->result = rc;
            st->cmd = nullptr;
            if (st->fn) {
                st->fn = {};
            }
            st->phase.store(State::kDone, std::memory_order_release);
            st->done_sem.release();
        }
    });
}

void SlotSubmitter::submit_async(ncnn::VkCompute& cmd) {
    ensure_thread_started();
    state_->cmd = &cmd;
    if (state_->fn) {
        state_->fn = {};
    }
    state_->phase.store(State::kSubmitted, std::memory_order_release);
    state_->work_sem.release();
}

void SlotSubmitter::submit_async_fn(std::function<int()> fn) {
    ensure_thread_started();
    state_->cmd = nullptr;
    state_->fn = std::move(fn);
    state_->phase.store(State::kSubmitted, std::memory_order_release);
    state_->work_sem.release();
}

void SlotSubmitter::abandon_and_leak() noexcept {
    if (state_) {
        if (state_->worker.joinable()) {
            state_->worker.detach();
        }
        (void)state_.release();
    }
}

auto SlotSubmitter::wait_inflight() -> std::expected<int, EngineError> {
    if (!state_) {
        return std::unexpected(EngineError{
            kErrSubmitStalled,
            "Vulkan submit stalled (watchdog) — GPU restart required",
            /*transient_gpu=*/false,
            /*submit_stalled=*/true,
        });
    }
    if (timeout_.count() <= 0) {
        state_->done_sem.acquire();
        const int rc = state_->result;
        state_->phase.store(State::kIdle, std::memory_order_release);
        return rc;
    }
    if (state_->done_sem.try_acquire_for(timeout_)) {
        const int rc = state_->result;
        state_->phase.store(State::kIdle, std::memory_order_release);
        return rc;
    }

    LOG_ERROR("Engine",
              "Vulkan submit stalled for {}ms (watchdog) — the submit thread is "
              "abandoned and the GPU stack must be rebuilt by restarting the process",
              timeout_.count());
    abandon_and_leak();
    return std::unexpected(EngineError{
        kErrSubmitStalled,
        "Vulkan submit stalled (watchdog) — GPU restart required",
        /*transient_gpu=*/false,
        /*submit_stalled=*/true,
    });
}

} // namespace detail
#else
size_t NCNNEngineImpl::float_stream_depth() const {
    return Engine::float_stream_depth();
}

auto NCNNEngineImpl::submit_float_async(const float* input, float* output, int width, int height, int channels,
                                        const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> {
    return Engine::submit_float_async(input, output, width, height, channels, cancel_flag);
}

auto NCNNEngineImpl::await_next_float() -> std::expected<void, EngineError> { return Engine::await_next_float(); }

auto NCNNEngineImpl::flush_float_stream() -> std::expected<void, EngineError> { return Engine::flush_float_stream(); }
#endif // NCNN_VULKAN

} // namespace upix
