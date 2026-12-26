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
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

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

auto extract_and_unpack_tile(ncnn::Net& net,
                             ncnn::VulkanDevice* vkdev,
                             ncnn::VkCompute& cmd,
                             ncnn::VkAllocator* blob_vkallocator,
                             ncnn::VkAllocator* staging_vkallocator,
                             const ncnn::Option& opt,
                             const NetIoIndexes& io,
                             const ncnn::VkMat& in_gpu_chw,
                             int expected_w,
                             int expected_h,
                             int expected_c,
                             const ExtractUnpackOptions& options)
    -> expected<ncnn::VkMat, EngineError> {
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
        out_gpu = out_unpacked;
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
    std::vector<ncnn::VkMat> bindings(1);
    std::vector<ncnn::vk_constant_type> constants(1);
    ncnn::VkMat dispatcher{};
    dispatcher.h = 1;
    dispatcher.c = 1;

    bindings[0] = acc;
    constants[0].i = acc_elems;
    dispatcher.w = acc_elems;
    cmd.record_pipeline(clear_pipeline, bindings, constants, dispatcher);

    bindings[0] = weight;
    constants[0].i = weight_elems;
    dispatcher.w = weight_elems;
    cmd.record_pipeline(clear_pipeline, bindings, constants, dispatcher);
}

void record_crop_to_chw(ncnn::VkCompute& cmd,
                        const ncnn::Pipeline* crop_pipeline,
                        const ncnn::VkMat& in_gpu_full,
                        const ncnn::VkMat& in_gpu_chw,
                        int input_width,
                        int input_height,
                        int channels,
                        const TilePadInfo& pad_info,
                        bool border_replicate,
                        int transform_id) {
    const int t = transform_id & 7;
    const auto [dst_w, dst_h] = tta::transformed_dims(t, pad_info.net_in_w, pad_info.net_in_h);

    std::vector<ncnn::VkMat> pre_bindings(2);
    pre_bindings[0] = in_gpu_full;
    pre_bindings[1] = in_gpu_chw;

    std::vector<ncnn::vk_constant_type> pre_constants(10);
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

    ncnn::VkMat pre_dispatcher;
    pre_dispatcher.w = (dst_w + 1) / 2;
    pre_dispatcher.h = dst_h;
    pre_dispatcher.c = 1;
    cmd.record_pipeline(crop_pipeline, pre_bindings, pre_constants, pre_dispatcher);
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
    pre_dispatcher.h = channels;
    pre_dispatcher.c = 1;
    cmd.record_pipeline(hwc_to_chw_pipeline, pre_bindings, pre_constants, pre_dispatcher);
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
    post_dispatcher.w = width;
    post_dispatcher.h = height;
    post_dispatcher.c = 1;
    cmd.record_pipeline(chw_to_hwc_pipeline, post_bindings, post_constants, post_dispatcher);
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

auto extract_tile_for_blend(ncnn::Net& net, ncnn::VulkanDevice* vkdev, ncnn::VkCompute& cmd,
                            const VkPipelineContext& vk_ctx, const NetIoIndexes& io, const ncnn::VkMat& in_gpu_chw,
                            const TileRegion& region, const TilePadInfo& pad_info, int channels, int out_width,
                            int out_height, int overlap, int scale_factor,
                            int transform_id, float weight_scale) -> expected<ExtractedTile, EngineError> {
    BlendTileParams blend_params = make_blend_tile_params(
        region, pad_info, channels, out_width, out_height, overlap, scale_factor);
    if (blend_params.tile_out_full_w <= 0 || blend_params.tile_out_full_h <= 0) {
        return std::unexpected(EngineError{206, "Invalid tile dimensions"});
    }
    blend_params.transform_id = transform_id;
    blend_params.weight_scale = weight_scale;
    const auto [expected_out_w, expected_out_h] =
        tta::transformed_dims(transform_id, blend_params.tile_out_full_w, blend_params.tile_out_full_h);
    auto out_res = extract_and_unpack_tile(net, vkdev, cmd, vk_ctx.blob, vk_ctx.staging, vk_ctx.opt, io, in_gpu_chw,
                                           expected_out_w, expected_out_h, channels);
    if (!out_res.has_value()) return std::unexpected(out_res.error());
    return ExtractedTile{std::move(out_res.value()), blend_params};
}

auto allocate_tile_net_input(const TileRegion& region, int input_width, int input_height, int channels, int overlap,
                             int scale_factor, int model_prepadding, size_t in_elemsize,
                             ncnn::VkAllocator* blob_vkallocator) -> expected<PreparedTile, EngineError> {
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
                           ncnn::VkAllocator* blob_vkallocator) -> expected<PreparedTile, EngineError> {
    auto prep = allocate_tile_net_input(region, input_width, input_height, channels, overlap, scale_factor,
                                        model_prepadding, in_elemsize, blob_vkallocator);
    if (!prep.has_value()) return std::unexpected(prep.error());
    record_crop_to_chw(cmd, crop_pipeline, in_gpu_full, prep->in_gpu_chw, input_width, input_height, channels,
                       prep->pad_info, model_prepadding > 0);
    return prep;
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
bool stage_raw_input(ncnn::VkCompute& cmd,
                     ncnn::VkAllocator* staging_vkallocator,
                     const void* bytes,
                     size_t total_bytes,
                     size_t elemsize,
                     ncnn::Option& opt,
                     ncnn::VkMat& dst,
                     std::vector<ncnn::VkMat>& keepalive)
{
    // Round the staged payload up to a whole number of uint32 words: the
    // word-addressed custom shaders read src_data[e >> 1] / [e >> 2], and a
    // trailing partial word must stay inside both the allocation and the
    // descriptor range. The pad bytes themselves are never consumed.
    const size_t padded_bytes = (total_bytes + 3u) & ~size_t(3u);
    ncnn::VkMat staged;
    staged.create(static_cast<int>(padded_bytes / elemsize), elemsize, 1, staging_vkallocator);
    if (staged.empty()) {
        return false;
    }
    std::memcpy(staged.mapped_ptr(), bytes, total_bytes);
    staged.allocator->flush(staged.data);
    staged.data->access_flags = VK_ACCESS_HOST_WRITE_BIT;
    staged.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
    cmd.record_clone(staged, dst, opt);
    keepalive.push_back(std::move(staged));
    return !dst.empty();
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

// Download plumbing for word-backed u8 outputs. record_clone only reuses a
// wrapped CPU Mat when dims match bit-exactly, so stage through a scratch and
// copy the logical bytes out — the copy MUST happen only after
// submit_and_wait (downloads execute inside the submit).
ncnn::Mat record_u8_download(ncnn::VkCompute& cmd, const ncnn::VkMat& gpu_u8,
                             ncnn::Option& opt) {
    const int words = static_cast<int>(gpu_u8.total());
    ncnn::Mat tmp;
    tmp.create(words, static_cast<size_t>(4), 1);
    if (tmp.empty() || tmp.data == nullptr) {
        // Host allocation refused: recording the clone against an empty
        // destination would be a null dereference inside ncnn, and the callers
        // memcpy out of this scratch. They check for an empty return.
        return tmp;
    }
    cmd.record_clone(gpu_u8, tmp, opt);
    return tmp;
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

// Per-tile inference working set: input tile + fp16 feature maps (~64ch,
// ~16 live blobs in light mode), times the in-flight batch. Rough, on
// purpose — the runtime fallback ladder catches underestimates. For
// pre-padding models the net consumes (tile + 2*prepad)², not tile².
size_t tile_working_set_bytes(const TileConfig& config, int channels, int prepadding) {
    const double t = static_cast<double>(config.tile_size) + 2 * std::max(0, config.overlap) +
                     2 * std::max(0, prepadding);
    const double batch = std::max(1, config.batch_size);
    return static_cast<size_t>(t * t * 64 * 2 * 16 * batch + t * t * channels * 2 * batch);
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

// Crop a fixed replicate border from an HWC interleaved float buffer.
// (kept for future pre-padding variants that emit oversized frames)
[[maybe_unused]] void crop_hwc_border(const float* src, int w, int h, int c, int pad, float* dst) {
    const int ow = w - 2 * pad;
    const int oh = h - 2 * pad;
    const auto w_u = static_cast<size_t>(w);
    const auto ow_u = static_cast<size_t>(ow);
    const auto c_u = static_cast<size_t>(c);
    for (int y = 0; y < oh; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * ow_u * c_u,
                    src + (static_cast<size_t>(y + pad) * w_u + static_cast<size_t>(pad)) * c_u,
                    ow_u * c_u * sizeof(float));
    }
}

}  // namespace

auto NCNNEngineImpl::process_vulkan_with_gpu_layout(
    const float* input, float* output, int width, int height,
    int channels, const std::atomic<bool>& cancel_flag)
    -> expected<void, EngineError> {
    // Whole-image device preflight: the widest live blobs are the body
    // features (~64ch fp16 at input resolution, a few of them) plus the
    // fp16 in/out images. On mobile GPUs the driver heap budget reports
    // the whole unified RAM pool, not what is actually free — clamp it to
    // host availability so oversized frames fail here with a clean OOM
    // error (callers fall back) instead of dying mid-graph inside ncnn.
    {
        size_t budget_mb = get_device_memory_budget_mb();
        if (budget_mb > 0) {
            bool clamped = false;
            if (is_mobile_gpu_) {
                const size_t host_avail_mb = get_memory_info().second;
                if (host_avail_mb > 0 && host_avail_mb < budget_mb) {
                    budget_mb = host_avail_mb;
                    clamped = true;
                }
            }
            const size_t in_total =
                static_cast<size_t>(width) * static_cast<size_t>(height) *
                static_cast<size_t>(channels);
            const size_t out_total =
                in_total * static_cast<size_t>(scale_factor_) * static_cast<size_t>(scale_factor_);
            const size_t device_need =
                static_cast<size_t>(width) * static_cast<size_t>(height) * 64 * 2 * 4 +
                (in_total + out_total) * 2;
            if (device_need > budget_mb * 1024 * 1024) {
                invalidate_heap_budget_cache();
                return std::unexpected(EngineError{kErrOutOfMemory,
                    std::format("out of GPU memory for whole-image Vulkan path: need ~{}MB, budget {}MB{}",
                                device_need / (1024 * 1024), budget_mb,
                                clamped ? " (clamped to host availability)" : "")});
            }
        }
    }

    // Pre-padding models: replicate-pad the frame so the model's internal
    // border crops cancel out. The model then emits exactly width*scale for
    // the ORIGINAL frame, straight into the caller's buffer.
    const int pad = model_prepadding_;
    if (pad > 0) {
        std::vector<float> padded;
        replicate_pad_hwc(input, width, height, channels, pad, padded);
        return process_vulkan_with_gpu_layout_run(
            padded.data(), output, width + 2 * pad, height + 2 * pad, channels, cancel_flag);
    }
    return process_vulkan_with_gpu_layout_run(input, output, width, height, channels, cancel_flag);
}

auto NCNNEngineImpl::process_vulkan_with_gpu_layout_run(
        const float* input,
        float* output,
        int width,
        int height,
        int channels,
        const std::atomic<bool>& cancel_flag
    ) -> expected<void, EngineError> {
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

        // On pre-padded frames (model_prepadding_ > 0) `width`/`height` include
        // the 2*pad margin the model will crop internally, so the emitted frame
        // corresponds to the caller's original (width - 2*pad) * scale.
        const int out_width = (width - 2 * model_prepadding_) * scale_factor_;
        const int out_height = (height - 2 * model_prepadding_) * scale_factor_;
        const size_t in_total =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(channels);
        const size_t out_total =
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(channels);
        if (in_total > static_cast<size_t>(std::numeric_limits<int>::max()) ||
            out_total > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return std::unexpected(EngineError{13, "Image too large for Vulkan layout path"});
        }

        const size_t pass_staging_bytes = (in_total + out_total) * sizeof(float);
        detail::VkPipelineContext vk_ctx{vkdev_, net_->opt, pass_staging_bytes};
        ncnn::VkAllocator* blob_vkallocator = vk_ctx.blob;
        ncnn::VkAllocator* staging_vkallocator = vk_ctx.staging;
        ncnn::Option& opt = vk_ctx.opt;

        if (!cached_compute_cmd_) {
            cached_compute_cmd_ = std::make_unique<ncnn::VkCompute>(vkdev_);
        }
        ncnn::VkCompute& cmd = *cached_compute_cmd_;
        // Destroy cached VkCompute, drop retained staging buffers, and
        // invalidate the heap-budget snapshot on any early-exit error or
        // device loss so subsequent passes start from a clean state.
        struct PassCleanupGuard {
            NCNNEngineImpl* self;
            detail::VkAllocGuard* alloc;
            bool committed = false;
            ~PassCleanupGuard() {
                if (!committed) {
                    self->cached_compute_cmd_.reset();
                    self->invalidate_heap_budget_cache();
                    alloc->force_clear_staging = true;
                }
            }
        } pass_cleanup{this, &vk_ctx.alloc_guard};

        std::vector<ncnn::VkMat> float_upload_staging;
        ncnn::VkMat in_gpu_hwc;
        if (!detail::stage_raw_input(cmd, staging_vkallocator,
                             input, in_total * sizeof(float), 4u,
                             opt, in_gpu_hwc, float_upload_staging)) {
            return std::unexpected(EngineError{14, "Vulkan input upload failed (staging)"});
        }

        const size_t in_elemsize = opt.use_fp16_storage ? 2u : 4u;
        ncnn::VkMat in_gpu_chw;
        in_gpu_chw.create(width, height, channels, in_elemsize, 1, blob_vkallocator);
        if (auto oom = detail::check_vkmat_allocated(in_gpu_chw, "whole-image net input")) {
            return std::unexpected(*oom);
        }

        detail::record_hwc_to_chw(cmd, preproc_hwc_to_chw_.get(),
                                  in_gpu_hwc, in_gpu_chw, width, height, channels);

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        const detail::NetIoIndexes net_io = detail::resolve_net_io_indexes(*net_);
        auto out_res = detail::extract_and_unpack_tile(
            *net_, vkdev_, cmd, blob_vkallocator, staging_vkallocator,
            opt, net_io, in_gpu_chw, out_width, out_height, channels,
            detail::ExtractUnpackOptions{
                .input_error_code = 14,
                .extract_error_code = 15,
                .shape_error_code = 16,
                .unpack_error_code = 211,
                .cancel_flag = &cancel_flag,
            });
        if (!out_res.has_value()) {
            return std::unexpected(out_res.error());
        }
        ncnn::VkMat out_gpu = std::move(out_res.value());

        ncnn::VkMat out_gpu_hwc;
        // out_total elements, not a cstep-padded count: ncnn's VkMat::create()
        // already allocates the buffer by its own cstep, so the GPU side needs
        // no padding. Padding the element count here instead changed w, which
        // broke record_clone's create_like() pointer match below and silently
        // dropped the whole frame.
        out_gpu_hwc.create(static_cast<int>(out_total), 4u, blob_vkallocator);
        if (auto oom = detail::check_vkmat_allocated(out_gpu_hwc, "whole-image output staging")) {
            return std::unexpected(*oom);
        }

        detail::record_chw_to_hwc(cmd, postproc_chw_to_hwc_.get(),
                                  out_gpu, out_gpu_hwc, out_width, out_height, channels);

        if (cancel_flag) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }

        // Flat 1-D Mat: ncnn writes total() elements, and a plain
        // Mat(w, ptr, 4u) reports total() == cstep (w rounded up to 16
        // bytes), which writes up to 3 elements past the output buffer.
        ncnn::Mat out_cpu = detail::flat_1d_mat(out_total, output);
        cmd.record_clone(out_gpu_hwc, out_cpu, opt);
        if (out_cpu.data != static_cast<void*>(output)) {
            return std::unexpected(EngineError{215,
                "Vulkan output staging replaced the caller's buffer"});
        }

        const int ret = cmd.submit_and_wait();
        if (ret != 0) {
            // Device-lost aftermath (phenotype A): this is the whole-image /
            // per-batch float pipeline's only submit point, and the host-side
            // banded fallback lands here too. Marked transient so the
            // device-loss retry (core/gpu_retry.hpp) picks the file up; a
            // real Xid-13 loss surfaced exactly through this unmarked error
            // and the file was misclassified as permanent.
            return std::unexpected(EngineError{17, std::format("Vulkan submit failed (error {})", ret),
                                               /*transient_gpu=*/true});
        }

        if (cmd.reset() != 0) {
            cached_compute_cmd_.reset();
        }
        if (vk_ctx.alloc_guard.will_retain_staging()) {
            staging_cache_dirty_ = true;
        }
        pass_cleanup.committed = true;

        return {};
    }

namespace detail {

struct WatchdogSubmitter::State {
    struct Job {
        ncnn::VkCompute* cmd = nullptr;
        std::promise<int> result;
    };
    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<Job> jobs;
    std::vector<std::jthread> threads;
};

WatchdogSubmitter::WatchdogSubmitter(size_t worker_count)
    : timeout_(gpu_submit_watchdog_from_env()),
      worker_count_(std::max<size_t>(1, worker_count)) {}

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
                job.result.set_value(job.cmd->submit_and_wait());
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
        state_->jobs.push_back(State::Job{&cmd, std::move(promise)});
    }
    state_->cv.notify_one();
    return future;
}

auto WatchdogSubmitter::wait_inflight(std::future<int>& future) -> expected<int, EngineError> {
    if (timeout_.count() <= 0) {
        return future.get();
    }
    if (future.wait_for(timeout_) == std::future_status::ready) {
        return future.get();
    }

    LOG_ERROR("Engine",
              "Vulkan submit stalled for {}s (watchdog) — the submit threads are "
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

auto WatchdogSubmitter::submit(ncnn::VkCompute& cmd) -> expected<int, EngineError> {
    if (timeout_.count() <= 0 && !state_) {
        return cmd.submit_and_wait();
    }
    std::future<int> future = submit_async(cmd);
    return wait_inflight(future);
}

} // namespace detail

} // namespace upix
