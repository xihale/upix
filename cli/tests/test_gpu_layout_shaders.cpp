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

void test_clear_acc_weight(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, const ncnn::Option& opt,
                           const ncnn::Pipeline* clear_pipe, int acc_elems, int weight_elems) {
    constexpr int kGuardElems = 16;
    const int acc_cap = std::max(acc_elems, 0) + kGuardElems;
    const int weight_cap = std::max(weight_elems, 0) + kGuardElems;

    std::vector<float> acc_init(static_cast<size_t>(acc_cap));
    for (int i = 0; i < acc_cap; ++i) {
        acc_init[static_cast<size_t>(i)] = 123.5f + static_cast<float>(i % 97);
    }
    std::vector<float> weight_init(static_cast<size_t>(weight_cap));
    for (int i = 0; i < weight_cap; ++i) {
        weight_init[static_cast<size_t>(i)] = -77.25f - static_cast<float>(i % 89);
    }

    ncnn::VkCompute cmd(vkdev);
    ncnn::Option local_opt = opt;
    ncnn::Mat acc_cpu(acc_cap, acc_init.data(), 4u, 1);
    ncnn::Mat weight_cpu(weight_cap, weight_init.data(), 4u, 1);

    ncnn::VkMat acc_gpu;
    ncnn::VkMat weight_gpu;
    cmd.record_clone(acc_cpu, acc_gpu, local_opt);
    cmd.record_clone(weight_cpu, weight_gpu, local_opt);
    CHECK(!acc_gpu.empty() && !weight_gpu.empty());

    detail::record_clear_acc_weight(cmd, clear_pipe, acc_gpu, acc_elems, weight_gpu, weight_elems);

    ncnn::Mat acc_dl;
    ncnn::Mat weight_dl;
    cmd.record_clone(acc_gpu, acc_dl, local_opt);
    cmd.record_clone(weight_gpu, weight_dl, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(acc_dl.data != nullptr && weight_dl.data != nullptr);

    const auto* got_acc = static_cast<const float*>(acc_dl.data);
    for (int i = 0; i < acc_cap; ++i) {
        if (i < acc_elems) {
            CHECK(got_acc[i] == 0.0f);
        } else {
            CHECK(got_acc[i] == acc_init[static_cast<size_t>(i)]);
        }
    }

    const auto* got_weight = static_cast<const float*>(weight_dl.data);
    for (int i = 0; i < weight_cap; ++i) {
        if (i < weight_elems) {
            CHECK(got_weight[i] == 0.0f);
        } else {
            CHECK(got_weight[i] == weight_init[static_cast<size_t>(i)]);
        }
    }
    (void)blob;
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

void test_crop_u8_rgba_to_rgb_parity(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, ncnn::VkAllocator* staging,
                                     const ncnn::Option& opt, const ncnn::Pipeline* hwc_crop_u8_to_chw) {
    struct CropCase {
        int img_w;
        int img_h;
        int x0;
        int y0;
        int tw;
        int th;
        bool border_replicate;
    };
    const CropCase cases[] = {
        {16, 12, 0, 0, 16, 12, false},  {17, 13, 3, 2, 11, 9, false}, {17, 13, 0, 0, 7, 5, false},
        {17, 13, -2, -1, 13, 11, true}, {17, 13, 10, 7, 11, 9, true}, {3, 3, 0, 0, 1, 1, false},
        {5, 4, 1, 1, 4, 3, false},
    };

    for (const auto& cs : cases) {
        const size_t pixels = static_cast<size_t>(cs.img_w) * static_cast<size_t>(cs.img_h);
        std::vector<uint8_t> rgba(pixels * 4u);
        std::vector<uint8_t> rgb(pixels * 3u);
        for (size_t p = 0; p < pixels; ++p) {
            const uint8_t r = static_cast<uint8_t>((p * 37u + 11u) & 0xFFu);
            const uint8_t g = static_cast<uint8_t>((p * 73u + 29u) & 0xFFu);
            const uint8_t b = static_cast<uint8_t>((p * 19u + 53u) & 0xFFu);
            const uint8_t a = static_cast<uint8_t>((p * 97u + 7u) & 0xFFu);
            rgba[p * 4u + 0u] = r;
            rgba[p * 4u + 1u] = g;
            rgba[p * 4u + 2u] = b;
            rgba[p * 4u + 3u] = a;
            rgb[p * 3u + 0u] = r;
            rgb[p * 3u + 1u] = g;
            rgb[p * 3u + 2u] = b;
        }

        for (int tta = 0; tta < 8; ++tta) {
            const bool transpose = (tta & 1) != 0;
            const int dst_w = transpose ? cs.th : cs.tw;
            const int dst_h = transpose ? cs.tw : cs.th;

            ncnn::VkCompute cmd(vkdev);
            std::vector<ncnn::VkMat> keep;
            ncnn::VkMat in_rgba;
            ncnn::VkMat in_rgb;
            ncnn::Option local_opt = opt;
            CHECK(detail::stage_u8_input(cmd, staging, rgba.data(), rgba.size(), local_opt, in_rgba, keep));
            CHECK(detail::stage_u8_input(cmd, staging, rgb.data(), rgb.size(), local_opt, in_rgb, keep));

            ncnn::VkMat chw_from_rgba;
            ncnn::VkMat chw_from_rgb;
            chw_from_rgba.create(dst_w, dst_h, 3, 2u, 1, blob);
            chw_from_rgb.create(dst_w, dst_h, 3, 2u, 1, blob);
            CHECK(!chw_from_rgba.empty() && !chw_from_rgb.empty());

            detail::TilePadInfo pad_info{};
            pad_info.in_w = cs.tw;
            pad_info.in_h = cs.th;
            pad_info.tile_x = cs.x0;
            pad_info.tile_y = cs.y0;
            pad_info.net_in_w = cs.tw;
            pad_info.net_in_h = cs.th;
            pad_info.net_tile_x = cs.x0;
            pad_info.net_tile_y = cs.y0;

            detail::record_crop_to_chw(cmd, hwc_crop_u8_to_chw, in_rgba, chw_from_rgba, cs.img_w, cs.img_h, 3, pad_info,
                                       cs.border_replicate, tta, /*src_channels=*/4);
            detail::record_crop_to_chw(cmd, hwc_crop_u8_to_chw, in_rgb, chw_from_rgb, cs.img_w, cs.img_h, 3, pad_info,
                                       cs.border_replicate, tta, /*src_channels=*/3);

            ncnn::Mat dl_rgba;
            ncnn::Mat dl_rgb;
            cmd.record_clone(chw_from_rgba, dl_rgba, local_opt);
            cmd.record_clone(chw_from_rgb, dl_rgb, local_opt);
            CHECK(cmd.submit_and_wait() == 0);
            CHECK(dl_rgba.data != nullptr && dl_rgb.data != nullptr);
            CHECK(dl_rgba.cstep == dl_rgb.cstep);

            const auto* got = static_cast<const uint16_t*>(dl_rgba.data);
            const auto* ref = static_cast<const uint16_t*>(dl_rgb.data);
            const size_t plane = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
            for (int c = 0; c < 3; ++c) {
                for (size_t px = 0; px < plane; ++px) {
                    const size_t idx = static_cast<size_t>(c) * dl_rgba.cstep + px;
                    CHECK(got[idx] == ref[idx]);
                }
            }
        }
    }
}

void test_normalize_quantize_rgb_to_rgba_stride(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob,
                                                ncnn::VkAllocator* staging, const ncnn::Option& opt,
                                                const ncnn::Pipeline* norm_quant) {
    const int pixel_counts[] = {1, 2, 3, 4, 5, 7, 15, 16, 32, 37 * 29};
    for (int total_pixels : pixel_counts) {
        const size_t rgb_elems = static_cast<size_t>(total_pixels) * 3u;
        std::vector<float> accum(rgb_elems);
        std::vector<float> weight(static_cast<size_t>(total_pixels));
        for (int p = 0; p < total_pixels; ++p) {
            const float w = 0.25f + static_cast<float>((p * 13) % 7) * 0.5f;
            weight[static_cast<size_t>(p)] = (p % 19 == 0) ? 0.0f : w;
            for (int c = 0; c < 3; ++c) {
                const float norm_val = static_cast<float>((p * 41 + c * 83 + 17) % 256) / 255.0f;
                accum[static_cast<size_t>(p) * 3u + static_cast<size_t>(c)] =
                    norm_val * (weight[static_cast<size_t>(p)] > 0.0f ? weight[static_cast<size_t>(p)] : 1.0f);
            }
        }

        ncnn::VkCompute cmd(vkdev);
        std::vector<ncnn::VkMat> keep;
        ncnn::VkMat accum_vk;
        ncnn::VkMat weight_vk;
        ncnn::Option local_opt = opt;
        CHECK(detail::stage_raw_input(cmd, staging, accum.data(), accum.size() * sizeof(float), 4u, local_opt, accum_vk,
                                      keep));
        CHECK(detail::stage_raw_input(cmd, staging, weight.data(), weight.size() * sizeof(float), 4u, local_opt,
                                      weight_vk, keep));

        ncnn::VkMat out_rgb;
        ncnn::VkMat out_rgba;
        out_rgb.create(static_cast<int>((rgb_elems + 3u) / 4u), 4u, blob);
        out_rgba.create(total_pixels, 4u, blob);
        CHECK(!out_rgb.empty() && !out_rgba.empty());

        detail::record_normalize_quantize_by_weight(cmd, norm_quant, accum_vk, weight_vk, out_rgb, total_pixels, 3,
                                                    /*out_channels=*/3);
        detail::record_normalize_quantize_by_weight(cmd, norm_quant, accum_vk, weight_vk, out_rgba, total_pixels, 3,
                                                    /*out_channels=*/4);

        ncnn::Mat dl_rgb = detail::record_u8_download(cmd, out_rgb, local_opt);
        ncnn::Mat dl_rgba = detail::record_u8_download(cmd, out_rgba, local_opt);
        CHECK(cmd.submit_and_wait() == 0);
        CHECK(dl_rgb.data != nullptr && dl_rgba.data != nullptr);

        const auto* ref = static_cast<const uint8_t*>(dl_rgb.data);
        const auto* got = static_cast<const uint8_t*>(dl_rgba.data);
        for (int p = 0; p < total_pixels; ++p) {
            CHECK(got[static_cast<size_t>(p) * 4u + 0u] == ref[static_cast<size_t>(p) * 3u + 0u]);
            CHECK(got[static_cast<size_t>(p) * 4u + 1u] == ref[static_cast<size_t>(p) * 3u + 1u]);
            CHECK(got[static_cast<size_t>(p) * 4u + 2u] == ref[static_cast<size_t>(p) * 3u + 2u]);
            CHECK(got[static_cast<size_t>(p) * 4u + 3u] == 0u);
        }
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

void test_crop_f32_to_chw(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, ncnn::VkAllocator* staging,
                          const ncnn::Option& opt, const ncnn::Pipeline* crop_f32, int src_w, int src_h, int tile_x,
                          int tile_y, int tile_w, int tile_h, int src_ch, int dst_ch, bool border_replicate,
                          int transform_id) {
    const size_t src_total = static_cast<size_t>(src_w) * static_cast<size_t>(src_h) * static_cast<size_t>(src_ch);
    std::vector<float> src(src_total);
    for (size_t i = 0; i < src_total; ++i) {
        src[i] = static_cast<float>((i * 59 + 23) % 251) / 251.0f;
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
    ncnn::VkMat in_f32;
    ncnn::Option local_opt = opt;
    CHECK(detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float), 4u, local_opt, in_f32, keep));

    ncnn::VkMat chw;
    chw.create(dst_w, dst_h, dst_ch, 2u, 1, blob);
    CHECK(!chw.empty());
    detail::record_crop_to_chw(cmd, crop_f32, in_f32, chw, src_w, src_h, dst_ch, pad, border_replicate, transform_id,
                               src_ch);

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
                                    static_cast<size_t>(src_ch);
            const size_t px = static_cast<size_t>(dy) * static_cast<size_t>(dst_w) + static_cast<size_t>(dx);
            for (int c = 0; c < dst_ch; ++c) {
                const float want_f =
                    ncnn::float16_to_float32(ncnn::float32_to_float16(src[src_base + static_cast<size_t>(c)]));
                const float got_f = ncnn::float16_to_float32(got_chw[static_cast<size_t>(c) * chw.cstep + px]);
                CHECK(std::fabs(got_f - want_f) <= 1.0f / 512.0f);
            }
        }
    }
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
                                 const ncnn::Pipeline* norm_to_dst_pipe, const ncnn::Pipeline* norm_quant_pipe,
                                 int total_pixels, int ch) {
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

    ncnn::VkMat out_to_dst_staging;
    out_to_dst_staging.create(static_cast<int>(total_floats), 4u, 1, staging);
    CHECK(!out_to_dst_staging.empty() && out_to_dst_staging.mapped_ptr() != nullptr);
    {
        std::vector<ncnn::VkMat> bindings = {src_quant_gpu, w_gpu, out_to_dst_staging};
        std::vector<ncnn::vk_constant_type> constants(2);
        constants[0].i = total_pixels;
        constants[1].i = ch;
        ncnn::VkMat dispatcher;
        dispatcher.w = total_pixels;
        dispatcher.h = 1;
        dispatcher.c = 1;
        cmd.record_pipeline(norm_to_dst_pipe, bindings, constants, dispatcher);
    }

    ncnn::VkMat out_u8;
    out_u8.create(static_cast<int>((total_floats + 3u) / 4u), 4u, blob);
    CHECK(!out_u8.empty());
    detail::record_normalize_quantize_by_weight(cmd, norm_quant_pipe, src_quant_gpu, w_gpu, out_u8, total_pixels, ch,
                                                ch);

    ncnn::Mat norm_dl;
    cmd.record_clone(src_norm_gpu, norm_dl, local_opt);
    ncnn::Mat u8_dl = detail::record_u8_download(cmd, out_u8, local_opt);
    CHECK(cmd.submit_and_wait() == 0);
    CHECK(norm_dl.data != nullptr && u8_dl.data != nullptr);
    out_to_dst_staging.allocator->invalidate(out_to_dst_staging.data);

    const auto* got_norm = static_cast<const float*>(norm_dl.data);
    const auto* got_norm_to_dst = static_cast<const float*>(out_to_dst_staging.mapped_ptr());
    const auto* got_u8 = static_cast<const uint8_t*>(u8_dl.data);
    for (int px = 0; px < total_pixels; ++px) {
        const float w = weights[static_cast<size_t>(px)];
        for (int c = 0; c < ch; ++c) {
            const size_t idx = static_cast<size_t>(px) * static_cast<size_t>(ch) + static_cast<size_t>(c);
            if (w <= 1e-6f) {
                CHECK(got_norm[idx] == 0.0f);
                CHECK(got_norm_to_dst[idx] == 0.0f);
                CHECK(got_u8[idx] == 0u);
            } else {
                const float want_f = src[idx] / w;
                CHECK(std::fabs(got_norm[idx] - want_f) <= 1e-5f);
                CHECK(std::fabs(got_norm_to_dst[idx] - want_f) <= 1e-5f);
                const float scaled = std::clamp(src[idx] * (255.0f / w), 0.0f, 255.0f);
                const uint8_t want_u8 =
                    static_cast<uint8_t>(std::clamp(static_cast<int>(std::floor(scaled + 0.5f)), 0, 255));
                CHECK(got_u8[idx] == want_u8);
            }
        }
    }
}

void test_stage_input_for_device(ncnn::VulkanDevice* vkdev, ncnn::VkAllocator* blob, ncnn::VkAllocator* staging,
                                 const ncnn::Option& opt, const ncnn::Pipeline* hwc_to_chw,
                                 const ncnn::Pipeline* hwc_u8_to_chw) {
    // Non-multiple-of-4 sizes exercise trailing 4-byte word padding on u8.
    const std::pair<int, int> sizes[] = {{1, 1}, {3, 1}, {5, 3}};
    for (int ch : {1, 3, 4}) {
        for (auto [w, h] : sizes) {
            const size_t plane = static_cast<size_t>(w) * static_cast<size_t>(h);
            const size_t total = plane * static_cast<size_t>(ch);
            std::vector<float> src_f(total);
            std::vector<uint8_t> src_u8(total);
            for (size_t i = 0; i < total; ++i) {
                src_u8[i] = static_cast<uint8_t>((i * 53u + 11u) & 0xFFu);
                src_f[i] = static_cast<float>(src_u8[i]) / 255.0f;
            }

            ncnn::Option local_opt = opt;

            // Direct staging accepts nullptr cmd and nullptr keepalive, leaves a
            // provided keepalive vector empty, and sets HOST_WRITE/HOST_BIT.
            {
                ncnn::VkMat direct_f;
                std::vector<ncnn::VkMat> empty_keep;
                CHECK(detail::stage_raw_input_for_device(nullptr, staging, src_f.data(), total * sizeof(float), 4u,
                                                         local_opt, direct_f, &empty_keep,
                                                         /*use_direct_staging=*/true));
                CHECK(!direct_f.empty() && direct_f.data != nullptr);
                CHECK(empty_keep.empty());
                CHECK(direct_f.data->access_flags == VK_ACCESS_HOST_WRITE_BIT);
                CHECK(direct_f.data->stage_flags == VK_PIPELINE_STAGE_HOST_BIT);

                ncnn::VkMat direct_u8;
                CHECK(detail::stage_u8_input_for_device(nullptr, staging, src_u8.data(), total, local_opt, direct_u8,
                                                        nullptr, /*use_direct_staging=*/true));
                CHECK(!direct_u8.empty() && direct_u8.data != nullptr);
                const size_t padded_bytes = (total + 3u) & ~size_t(3u);
                CHECK(static_cast<size_t>(direct_u8.w) == padded_bytes);
                CHECK(direct_u8.data->access_flags == VK_ACCESS_HOST_WRITE_BIT);
                CHECK(direct_u8.data->stage_flags == VK_PIPELINE_STAGE_HOST_BIT);

                // Cloned staging rejects nullptr cmd or nullptr keepalive.
                ncnn::VkMat rejected;
                ncnn::VkCompute dummy_cmd(vkdev);
                CHECK(!detail::stage_raw_input_for_device(nullptr, staging, src_f.data(), total * sizeof(float), 4u,
                                                          local_opt, rejected, &empty_keep,
                                                          /*use_direct_staging=*/false));
                CHECK(!detail::stage_raw_input_for_device(&dummy_cmd, staging, src_f.data(), total * sizeof(float), 4u,
                                                          local_opt, rejected, nullptr, /*use_direct_staging=*/false));
                CHECK(!detail::stage_u8_input_for_device(nullptr, staging, src_u8.data(), total, local_opt, rejected,
                                                         &empty_keep, /*use_direct_staging=*/false));
                CHECK(!detail::stage_u8_input_for_device(&dummy_cmd, staging, src_u8.data(), total, local_opt, rejected,
                                                         nullptr, /*use_direct_staging=*/false));

                // Compare direct vs cloned staging outputs through both layout shaders.
                ncnn::VkCompute cmd(vkdev);
                std::vector<ncnn::VkMat> cloned_keep;
                ncnn::VkMat cloned_f;
                CHECK(detail::stage_raw_input_for_device(&cmd, staging, src_f.data(), total * sizeof(float), 4u,
                                                         local_opt, cloned_f, &cloned_keep,
                                                         /*use_direct_staging=*/false));
                CHECK(cloned_keep.size() == 1u);

                ncnn::VkMat cloned_u8;
                CHECK(detail::stage_u8_input_for_device(&cmd, staging, src_u8.data(), total, local_opt, cloned_u8,
                                                        &cloned_keep, /*use_direct_staging=*/false));
                CHECK(cloned_keep.size() == 2u);

                ncnn::VkMat chw_f_direct, chw_f_cloned, chw_u8_direct, chw_u8_cloned;
                chw_f_direct.create(w, h, ch, 2u, 1, blob);
                chw_f_cloned.create(w, h, ch, 2u, 1, blob);
                chw_u8_direct.create(w, h, ch, 2u, 1, blob);
                chw_u8_cloned.create(w, h, ch, 2u, 1, blob);
                detail::record_hwc_to_chw(cmd, hwc_to_chw, direct_f, chw_f_direct, w, h, ch);
                detail::record_hwc_to_chw(cmd, hwc_to_chw, cloned_f, chw_f_cloned, w, h, ch);
                detail::record_hwc_u8_to_chw(cmd, hwc_u8_to_chw, direct_u8, chw_u8_direct, w, h, ch);
                detail::record_hwc_u8_to_chw(cmd, hwc_u8_to_chw, cloned_u8, chw_u8_cloned, w, h, ch);

                ncnn::Mat dl_f_direct, dl_f_cloned, dl_u8_direct, dl_u8_cloned;
                cmd.record_clone(chw_f_direct, dl_f_direct, local_opt);
                cmd.record_clone(chw_f_cloned, dl_f_cloned, local_opt);
                cmd.record_clone(chw_u8_direct, dl_u8_direct, local_opt);
                cmd.record_clone(chw_u8_cloned, dl_u8_cloned, local_opt);
                CHECK(cmd.submit_and_wait() == 0);

                const auto* pf_d = static_cast<const uint16_t*>(dl_f_direct.data);
                const auto* pf_c = static_cast<const uint16_t*>(dl_f_cloned.data);
                const auto* pu_d = static_cast<const uint16_t*>(dl_u8_direct.data);
                const auto* pu_c = static_cast<const uint16_t*>(dl_u8_cloned.data);
                for (int c = 0; c < ch; ++c) {
                    for (size_t px = 0; px < plane; ++px) {
                        const size_t idx = static_cast<size_t>(c) * chw_f_direct.cstep + px;
                        CHECK(pf_d[idx] == pf_c[idx]);
                        CHECK(pu_d[idx] == pu_c[idx]);
                    }
                }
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
    auto crop_f32_to_chw = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::HwcCropToChw,
                                                           detail::kHwcCropToChwComp, 32, 8, 1);
    auto crop_u8_to_chw = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::HwcCropU8ToChw,
                                                          detail::kHwcCropU8ToChwComp, 32, 8, 1);
    auto clear_pipe =
        detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::Clear, detail::kClearComp, 256, 1, 1);
    auto blend_pipe =
        detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::BlendTile, detail::kBlendTileComp, 32, 8, 1);
    auto norm_pipe = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::NormalizeByWeight,
                                                     detail::kNormalizeByWeightComp, 256, 1, 1);
    auto norm_to_dst_pipe = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::NormalizeByWeightToDst,
                                                            detail::kNormalizeByWeightToDstComp, 256, 1, 1);
    auto norm_quant_pipe = detail::acquire_custom_pipeline(vkdev, opt, detail::CustomShader::NormalizeQuantizeByWeight,
                                                           detail::kNormalizeQuantizeByWeightComp, 256, 1, 1);
    CHECK(hwc_to_chw != nullptr);
    CHECK(chw_to_hwc != nullptr);
    CHECK(hwc_u8_to_chw != nullptr);
    CHECK(chw_to_hwc_u8 != nullptr);
    CHECK(crop_f32_to_chw != nullptr);
    CHECK(crop_u8_to_chw != nullptr);
    CHECK(clear_pipe != nullptr);
    CHECK(blend_pipe != nullptr);
    CHECK(norm_pipe != nullptr);
    CHECK(norm_to_dst_pipe != nullptr);
    CHECK(norm_quant_pipe != nullptr);

    test_stage_input_for_device(vkdev, blob, staging, opt, hwc_to_chw.get(), hwc_u8_to_chw.get());

    const std::pair<int, int> clear_cases[] = {
        {0, 0},     {0, 1},     {1, 0},     {0, 257},  {257, 0},  {1, 1},      {3, 3},       {3, 5},       {5, 3},
        {255, 256}, {256, 257}, {257, 255}, {1025, 1}, {1, 1025}, {1025, 257}, {5109, 1703}, {1703, 5109},
    };
    for (auto [acc_elems, weight_elems] : clear_cases) {
        test_clear_acc_weight(vkdev, blob, opt, clear_pipe.get(), acc_elems, weight_elems);
    }

    const std::pair<int, int> dims[] = {
        {1, 1}, {2, 1}, {3, 1}, {4, 1}, {5, 1},
        {5, 3}, {8, 4}, {257, 17}, {511, 1}, {512, 1}, {513, 1}, {512, 512},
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

        for (int t : {0, 1, 2, 3, 4, 5, 6, 7}) {
            // Interior + partial right-edge workgroup (70 = 64 + 6)
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 20, 5, 3, 70, 11, ch, ch, false,
                                 t);
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 130, 20, 5, 3, 70, 11, ch, false, t);
            // Multi-workgroup even dst_w for both even and odd transforms (38 = 32 + 6)
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 50, 5, 3, 70, 38, ch, ch, false,
                                 t);
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 50, 3, 1, 65, 38, ch, ch, false,
                                 t);
            // Odd tile width fallback
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 20, 3, 1, 65, 9, ch, ch, false,
                                 t);
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 130, 20, 3, 1, 65, 9, ch, false, t);
            // Border-clamped / mirrored workgroups (replicate=false and true)
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, ch,
                                 false, t);
            test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, ch, true,
                                 t);
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, false, t);
            test_crop_u8_to_chw(vkdev, blob, staging, opt, crop_u8_to_chw.get(), 80, 16, -4, -2, 72, 12, ch, true, t);
        }

        for (int t : {0, 2, 4, 6}) {
            test_blend_tile(vkdev, blob, opt, clear_pipe.get(), blend_pipe.get(), 131, 13, ch, t);
            test_blend_tile(vkdev, blob, opt, clear_pipe.get(), blend_pipe.get(), 64, 10, ch, t);
        }

        for (int total_pixels : {1, 2, 3, 4, 5, 17, 255, 256, 257, 1023, 1024, 1025, 1300}) {
            test_normalize_and_quantize(vkdev, blob, staging, opt, norm_pipe.get(), norm_to_dst_pipe.get(),
                                        norm_quant_pipe.get(), total_pixels, ch);
        }
    }

    for (int t : {1, 3, 5, 7}) {
        // 2-channel odd-TTA transpose (even and odd widths)
        test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 50, 5, 3, 70, 38, 2, 2, false, t);
        test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 20, 3, 1, 65, 11, 2, 2, false, t);
    }

    for (int t : {0, 1, 2, 3, 4, 5, 6, 7}) {
        // RGBA float source -> RGB CHW destination (even and odd widths)
        test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 20, 5, 3, 70, 11, 4, 3, false, t);
        test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 50, 5, 3, 70, 38, 4, 3, false, t);
        test_crop_f32_to_chw(vkdev, blob, staging, opt, crop_f32_to_chw.get(), 130, 20, 3, 1, 65, 12, 4, 3, false, t);
    }
    test_crop_u8_rgba_to_rgb_parity(vkdev, blob, staging, opt, crop_u8_to_chw.get());
    test_normalize_quantize_rgb_to_rgba_stride(vkdev, blob, staging, opt, norm_quant_pipe.get());

    hwc_to_chw.reset();
    chw_to_hwc.reset();
    hwc_u8_to_chw.reset();
    chw_to_hwc_u8.reset();
    crop_f32_to_chw.reset();
    crop_u8_to_chw.reset();
    clear_pipe.reset();
    blend_pipe.reset();
    norm_pipe.reset();
    norm_to_dst_pipe.reset();
    norm_quant_pipe.reset();
    vkdev->reclaim_blob_allocator(blob);
    vkdev->reclaim_staging_allocator(staging);
    ncnn::destroy_gpu_instance();

    std::println("test_gpu_layout_shaders: all OK");
    return 0;
#endif
}
