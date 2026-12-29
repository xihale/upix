// Scoped Vulkan GPU layout shader verification for all four layout kernels:
//   - kHwcToChwComp   (HWC fp32 -> CHW fp16)
//   - kChwToHwcComp   (CHW fp16 -> HWC fp32)
//   - kHwcU8ToChwComp (HWC u8   -> CHW fp16)
//   - kChwToHwcU8Comp (CHW fp16 -> HWC u8)
//
// Exercises even, odd, non-multiple-of-4, single-pixel, and multi-workgroup
// sizes (1x1, 2x1, 3x1, 4x1, 5x1, 5x3, 8x4, 257x17, 512x512) across channels
// in {1, 3, 4}, plus the odd-cstep fallback path for CHW -> HWC kernels.
// Skips cleanly (exit 0) if no Vulkan device is available.
//
// Built as `test_gpu_layout_shaders`.
#include "core/ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "core/gpu_precision.hpp"
#include "core/vulkan_shaders.hpp"
#include <command.h>
#include <gpu.h>
#include <mat.h>
#include <option.h>
#include <pipeline.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <print>
#include <utility>
#include <vector>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

#if NCNN_VULKAN
namespace {

uint8_t quantize_f16_to_u8(uint16_t h) {
    const float f = ncnn::float16_to_float32(h);
    const float v = std::clamp(f * 255.0f, 0.0f, 255.0f);
    return static_cast<uint8_t>(std::clamp(static_cast<int>(std::floor(v + 0.5f)), 0, 255));
}

void test_float_roundtrip(ncnn::VulkanDevice* vkdev,
                          ncnn::VkAllocator* blob,
                          ncnn::VkAllocator* staging,
                          const ncnn::Option& opt,
                          const ncnn::Pipeline* hwc_to_chw,
                          const ncnn::Pipeline* chw_to_hwc,
                          int w,
                          int h,
                          int ch) {
    const size_t plane = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t total = plane * static_cast<size_t>(ch);

    std::vector<float> src(total);
    for (size_t i = 0; i < total; ++i) {
        src[i] = static_cast<float>((i * 73 + 17) % 251) / 251.0f;
    }

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::VkMat in_hwc;
    ncnn::Option local_opt = opt;
    CHECK(detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float), 4u, local_opt, in_hwc, keep));

    ncnn::VkMat chw;
    chw.create(w, h, ch, 2u, 1, blob);
    CHECK(!chw.empty());
    detail::record_hwc_to_chw(cmd, hwc_to_chw, in_hwc, chw, w, h, ch);

    ncnn::VkMat out_hwc;
    out_hwc.create(static_cast<int>(total), 4u, blob);
    CHECK(!out_hwc.empty());
    detail::record_chw_to_hwc(cmd, chw_to_hwc, chw, out_hwc, w, h, ch);

    ncnn::Mat chw_dl;
    cmd.record_clone(chw, chw_dl, local_opt);
    ncnn::Mat hwc_dl;
    cmd.record_clone(out_hwc, hwc_dl, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(chw_dl.data != nullptr && hwc_dl.data != nullptr);

    const auto* got_chw = static_cast<const uint16_t*>(chw_dl.data);
    for (int c = 0; c < ch; ++c) {
        for (size_t px = 0; px < plane; ++px) {
            const float want_f = src[px * static_cast<size_t>(ch) + static_cast<size_t>(c)];
            const uint16_t want_h = ncnn::float32_to_float16(want_f);
            const uint16_t got_h = got_chw[static_cast<size_t>(c) * chw.cstep + px];
            const float got_f = ncnn::float16_to_float32(got_h);
            const float exp_f = ncnn::float16_to_float32(want_h);
            CHECK(std::fabs(got_f - exp_f) <= 1.0f / 512.0f);
        }
    }

    const auto* got_hwc = static_cast<const float*>(hwc_dl.data);
    for (size_t i = 0; i < total; ++i) {
        const float want = ncnn::float16_to_float32(ncnn::float32_to_float16(src[i]));
        CHECK(std::fabs(got_hwc[i] - want) <= 1.0f / 512.0f);
    }
}

void test_u8_roundtrip(ncnn::VulkanDevice* vkdev,
                       ncnn::VkAllocator* blob,
                       ncnn::VkAllocator* staging,
                       const ncnn::Option& opt,
                       const ncnn::Pipeline* hwc_u8_to_chw,
                       const ncnn::Pipeline* chw_to_hwc_u8,
                       int w,
                       int h,
                       int ch) {
    const size_t plane = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t total = plane * static_cast<size_t>(ch);

    std::vector<uint8_t> src(total);
    for (size_t i = 0; i < total; ++i) {
        src[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFFu);
    }

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::VkMat in_u8;
    ncnn::Option local_opt = opt;
    CHECK(detail::stage_u8_input(cmd, staging, src.data(), src.size(), local_opt, in_u8, keep));

    ncnn::VkMat chw;
    chw.create(w, h, ch, 2u, 1, blob);
    CHECK(!chw.empty());
    detail::record_hwc_u8_to_chw(cmd, hwc_u8_to_chw, in_u8, chw, w, h, ch);

    ncnn::VkMat out_u8;
    out_u8.create(static_cast<int>((total + 3u) / 4u), 4u, blob);
    CHECK(!out_u8.empty());
    detail::record_chw_to_hwc_u8(cmd, chw_to_hwc_u8, chw, out_u8, w, h, ch);

    ncnn::Mat chw_dl;
    cmd.record_clone(chw, chw_dl, local_opt);
    ncnn::Mat u8_dl = detail::record_u8_download(cmd, out_u8, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(chw_dl.data != nullptr && u8_dl.data != nullptr);

    const auto* got_chw = static_cast<const uint16_t*>(chw_dl.data);
    for (int c = 0; c < ch; ++c) {
        for (size_t px = 0; px < plane; ++px) {
            const uint8_t want_b = src[px * static_cast<size_t>(ch) + static_cast<size_t>(c)];
            const uint16_t got_h = got_chw[static_cast<size_t>(c) * chw.cstep + px];
            CHECK(quantize_f16_to_u8(got_h) == want_b);
        }
    }

    const auto* got_u8 = static_cast<const uint8_t*>(u8_dl.data);
    for (size_t i = 0; i < total; ++i) {
        CHECK(got_u8[i] == src[i]);
    }
}

void test_odd_cstep_fallbacks(ncnn::VulkanDevice* vkdev,
                              ncnn::VkAllocator* blob,
                              ncnn::VkAllocator* staging,
                              const ncnn::Option& opt,
                              const ncnn::Pipeline* chw_to_hwc,
                              const ncnn::Pipeline* chw_to_hwc_u8,
                              int w,
                              int h,
                              int ch) {
    const int plane = w * h;
    CHECK((plane & 1) == 1);
    const int odd_cstep = plane;
    const size_t total = static_cast<size_t>(plane) * static_cast<size_t>(ch);

    std::vector<uint8_t> want_u8(total);
    std::vector<uint16_t> chw_packed(static_cast<size_t>(odd_cstep) * static_cast<size_t>(ch));
    for (int c = 0; c < ch; ++c) {
        for (int px = 0; px < plane; ++px) {
            const uint8_t val = static_cast<uint8_t>(
                (static_cast<uint32_t>(px * ch + c) * 29u + 5u) & 0xFFu);
            want_u8[static_cast<size_t>(px * ch + c)] = val;
            chw_packed[static_cast<size_t>(c * odd_cstep + px)] =
                ncnn::float32_to_float16(static_cast<float>(val) / 255.0f);
        }
    }

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::VkMat src_chw;
    ncnn::Option local_opt = opt;
    CHECK(detail::stage_raw_input(cmd, staging, chw_packed.data(),
                                  chw_packed.size() * sizeof(uint16_t), 2u, local_opt, src_chw, keep));

    ncnn::VkMat out_fp32;
    out_fp32.create(static_cast<int>(total), 4u, blob);
    CHECK(!out_fp32.empty());
    {
        std::vector<ncnn::VkMat> bindings = {src_chw, out_fp32};
        std::vector<ncnn::vk_constant_type> constants(4);
        constants[0].i = w;
        constants[1].i = h;
        constants[2].i = ch;
        constants[3].i = odd_cstep;
        ncnn::VkMat dispatcher;
        dispatcher.w = (plane + 1) / 2;
        dispatcher.h = 1;
        dispatcher.c = 1;
        cmd.record_pipeline(chw_to_hwc, bindings, constants, dispatcher);
    }

    ncnn::VkMat out_u8;
    out_u8.create(static_cast<int>((total + 3u) / 4u), 4u, blob);
    CHECK(!out_u8.empty());
    {
        std::vector<ncnn::VkMat> bindings = {src_chw, out_u8};
        std::vector<ncnn::vk_constant_type> constants(4);
        constants[0].i = w;
        constants[1].i = h;
        constants[2].i = ch;
        constants[3].i = odd_cstep;
        ncnn::VkMat dispatcher;
        dispatcher.w = (ch == 3) ? (plane + 3) / 4 : (static_cast<int>(total) + 3) / 4;
        dispatcher.h = 1;
        dispatcher.c = 1;
        cmd.record_pipeline(chw_to_hwc_u8, bindings, constants, dispatcher);
    }

    ncnn::Mat fp32_dl;
    cmd.record_clone(out_fp32, fp32_dl, local_opt);
    ncnn::Mat u8_dl = detail::record_u8_download(cmd, out_u8, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(fp32_dl.data != nullptr && u8_dl.data != nullptr);

    const auto* got_fp32 = static_cast<const float*>(fp32_dl.data);
    const auto* got_u8 = static_cast<const uint8_t*>(u8_dl.data);
    for (size_t i = 0; i < total; ++i) {
        const float want_f = static_cast<float>(want_u8[i]) / 255.0f;
        CHECK(std::fabs(got_fp32[i] - want_f) <= 1.0f / 512.0f);
        CHECK(got_u8[i] == want_u8[i]);
    }
}

int ref_map_coord(int pos, int tile_off, int limit, bool replicate) {
    int v = tile_off + pos;
    if (replicate) {
        return std::clamp(v, 0, limit - 1);
    }
    v = std::abs(v);
    return (limit - 1) - std::abs(v - (limit - 1));
}

std::pair<int, int> ref_inv_dihedral(int dx, int dy, int w, int h, int t) {
    if (t == 0) return {dx, dy};
    if (t == 1) return {dy, h - 1 - dx};
    if (t == 2) return {w - 1 - dx, h - 1 - dy};
    if (t == 3) return {w - 1 - dy, dx};
    if (t == 4) return {w - 1 - dx, dy};
    if (t == 5) return {w - 1 - dy, h - 1 - dx};
    if (t == 6) return {dx, h - 1 - dy};
    return {dy, dx};
}

std::pair<int, int> ref_fwd_dihedral(int x, int y, int w, int h, int t) {
    if (t == 0) return {x, y};
    if (t == 1) return {h - 1 - y, x};
    if (t == 2) return {w - 1 - x, h - 1 - y};
    if (t == 3) return {y, w - 1 - x};
    if (t == 4) return {w - 1 - x, y};
    if (t == 5) return {h - 1 - y, w - 1 - x};
    if (t == 6) return {x, h - 1 - y};
    return {y, x};
}

float ref_blend_weight(int pos, int size, int overlap, int tile_start, int full_size) {
    const int effective_overlap = std::min(overlap, size);
    if (effective_overlap <= 0) {
        return 1.0f;
    }
    float w = 1.0f;
    if (tile_start > 0 && pos < effective_overlap) {
        w = static_cast<float>(pos + 1) / static_cast<float>(effective_overlap);
    } else if (tile_start + size < full_size && pos >= size - effective_overlap) {
        w = static_cast<float>(size - pos) / static_cast<float>(effective_overlap);
    }
    return w * w;
}

void test_crop_u8_to_chw(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, ncnn::VkAllocator* staging,
                         const ncnn::Option& opt, const ncnn::Pipeline* crop_u8, int src_w, int src_h, int tile_x,
                         int tile_y, int tile_w, int tile_h, int ch, bool border_replicate, int transform_id) {
    const size_t src_total = static_cast<size_t>(src_w) * static_cast<size_t>(src_h) * static_cast<size_t>(ch);
    std::vector<uint8_t> src(src_total);
    for (size_t i = 0; i < src_total; ++i) {
        src[i] = static_cast<uint8_t>((i * 53 + 19) & 0xFFu);
    }

    const bool swap_wh = (transform_id & 1) != 0;
    const int dst_w = swap_wh ? tile_h : tile_w;
    const int dst_h = swap_wh ? tile_w : tile_h;

    detail::TilePadInfo pad{};
    pad.net_tile_x = tile_x;
    pad.net_tile_y = tile_y;
    pad.net_in_w = tile_w;
    pad.net_in_h = tile_h;

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::VkMat in_u8;
    ncnn::Option local_opt = opt;
    CHECK(detail::stage_u8_input(cmd, staging, src.data(), src.size(), local_opt, in_u8, keep));

    ncnn::VkMat chw;
    chw.create(dst_w, dst_h, ch, 2u, 1, blob);
    CHECK(!chw.empty());
    detail::record_crop_to_chw(cmd, crop_u8, in_u8, chw, src_w, src_h, ch, pad, border_replicate, transform_id);

    ncnn::Mat chw_dl;
    cmd.record_clone(chw, chw_dl, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(chw_dl.data != nullptr);

    const auto* got_chw = static_cast<const uint16_t*>(chw_dl.data);
    for (int dy = 0; dy < dst_h; ++dy) {
        for (int dx = 0; dx < dst_w; ++dx) {
            const auto [tx, ty] = ref_inv_dihedral(dx, dy, tile_w, tile_h, transform_id);
            const int sx = ref_map_coord(tx, tile_x, src_w, border_replicate);
            const int sy = ref_map_coord(ty, tile_y, src_h, border_replicate);
            const size_t src_base = (static_cast<size_t>(sy) * static_cast<size_t>(src_w) + static_cast<size_t>(sx)) *
                                    static_cast<size_t>(ch);
            const size_t px = static_cast<size_t>(dy) * static_cast<size_t>(dst_w) + static_cast<size_t>(dx);
            for (int c = 0; c < ch; ++c) {
                const uint8_t want_b = src[src_base + static_cast<size_t>(c)];
                const uint16_t got_h = got_chw[static_cast<size_t>(c) * chw.cstep + px];
                CHECK(quantize_f16_to_u8(got_h) == want_b);
            }
        }
    }
}

void test_blend_tile(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, const ncnn::Option& opt,
                     const ncnn::Pipeline* clear_pipe, const ncnn::Pipeline* blend_pipe, int out_w, int out_h, int ch,
                     int transform_id) {
    const int dst_row0 = 2;
    const int band_h = out_h - dst_row0;
    const size_t acc_elems = static_cast<size_t>(band_h) * static_cast<size_t>(out_w) * static_cast<size_t>(ch);
    const size_t weight_elems = static_cast<size_t>(band_h) * static_cast<size_t>(out_w);

    struct TileSpec {
        int out_x;
        int out_y;
        int tile_w;
        int tile_h;
        int src_w;
        int src_h;
        int src_off_x;
        int src_off_y;
        int overlap;
        float weight_scale;
    };
    const TileSpec tiles[] = {
        {0, 0, std::min(70, out_w), out_h, std::min(70, out_w) + 4, out_h + 2, 2, 1, 8, 1.0f},
        {std::max(0, out_w - 69), 1, std::min(69, out_w), out_h - 1, std::min(69, out_w) + 2, out_h + 1, 1, 1, 8, 0.5f},
    };

    std::vector<float> ref_acc(acc_elems, 0.0f);
    std::vector<float> ref_w(weight_elems, 0.0f);

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::Option local_opt = opt;

    ncnn::VkMat acc_gpu;
    acc_gpu.create(static_cast<int>(acc_elems), 4u, blob);
    ncnn::VkMat weight_gpu;
    weight_gpu.create(static_cast<int>(weight_elems), 4u, blob);
    CHECK(!acc_gpu.empty() && !weight_gpu.empty());
    detail::record_clear_acc_weight(cmd, clear_pipe, acc_gpu, static_cast<int>(acc_elems), weight_gpu,
                                    static_cast<int>(weight_elems));

    for (size_t ti = 0; ti < std::size(tiles); ++ti) {
        const auto& t = tiles[ti];
        const bool swap_wh = (transform_id & 1) != 0;
        const int buf_w = swap_wh ? t.src_h : t.src_w;
        const int buf_h = swap_wh ? t.src_w : t.src_h;

        ncnn::VkMat src_gpu;
        src_gpu.create(buf_w, buf_h, ch, 2u, 1, blob);
        CHECK(!src_gpu.empty());
        const size_t cstep = src_gpu.cstep;
        std::vector<uint16_t> src_host(cstep * static_cast<size_t>(ch), 0);
        for (int c = 0; c < ch; ++c) {
            for (int y = 0; y < buf_h; ++y) {
                for (int x = 0; x < buf_w; ++x) {
                    const float val =
                        static_cast<float>(((x * 17 + y * 31 + c * 13 + static_cast<int>(ti) * 7) % 241) + 1) / 255.0f;
                    src_host[static_cast<size_t>(c) * cstep + static_cast<size_t>(y * buf_w + x)] =
                        ncnn::float32_to_float16(val);
                }
            }
        }
        ncnn::Mat src_cpu(buf_w, buf_h, ch, src_host.data(), 2u, 1);
        src_cpu.cstep = cstep;
        ncnn::VkMat staged_src;
        cmd.record_clone(src_cpu, staged_src, local_opt);
        keep.push_back(staged_src);

        detail::BlendTileParams bp{};
        bp.tile_out_inner_w = t.tile_w;
        bp.tile_out_inner_h = t.tile_h;
        bp.channels = ch;
        bp.out_width = out_w;
        bp.out_height = out_h;
        bp.out_x = t.out_x;
        bp.out_y = t.out_y;
        bp.overlap_scaled = t.overlap;
        bp.tile_out_full_w = t.src_w;
        bp.tile_out_full_h = t.src_h;
        bp.src_offset_x = t.src_off_x;
        bp.src_offset_y = t.src_off_y;
        bp.dst_row0 = dst_row0;
        bp.clip_y0 = dst_row0;
        bp.clip_y1 = out_h;
        bp.transform_id = transform_id;
        bp.weight_scale = t.weight_scale;

        detail::record_blend_tile(cmd, blend_pipe, staged_src, acc_gpu, weight_gpu, bp);

        const int y_start = std::max(0, bp.clip_y0 - bp.out_y);
        const int y_end = std::min(bp.tile_out_inner_h, bp.clip_y1 - bp.out_y);
        for (int gy = y_start; gy < y_end; ++gy) {
            const int out_py = bp.out_y + gy;
            const int src_y = bp.src_offset_y + gy;
            if (out_py < 0 || out_py >= out_h || src_y < 0 || src_y >= t.src_h) continue;
            const float wy = ref_blend_weight(gy, t.tile_h, t.overlap, t.out_y, out_h) * t.weight_scale;
            for (int gx = 0; gx < t.tile_w; ++gx) {
                const int out_px = bp.out_x + gx;
                const int src_x = bp.src_offset_x + gx;
                if (out_px < 0 || out_px >= out_w || src_x < 0 || src_x >= t.src_w) continue;
                const float w = ref_blend_weight(gx, t.tile_w, t.overlap, t.out_x, out_w) * wy;
                const auto [tx, ty] = ref_fwd_dihedral(src_x, src_y, t.src_w, t.src_h, transform_id);
                const size_t src_xy = static_cast<size_t>(ty) * static_cast<size_t>(buf_w) + static_cast<size_t>(tx);
                const size_t dst_px =
                    static_cast<size_t>(out_py - dst_row0) * static_cast<size_t>(out_w) + static_cast<size_t>(out_px);
                for (int c = 0; c < ch; ++c) {
                    const float v = ncnn::float16_to_float32(src_host[static_cast<size_t>(c) * cstep + src_xy]);
                    ref_acc[dst_px * static_cast<size_t>(ch) + static_cast<size_t>(c)] += v * w;
                }
                ref_w[dst_px] += w;
            }
        }
    }

    ncnn::Mat acc_dl;
    cmd.record_clone(acc_gpu, acc_dl, local_opt);
    ncnn::Mat w_dl;
    cmd.record_clone(weight_gpu, w_dl, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(acc_dl.data != nullptr && w_dl.data != nullptr);

    const auto* got_acc = static_cast<const float*>(acc_dl.data);
    const auto* got_w = static_cast<const float*>(w_dl.data);
    for (size_t i = 0; i < acc_elems; ++i) {
        CHECK(std::fabs(got_acc[i] - ref_acc[i]) <= 1.0f / 256.0f);
    }
    for (size_t i = 0; i < weight_elems; ++i) {
        CHECK(std::fabs(got_w[i] - ref_w[i]) <= 1e-4f);
    }
}

void test_normalize_and_quantize(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, ncnn::VkAllocator* staging,
                                 const ncnn::Option& opt, const ncnn::Pipeline* norm_pipe,
                                 const ncnn::Pipeline* norm_quant_pipe, int total_pixels, int ch) {
    const size_t total_floats = static_cast<size_t>(total_pixels) * static_cast<size_t>(ch);
    std::vector<float> src(total_floats);
    std::vector<float> weights(static_cast<size_t>(total_pixels));

    for (int px = 0; px < total_pixels; ++px) {
        if (px == 0 || px == total_pixels - 1 || (px % 37) == 5) {
            weights[static_cast<size_t>(px)] = (px % 2 == 0) ? 0.0f : 1e-7f;
        } else {
            weights[static_cast<size_t>(px)] = 0.25f + static_cast<float>((px * 19) % 31) * 0.1f;
        }
        for (int c = 0; c < ch; ++c) {
            const float norm_val = static_cast<float>(((px * 43 + c * 71 + 13) % 256)) / 255.0f;
            const float w = weights[static_cast<size_t>(px)];
            src[static_cast<size_t>(px) * static_cast<size_t>(ch) + static_cast<size_t>(c)] =
                (w > 1e-6f) ? (norm_val * w) : 42.0f;
        }
    }

    ncnn::VkCompute cmd(vkdev);
    std::vector<ncnn::VkMat> keep;
    ncnn::Option local_opt = opt;

    ncnn::VkMat src_norm_gpu;
    CHECK(detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float), 4u, local_opt, src_norm_gpu,
                                  keep));
    ncnn::VkMat src_quant_gpu;
    CHECK(detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float), 4u, local_opt, src_quant_gpu,
                                  keep));
    ncnn::VkMat w_gpu;
    CHECK(detail::stage_raw_input(cmd, staging, weights.data(), weights.size() * sizeof(float), 4u, local_opt, w_gpu,
                                  keep));

    {
        std::vector<ncnn::VkMat> bindings = {src_norm_gpu, w_gpu};
        std::vector<ncnn::vk_constant_type> constants(2);
        constants[0].i = total_pixels;
        constants[1].i = ch;
        ncnn::VkMat dispatcher;
        dispatcher.w = total_pixels;
        dispatcher.h = 1;
        dispatcher.c = 1;
        cmd.record_pipeline(norm_pipe, bindings, constants, dispatcher);
    }

    ncnn::VkMat out_u8;
    out_u8.create(static_cast<int>((total_floats + 3u) / 4u), 4u, blob);
    CHECK(!out_u8.empty());
    {
        std::vector<ncnn::VkMat> bindings = {src_quant_gpu, w_gpu, out_u8};
        std::vector<ncnn::vk_constant_type> constants(2);
        constants[0].i = total_pixels;
        constants[1].i = ch;
        ncnn::VkMat dispatcher;
        dispatcher.w = (ch == 3) ? ((total_pixels + 3) / 4) : ((static_cast<int>(total_floats) + 3) / 4);
        dispatcher.h = 1;
        dispatcher.c = 1;
        cmd.record_pipeline(norm_quant_pipe, bindings, constants, dispatcher);
    }

    ncnn::Mat norm_dl;
    cmd.record_clone(src_norm_gpu, norm_dl, local_opt);
    ncnn::Mat u8_dl = detail::record_u8_download(cmd, out_u8, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(norm_dl.data != nullptr && u8_dl.data != nullptr);

    const auto* got_norm = static_cast<const float*>(norm_dl.data);
    const auto* got_u8 = static_cast<const uint8_t*>(u8_dl.data);
    for (int px = 0; px < total_pixels; ++px) {
        const float w = weights[static_cast<size_t>(px)];
        for (int c = 0; c < ch; ++c) {
            const size_t idx = static_cast<size_t>(px) * static_cast<size_t>(ch) + static_cast<size_t>(c);
            if (w <= 1e-6f) {
                CHECK(got_norm[idx] == 0.0f);
                CHECK(got_u8[idx] == 0u);
            } else {
                const float want_f = src[idx] / w;
                CHECK(std::fabs(got_norm[idx] - want_f) <= 1e-5f);
                const float scaled = std::clamp(src[idx] * (255.0f / w), 0.0f, 255.0f);
                const uint8_t want_u8 =
                    static_cast<uint8_t>(std::clamp(static_cast<int>(std::floor(scaled + 0.5f)), 0, 255));
                CHECK(got_u8[idx] == want_u8);
            }
        }
    }
}

} // namespace
#endif

int main() {
#if !NCNN_VULKAN
    std::println("test_gpu_layout_shaders: SKIP (NCNN_VULKAN=0)");
    return 0;
#else
    if (ncnn::create_gpu_instance() != 0 || ncnn::get_gpu_count() <= 0) {
        std::println("test_gpu_layout_shaders: SKIP (no Vulkan device)");
        return 0;
    }

    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
    CHECK(vkdev != nullptr);
    if (vkdev->info.type() != 1 && std::getenv("UPIX_GPU_DIRECT_STAGING") == nullptr) {
        CHECK(!detail::should_use_direct_staging_shaders(vkdev->info));
    }

    ncnn::VkAllocator* blob = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();
    CHECK(blob != nullptr && staging != nullptr);

    ncnn::Option opt;
    opt.use_vulkan_compute = true;
    upix::apply_profile(opt, upix::GpuPrecisionProfile::Integrated);
    opt.blob_vkallocator = blob;
    opt.workspace_vkallocator = blob;
    opt.staging_vkallocator = staging;

    auto hwc_to_chw = detail::acquire_custom_pipeline(
        vkdev, opt, detail::CustomShader::HwcToChw, detail::kHwcToChwComp, 256, 1, 1);
    auto chw_to_hwc = detail::acquire_custom_pipeline(
        vkdev, opt, detail::CustomShader::ChwToHwc, detail::kChwToHwcComp, 256, 1, 1);
    auto hwc_u8_to_chw = detail::acquire_custom_pipeline(
        vkdev, opt, detail::CustomShader::HwcU8ToChw, detail::kHwcU8ToChwComp, 256, 1, 1);
    auto chw_to_hwc_u8 = detail::acquire_custom_pipeline(
        vkdev, opt, detail::CustomShader::ChwToHwcU8, detail::kChwToHwcU8Comp, 256, 1, 1);
    auto crop_u8_to_chw = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::HwcCropU8ToChw,
                                                          detail::kHwcCropU8ToChwComp, 32, 8, 1);
    auto clear_pipe =
        detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::Clear, detail::kClearComp, 256, 1, 1);
    auto blend_pipe =
        detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::BlendTile, detail::kBlendTileComp, 32, 8, 1);
    auto norm_pipe = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::NormalizeByWeight,
                                                     detail::kNormalizeByWeightComp, 256, 1, 1);
    auto norm_quant_pipe = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::NormalizeQuantizeByWeight,
                                                           detail::kNormalizeQuantizeByWeightComp, 256, 1, 1);
    CHECK(hwc_to_chw != nullptr);
    CHECK(chw_to_hwc != nullptr);
    CHECK(hwc_u8_to_chw != nullptr);
    CHECK(chw_to_hwc_u8 != nullptr);
    CHECK(crop_u8_to_chw != nullptr);
    CHECK(clear_pipe != nullptr);
    CHECK(blend_pipe != nullptr);
    CHECK(norm_pipe != nullptr);
    CHECK(norm_quant_pipe != nullptr);

    const std::pair<int, int> dims[] = {
        {1, 1}, {2, 1}, {3, 1}, {4, 1}, {5, 1},
        {5, 3}, {8, 4}, {257, 17}, {512, 512},
    };

    for (int ch : {1, 3, 4}) {
        for (auto [w, h] : dims) {
            test_float_roundtrip(vkdev, blob, staging, opt,
                                 hwc_to_chw.get(), chw_to_hwc.get(), w, h, ch);
            test_u8_roundtrip(vkdev, blob, staging, opt,
                              hwc_u8_to_chw.get(), chw_to_hwc_u8.get(), w, h, ch);
        }
        test_odd_cstep_fallbacks(vkdev, blob, staging, opt,
                                 chw_to_hwc.get(), chw_to_hwc_u8.get(), 5, 3, ch);

        for (int t : {0, 1, 2, 4, 6}) {
            // Interior + partial right-edge workgroup (70 = 64 + 6)
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 130, 20, 5, 3, 70, 11, ch, false, t);
            // Odd tile width fallback
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 130, 20, 3, 1, 65, 9, ch, false, t);
            // Border-clamped / mirrored workgroups (replicate=false and true)
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, false, t);
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, true, t);
        }

        for (int t : {0, 2, 4, 6}) {
            test_blend_tile(vkdev, blob, opt, clear_pipe.get(), blend_pipe.get(), 131, 13, ch, t);
            test_blend_tile(vkdev, blob, opt, clear_pipe.get(), blend_pipe.get(), 64, 10, ch, t);
        }

        for (int total_pixels : {1, 2, 3, 4, 5, 17, 255, 256, 257, 1023, 1024, 1025, 1300}) {
            test_normalize_and_quantize(vkdev, blob, staging, opt, norm_pipe.get(), norm_quant_pipe.get(), total_pixels,
                                        ch);
        }
    }

    hwc_to_chw.reset();
    chw_to_hwc.reset();
    hwc_u8_to_chw.reset();
    chw_to_hwc_u8.reset();
    crop_u8_to_chw.reset();
    clear_pipe.reset();
    blend_pipe.reset();
    norm_pipe.reset();
    norm_quant_pipe.reset();
    vkdev->reclaim_blob_allocator(blob);
    vkdev->reclaim_staging_allocator(staging);
    ncnn::destroy_gpu_instance();

    std::println("test_gpu_layout_shaders: all OK");
    return 0;
#endif
}
