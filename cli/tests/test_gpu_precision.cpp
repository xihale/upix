#include "core/gpu_precision.hpp"
#include "core/spirv_pack.hpp"
#if NCNN_VULKAN
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/tta.hpp"
#include "core/vulkan_shaders.hpp"
#include <command.h>
#include <gpu.h>
#include <layer_shader_type.h>
#include <pipeline.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#if NCNN_VULKAN
namespace {

float fp16_bits_to_float(uint16_t bits) {
    const uint32_t sgn = (static_cast<uint32_t>(bits) >> 15) & 1u;
    const uint32_t exp = (static_cast<uint32_t>(bits) >> 10) & 0x1Fu;
    const uint32_t man = static_cast<uint32_t>(bits) & 0x3FFu;
    float v = 0.0f;
    if (exp == 0) {
        v = std::ldexp(static_cast<float>(man), -24);
    } else {
        v = std::ldexp(1.0f + static_cast<float>(man) / 1024.0f, static_cast<int>(exp) - 15);
    }
    return sgn ? -v : v;
}

uint16_t float_to_fp16_trunc(float v) {
    uint32_t fb = 0;
    std::memcpy(&fb, &v, sizeof(fb));
    const uint32_t sgn = (fb >> 16) & 0x8000u;
    const int32_t ex = static_cast<int32_t>((fb >> 23) & 0xFFu) - 127 + 15;
    const uint32_t ma = (fb >> 13) & 0x3FFu;
    if (ex <= 0) return 0u;
    if (ex >= 31) return static_cast<uint16_t>(sgn | 0x7C00u);
    return static_cast<uint16_t>(sgn | (static_cast<uint32_t>(ex) << 10) | ma);
}

int test_pipeline_cache(ncnn::VulkanDevice* vkdev) {
    using upix::GpuPrecisionProfile;
    using upix::detail::CustomShader;
    using upix::detail::acquire_custom_pipeline;

    ncnn::Option opt_igpu;
    opt_igpu.use_vulkan_compute = true;
    upix::apply_profile(opt_igpu, GpuPrecisionProfile::Integrated, false, false);

    ncnn::Option opt_igpu_sg;
    opt_igpu_sg.use_vulkan_compute = true;
    upix::apply_profile(opt_igpu_sg, GpuPrecisionProfile::Integrated, true, false);

    ncnn::Option opt_dgpu;
    opt_dgpu.use_vulkan_compute = true;
    upix::apply_profile(opt_dgpu, GpuPrecisionProfile::Discrete, false, true);

    ncnn::Option opt_tc;
    opt_tc.use_vulkan_compute = true;
    upix::apply_profile(opt_tc, GpuPrecisionProfile::DiscreteTensorCore, true, true);

    auto p1 = acquire_custom_pipeline(vkdev, opt_igpu, CustomShader::ChwToHwc,
                                      upix::detail::kChwToHwcComp, 256, 1, 1);
    auto p2 = acquire_custom_pipeline(vkdev, opt_igpu, CustomShader::ChwToHwc,
                                      upix::detail::kChwToHwcComp, 256, 1, 1);
    auto p3 = acquire_custom_pipeline(vkdev, opt_dgpu, CustomShader::ChwToHwc,
                                      upix::detail::kChwToHwcComp, 256, 1, 1);
    auto p4 = acquire_custom_pipeline(vkdev, opt_igpu, CustomShader::HwcToChw,
                                      upix::detail::kHwcToChwComp, 256, 1, 1);
    auto p5 =
        acquire_custom_pipeline(vkdev, opt_igpu_sg, CustomShader::ChwToHwc, upix::detail::kChwToHwcComp, 256, 1, 1);

    if (!p1 || !p2 || !p3 || !p4 || !p5) {
        std::cerr << "acquire_custom_pipeline returned null\n";
        return 1;
    }
    if (p1.get() != p2.get()) {
        std::cerr << "expected pipeline cache hit for identical (vkdev, option_key, shader)\n";
        return 1;
    }
    if (p1.get() == p3.get() || p1.get() == p5.get()) {
        std::cerr << "expected distinct pipeline cache entries for different option_key\n";
        return 1;
    }
    if (p1.get() == p4.get()) {
        std::cerr << "expected distinct pipeline cache entries for different CustomShader\n";
        return 1;
    }

    // Verify weak_ptr expiry and re-creation after releasing all holders.
    std::weak_ptr<ncnn::Pipeline> weak_clear;
    {
        auto pc = acquire_custom_pipeline(vkdev, opt_tc, CustomShader::Clear,
                                          upix::detail::kClearComp, 256, 1, 1);
        if (!pc) {
            std::cerr << "acquire_custom_pipeline(Clear, tc) failed\n";
            return 1;
        }
        weak_clear = pc;
    }
    if (!weak_clear.expired()) {
        std::cerr << "expected weak_ptr cache entry to expire once holders drop\n";
        return 1;
    }
    auto pc2 = acquire_custom_pipeline(vkdev, opt_tc, CustomShader::Clear,
                                       upix::detail::kClearComp, 256, 1, 1);
    if (!pc2) {
        std::cerr << "re-acquiring expired pipeline failed\n";
        return 1;
    }
    return 0;
}

int test_chw_to_hwc_roundtrip(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt) {
    using upix::detail::CustomShader;
    auto hwc_to_chw = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::HwcToChw, upix::detail::kHwcToChwComp, 256, 1, 1);
    // kChwToHwcComp declares local_size (256, 1, 1) and its dispatch math
    // (record_chw_to_hwc + the RGB shared-memory slotting) assumes exactly
    // that shape; any other local size corrupts the roundtrip (observed as
    // got=0 from pixel 10 on in the 5x3x3 case). Production acquires this
    // shader with (256, 1, 1) — see ncnn_gpu_pipeline_init.cpp.
    auto chw_to_hwc = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::ChwToHwc, upix::detail::kChwToHwcComp, 256, 1, 1);
    if (!hwc_to_chw || !chw_to_hwc) {
        std::cerr << "failed to acquire layout pipelines\n";
        return 1;
    }

    ncnn::VkAllocator* blob = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();
    upix::detail::VkAllocGuard guard{vkdev, blob, staging};
    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = blob;
    opt.workspace_vkallocator = blob;
    opt.staging_vkallocator = staging;

    struct Case { int w; int h; int c; };
    const Case cases[] = {
        {1, 1, 3},
        {5, 3, 3},
        {8, 4, 3},
        {7, 5, 3},
        {6, 2, 3},
        {9, 2, 4},
    };

    for (const auto& tc : cases) {
        std::vector<float> src(static_cast<size_t>(tc.w) * static_cast<size_t>(tc.h) *
                               static_cast<size_t>(tc.c));
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<float>((i * 19 + 7) % 251) / 251.0f;
        }

        ncnn::VkCompute cmd(vkdev);
        std::vector<ncnn::VkMat> keep;
        ncnn::VkMat in_hwc;
        if (!upix::detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float),
                                           4u, opt, in_hwc, keep)) {
            std::cerr << "stage_raw_input failed\n";
            return 1;
        }
        ncnn::VkMat chw;
        chw.create(tc.w, tc.h, tc.c, 2u, 1, blob);
        ncnn::VkMat out_hwc;
        out_hwc.create(tc.w, tc.h, tc.c, 4u, 1, blob);
        upix::detail::record_hwc_to_chw(cmd, hwc_to_chw.get(), in_hwc, chw, tc.w, tc.h, tc.c);
        upix::detail::record_chw_to_hwc(cmd, chw_to_hwc.get(), chw, out_hwc, tc.w, tc.h, tc.c);
        ncnn::Mat dl;
        cmd.record_clone(out_hwc, dl, opt);
        if (cmd.submit_and_wait() != 0 || dl.data == nullptr) {
            std::cerr << "roundtrip submit failed for " << tc.w << "x" << tc.h << "\n";
            return 1;
        }

        const auto* got = static_cast<const float*>(dl.data);
        for (size_t i = 0; i < src.size(); ++i) {
            if (std::fabs(got[i] - src[i]) > 1.0f / 512.0f) {
                std::cerr << "roundtrip mismatch (" << tc.w << "x" << tc.h << "x" << tc.c
                          << ") idx=" << i << " got=" << got[i] << " want=" << src[i] << "\n";
                return 1;
            }
        }
    }
    return 0;
}

int test_crop_kernels(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt) {
    using upix::detail::CustomShader;
    auto crop_f32 = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::HwcCropToChw, upix::detail::kHwcCropToChwComp, 32, 8, 1);
    auto crop_u8 = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::HwcCropU8ToChw, upix::detail::kHwcCropU8ToChwComp, 32, 8, 1);
    if (!crop_f32 || !crop_u8) {
        std::cerr << "failed to acquire crop pipelines\n";
        return 1;
    }

    ncnn::VkAllocator* blob = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();
    upix::detail::VkAllocGuard guard{vkdev, blob, staging};
    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = blob;
    opt.workspace_vkallocator = blob;
    opt.staging_vkallocator = staging;

    struct Case {
        int src_w;
        int src_h;
        int c;
        int tile_x;
        int tile_y;
        int tile_w;
        int tile_h;
        bool replicate;
        int transform_id;
    };
    const Case cases[] = {
        {8, 4, 3, 0, 0, 8, 4, false, 0},
        {8, 4, 3, -2, -1, 10, 6, true, 0},
        {8, 4, 3, -2, -1, 10, 6, false, 0},
        {5, 3, 3, -1, -1, 7, 5, true, 0},
        {5, 3, 3, -1, -1, 7, 5, false, 0},
        {7, 5, 3, 1, 1, 5, 3, true, 0},
        {7, 5, 3, 0, 0, 7, 5, false, 1},
        {7, 5, 3, -1, 0, 6, 4, true, 4},
        {8, 6, 3, -1, -1, 8, 6, true, 1},
        {8, 6, 3, 0, 0, 8, 6, false, 3},
        {8, 6, 3, -1, 0, 8, 6, true, 5},
        {8, 6, 3, 0, -1, 8, 6, false, 7},
        {5, 3, 4, -1, -1, 7, 5, true, 0},
    };

    for (const auto& tc : cases) {
        const size_t n = static_cast<size_t>(tc.src_w) * static_cast<size_t>(tc.src_h) *
                         static_cast<size_t>(tc.c);
        std::vector<uint8_t> src8(n);
        std::vector<float> srcf(n);
        for (size_t i = 0; i < n; ++i) {
            src8[i] = static_cast<uint8_t>((i * 43 + 11) % 256);
            srcf[i] = static_cast<float>(src8[i]) / 255.0f;
        }

        upix::detail::TilePadInfo pad{};
        pad.net_tile_x = tc.tile_x;
        pad.net_tile_y = tc.tile_y;
        pad.net_in_w = tc.tile_w;
        pad.net_in_h = tc.tile_h;

        const auto [dst_w, dst_h] = upix::tta::transformed_dims(tc.transform_id, tc.tile_w, tc.tile_h);

        // Build CPU oracle (crop + inverse dihedral mapping matching the shader).
        const std::vector<uint8_t> cropped = upix::detail::extract_tile_hwc(
            src8.data(), tc.src_w, tc.src_h, tc.c, pad, tc.replicate);
        auto inv_dihedral = [](int dx, int dy, int w, int h, int t) -> std::pair<int, int> {
            switch (t & 7) {
                case 0: return {dx, dy};
                case 1: return {dy, h - 1 - dx};
                case 2: return {w - 1 - dx, h - 1 - dy};
                case 3: return {w - 1 - dy, dx};
                case 4: return {w - 1 - dx, dy};
                case 5: return {w - 1 - dy, h - 1 - dx};
                case 6: return {dx, h - 1 - dy};
                default: return {dy, dx};
            }
        };

        ncnn::VkCompute cmd(vkdev);
        std::vector<ncnn::VkMat> keep;
        ncnn::VkMat in_f32;
        ncnn::VkMat in_u8;
        if (!upix::detail::stage_raw_input(cmd, staging, srcf.data(), srcf.size() * sizeof(float),
                                           4u, opt, in_f32, keep) ||
            !upix::detail::stage_u8_input(cmd, staging, src8.data(), src8.size(), opt, in_u8, keep)) {
            std::cerr << "crop input staging failed\n";
            return 1;
        }

        ncnn::VkMat out_f32;
        out_f32.create(dst_w, dst_h, tc.c, 2u, 1, blob);
        ncnn::VkMat out_u8;
        out_u8.create(dst_w, dst_h, tc.c, 2u, 1, blob);

        upix::detail::record_crop_to_chw(cmd, crop_f32.get(), in_f32, out_f32, tc.src_w, tc.src_h,
                                         tc.c, pad, tc.replicate, tc.transform_id);
        upix::detail::record_crop_to_chw(cmd, crop_u8.get(), in_u8, out_u8, tc.src_w, tc.src_h,
                                         tc.c, pad, tc.replicate, tc.transform_id);

        ncnn::Mat dl_f32;
        ncnn::Mat dl_u8;
        cmd.record_clone(out_f32, dl_f32, opt);
        cmd.record_clone(out_u8, dl_u8, opt);
        if (cmd.submit_and_wait() != 0 || dl_f32.data == nullptr || dl_u8.data == nullptr) {
            std::cerr << "crop submit failed\n";
            return 1;
        }

        const auto* h_f32 = static_cast<const uint16_t*>(dl_f32.data);
        const auto* h_u8 = static_cast<const uint16_t*>(dl_u8.data);
        for (int c = 0; c < tc.c; ++c) {
            for (int y = 0; y < dst_h; ++y) {
                for (int x = 0; x < dst_w; ++x) {
                    const auto [tx, ty] = inv_dihedral(x, y, tc.tile_w, tc.tile_h, tc.transform_id);
                    const size_t src_idx =
                        (static_cast<size_t>(ty) * static_cast<size_t>(tc.tile_w) + static_cast<size_t>(tx)) *
                            static_cast<size_t>(tc.c) +
                        static_cast<size_t>(c);
                    const float want = static_cast<float>(cropped[src_idx]) / 255.0f;
                    const size_t off = static_cast<size_t>(c) * out_f32.cstep +
                                       static_cast<size_t>(y) * static_cast<size_t>(dst_w) +
                                       static_cast<size_t>(x);
                    const float got_f32 = fp16_bits_to_float(h_f32[off]);
                    const float got_u8 = fp16_bits_to_float(h_u8[off]);
                    if (std::fabs(got_f32 - want) > 1.0f / 512.0f ||
                        std::fabs(got_u8 - want) > 1.0f / 512.0f) {
                        std::cerr << "crop mismatch rep=" << tc.replicate << " t=" << tc.transform_id
                                  << " (" << x << "," << y << "," << c << ") f32=" << got_f32
                                  << " u8=" << got_u8 << " want=" << want << "\n";
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

int test_clear_and_quantize(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt) {
    using upix::detail::CustomShader;
    auto clear_pipe = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::Clear, upix::detail::kClearComp, 256, 1, 1);
    auto blend_pipe = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::BlendTile, upix::detail::kBlendTileComp, 32, 8, 1);
    auto quant_pipe = upix::detail::acquire_custom_pipeline(
        vkdev, base_opt, CustomShader::NormalizeQuantizeByWeight,
        upix::detail::kNormalizeQuantizeByWeightComp, 256, 1, 1);
    if (!clear_pipe || !blend_pipe || !quant_pipe) {
        std::cerr << "failed to acquire clear/blend/quant pipelines\n";
        return 1;
    }

    ncnn::VkAllocator* blob = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();
    upix::detail::VkAllocGuard guard{vkdev, blob, staging};
    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = blob;
    opt.workspace_vkallocator = blob;
    opt.staging_vkallocator = staging;

    struct Case { int w; int h; };
    const Case cases[] = {{5, 3}, {8, 4}, {7, 5}};
    constexpr int C = 3;

    for (const auto& tc : cases) {
        const int pixels = tc.w * tc.h;
        const int acc_elems = pixels * C;

        // Pre-fill acc and weight with non-zero sentinels to verify clear_acc_weight zeroes them.
        std::vector<float> dirty_acc(static_cast<size_t>(acc_elems), 42.0f);
        std::vector<float> dirty_wgt(static_cast<size_t>(pixels), 7.0f);

        ncnn::VkMat tile_shape;
        tile_shape.create(tc.w, tc.h, C, 2u, 1, blob);
        const int cs = static_cast<int>(tile_shape.cstep);
        std::vector<float> tile_vals(static_cast<size_t>(C) * static_cast<size_t>(cs), 0.0f);
        std::vector<uint8_t> f16bytes(tile_vals.size() * 2, 0u);
        for (int c = 0; c < C; ++c) {
            for (int off = 0; off < pixels; ++off) {
                const size_t idx = static_cast<size_t>(c) * static_cast<size_t>(cs) + static_cast<size_t>(off);
                const float raw = static_cast<float>((c * 53 + off * 13 + 3) % 241) / 241.0f;
                const uint16_t h = float_to_fp16_trunc(raw);
                f16bytes[idx * 2] = static_cast<uint8_t>(h & 0xFFu);
                f16bytes[idx * 2 + 1] = static_cast<uint8_t>(h >> 8);
                tile_vals[idx] = fp16_bits_to_float(h);
            }
        }

        ncnn::VkCompute cmd(vkdev);
        std::vector<ncnn::VkMat> keep;
        ncnn::VkMat acc;
        ncnn::VkMat wgt;
        ncnn::VkMat tile_f16;
        if (!upix::detail::stage_raw_input(cmd, staging, dirty_acc.data(), dirty_acc.size() * sizeof(float),
                                           4u, opt, acc, keep) ||
            !upix::detail::stage_raw_input(cmd, staging, dirty_wgt.data(), dirty_wgt.size() * sizeof(float),
                                           4u, opt, wgt, keep) ||
            !upix::detail::stage_raw_input(cmd, staging, f16bytes.data(), f16bytes.size(),
                                           2u, opt, tile_f16, keep)) {
            std::cerr << "clear/quant staging failed\n";
            return 1;
        }

        upix::detail::record_clear_acc_weight(cmd, clear_pipe.get(), acc, acc_elems, wgt, pixels);

        // Blend twice with non-unit weight scales so weight = 1.25 (exercises scale = 255.0 / w).
        upix::detail::BlendTileParams bp{};
        bp.tile_out_inner_w = tc.w;
        bp.tile_out_inner_h = tc.h;
        bp.channels = C;
        bp.out_width = tc.w;
        bp.out_height = tc.h;
        bp.tile_out_full_w = tc.w;
        bp.tile_out_full_h = tc.h;
        bp.clip_y0 = 0;
        bp.clip_y1 = tc.h;
        bp.weight_scale = 0.75f;
        // Match tile_shape's 3D geometry so total() == C * cstep covers all channels.
        tile_f16.dims = 3;
        tile_f16.w = tc.w;
        tile_f16.h = tc.h;
        tile_f16.c = C;
        tile_f16.cstep = tile_shape.cstep;
        upix::detail::record_blend_tile(cmd, blend_pipe.get(), tile_f16, acc, wgt, bp);
        bp.weight_scale = 0.50f;
        upix::detail::record_blend_tile(cmd, blend_pipe.get(), tile_f16, acc, wgt, bp);

        ncnn::VkMat u8out;
        const int out_words = (acc_elems + 3) / 4;
        u8out.create(out_words, 4u, 1, blob);
        std::vector<ncnn::VkMat> nb = {acc, wgt, u8out};
        std::vector<ncnn::vk_constant_type> nc(2);
        nc[0].i = pixels;
        nc[1].i = C;
        ncnn::VkMat nd{};
        nd.w = (pixels + 3) / 4;
        nd.h = 1;
        nd.c = 1;
        cmd.record_pipeline(quant_pipe.get(), nb, nc, nd);

        ncnn::Mat u8_dl;
        u8_dl.create(out_words, static_cast<size_t>(4), 1);
        cmd.record_clone(u8out, u8_dl, opt);
        if (cmd.submit_and_wait() != 0 || u8_dl.data == nullptr) {
            std::cerr << "clear+quant submit failed\n";
            return 1;
        }

        const auto* got8 = static_cast<const uint8_t*>(u8_dl.data);
        for (int off = 0; off < pixels; ++off) {
            for (int c = 0; c < C; ++c) {
                const float v = tile_vals[static_cast<size_t>(c) * static_cast<size_t>(cs) +
                                          static_cast<size_t>(off)];
                const int want = static_cast<int>(std::lround(std::clamp(v * 255.0f, 0.0f, 255.0f)));
                const int got = static_cast<int>(got8[off * C + c]);
                if (std::abs(got - want) > 1) {
                    std::cerr << "quant mismatch (" << tc.w << "x" << tc.h << ") px=" << off
                              << " c=" << c << " got=" << got << " want=" << want << "\n";
                    return 1;
                }
            }
        }
    }
    return 0;
}

int test_accumulate_tta_tile(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt) {
    using upix::detail::CustomShader;
    auto acc_pipe = upix::detail::acquire_custom_pipeline(vkdev, base_opt, CustomShader::AccumulateTtaTile,
                                                          upix::detail::kAccumulateTtaTileComp, 32, 8, 1);
    auto blend_pipe = upix::detail::acquire_custom_pipeline(vkdev, base_opt, CustomShader::BlendTile,
                                                            upix::detail::kBlendTileComp, 32, 8, 1);
    auto clear_pipe = upix::detail::acquire_custom_pipeline(vkdev, base_opt, CustomShader::Clear,
                                                            upix::detail::kClearComp, 256, 1, 1);
    if (!acc_pipe || !blend_pipe || !clear_pipe) {
        std::cerr << "failed to acquire accumulate_tta_tile/blend/clear pipelines\n";
        return 1;
    }

    ncnn::VkAllocator* blob = vkdev->acquire_blob_allocator();
    ncnn::VkAllocator* staging = vkdev->acquire_staging_allocator();
    upix::detail::VkAllocGuard guard{vkdev, blob, staging};
    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = blob;
    opt.workspace_vkallocator = blob;
    opt.staging_vkallocator = staging;

    auto fwd_dihedral = [](int x, int y, int w, int h, int t) -> std::pair<int, int> {
        switch (t & 7) {
        case 0:
            return {x, y};
        case 1:
            return {h - 1 - y, x};
        case 2:
            return {w - 1 - x, h - 1 - y};
        case 3:
            return {y, w - 1 - x};
        case 4:
            return {w - 1 - x, y};
        case 5:
            return {h - 1 - y, w - 1 - x};
        case 6:
            return {x, h - 1 - y};
        default:
            return {y, x};
        }
    };

    struct Case {
        int tile_w;
        int tile_h;
        int src_w;
        int src_h;
        int off_x;
        int off_y;
    };
    const Case cases[] = {
        {5, 3, 9, 7, 1, 2},
        {8, 6, 10, 8, 1, 1},
    };
    constexpr int C = 3;

    for (const auto& tc : cases) {
        for (int t = 0; t < 8; ++t) {
            const auto [tf_w, tf_h] = upix::tta::transformed_dims(t, tc.src_w, tc.src_h);
            ncnn::VkMat src_shape;
            src_shape.create(tf_w, tf_h, C, 2u, 1, blob);
            const int src_cs = static_cast<int>(src_shape.cstep);
            const int tf_pixels = tf_w * tf_h;
            std::vector<float> src_vals(static_cast<size_t>(C) * static_cast<size_t>(src_cs), 0.0f);
            std::vector<uint8_t> src_f16(src_vals.size() * 2, 0u);
            for (int c = 0; c < C; ++c) {
                for (int px = 0; px < tf_pixels; ++px) {
                    const size_t idx = static_cast<size_t>(c) * static_cast<size_t>(src_cs) + static_cast<size_t>(px);
                    const float raw = static_cast<float>((c * 61 + px * 17 + t * 7 + 5) % 239) / 239.0f;
                    const uint16_t h = float_to_fp16_trunc(raw);
                    src_f16[idx * 2] = static_cast<uint8_t>(h & 0xFFu);
                    src_f16[idx * 2 + 1] = static_cast<uint8_t>(h >> 8);
                    src_vals[idx] = fp16_bits_to_float(h);
                }
            }

            auto tta_acc_res = upix::detail::allocate_tta_tile_acc(tc.tile_w, tc.tile_h, C, blob);
            if (!tta_acc_res) {
                std::cerr << "allocate_tta_tile_acc failed\n";
                return 1;
            }
            ncnn::VkMat tta_acc = *tta_acc_res;

            ncnn::VkCompute cmd(vkdev);
            std::vector<ncnn::VkMat> keep;
            ncnn::VkMat src_gpu;
            if (!upix::detail::stage_raw_input(cmd, staging, src_f16.data(), src_f16.size(), 2u, opt, src_gpu, keep)) {
                std::cerr << "accumulate_tta_tile staging failed\n";
                return 1;
            }
            src_gpu.dims = 3;
            src_gpu.w = tf_w;
            src_gpu.h = tf_h;
            src_gpu.c = C;
            src_gpu.cstep = src_shape.cstep;

            upix::detail::BlendTileParams bp{};
            bp.tile_out_inner_w = tc.tile_w;
            bp.tile_out_inner_h = tc.tile_h;
            bp.channels = C;
            bp.out_width = tc.tile_w;
            bp.out_height = tc.tile_h;
            bp.tile_out_full_w = tc.src_w;
            bp.tile_out_full_h = tc.src_h;
            bp.src_offset_x = tc.off_x;
            bp.src_offset_y = tc.off_y;
            bp.clip_y0 = 0;
            bp.clip_y1 = tc.tile_h;

            // Exercise both overwrite (accumulate=false) and add (accumulate=true).
            upix::detail::record_accumulate_tta_tile(cmd, acc_pipe.get(), src_gpu, tta_acc, bp, t, false, 0.25f);
            upix::detail::record_accumulate_tta_tile(cmd, acc_pipe.get(), src_gpu, tta_acc, bp, t, true, 0.50f);

            // Also verify kBlendTileComp with non-zero transform_id (exercises fwd_dihedral + load_half fallback).
            const int pixels = tc.tile_w * tc.tile_h;
            ncnn::VkMat blend_acc;
            blend_acc.create(pixels * C, 4u, 1, blob);
            ncnn::VkMat blend_wgt;
            blend_wgt.create(pixels, 4u, 1, blob);
            upix::detail::record_clear_acc_weight(cmd, clear_pipe.get(), blend_acc, pixels * C, blend_wgt, pixels);
            bp.transform_id = t;
            bp.weight_scale = 1.0f;
            upix::detail::record_blend_tile(cmd, blend_pipe.get(), src_gpu, blend_acc, blend_wgt, bp);

            ncnn::Mat tta_dl;
            ncnn::Mat blend_dl;
            cmd.record_clone(tta_acc, tta_dl, opt);
            cmd.record_clone(blend_acc, blend_dl, opt);
            if (cmd.submit_and_wait() != 0 || tta_dl.data == nullptr || blend_dl.data == nullptr) {
                std::cerr << "accumulate_tta_tile submit failed for t=" << t << "\n";
                return 1;
            }

            const auto* got_tta = static_cast<const uint16_t*>(tta_dl.data);
            const auto* got_blend = static_cast<const float*>(blend_dl.data);
            for (int y = 0; y < tc.tile_h; ++y) {
                for (int x = 0; x < tc.tile_w; ++x) {
                    const auto [fx, fy] = fwd_dihedral(tc.off_x + x, tc.off_y + y, tc.src_w, tc.src_h, t);
                    const int tf_xy = fy * tf_w + fx;
                    for (int c = 0; c < C; ++c) {
                        const float src_v =
                            src_vals[static_cast<size_t>(c) * static_cast<size_t>(src_cs) + static_cast<size_t>(tf_xy)];
                        const size_t tta_off = static_cast<size_t>(c) * tta_acc.cstep +
                                               static_cast<size_t>(y) * static_cast<size_t>(tta_acc.w) +
                                               static_cast<size_t>(x);
                        const float got_v = fp16_bits_to_float(got_tta[tta_off]);
                        const float want_v = src_v * 0.75f;
                        if (std::fabs(got_v - want_v) > 1.0f / 256.0f) {
                            std::cerr << "accumulate_tta_tile mismatch t=" << t << " (" << x << "," << y << "," << c
                                      << ") got=" << got_v << " want=" << want_v << "\n";
                            return 1;
                        }
                        const size_t blend_off =
                            (static_cast<size_t>(y) * static_cast<size_t>(tc.tile_w) + static_cast<size_t>(x)) *
                                static_cast<size_t>(C) +
                            static_cast<size_t>(c);
                        if (std::fabs(got_blend[blend_off] - src_v) > 1.0f / 512.0f) {
                            std::cerr << "blend_tile dihedral mismatch t=" << t << " (" << x << "," << y << "," << c
                                      << ") got=" << got_blend[blend_off] << " want=" << src_v << "\n";
                            return 1;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

} // namespace
#endif

int main() {
    using upix::GpuPrecisionProfile;
    using upix::GpuFeatureCaps;

    ncnn::Option igpu;
    upix::apply_profile(igpu, GpuPrecisionProfile::Integrated);
    if (!igpu.use_fp16_packed || !igpu.use_fp16_storage || igpu.use_fp16_arithmetic ||
        igpu.use_shader_local_memory || igpu.use_cooperative_matrix || igpu.use_subgroup_ops ||
        !igpu.use_int8_storage) {
        std::cerr << "integrated profile bits wrong\n";
        return 1;
    }

    ncnn::Option igpu_sg;
    upix::apply_profile(igpu_sg, GpuPrecisionProfile::Integrated, true, false);
    if (!igpu_sg.use_fp16_packed || !igpu_sg.use_fp16_storage || igpu_sg.use_fp16_arithmetic ||
        igpu_sg.use_fp16_uniform || igpu_sg.use_int8_uniform || igpu_sg.use_shader_local_memory ||
        igpu_sg.use_cooperative_matrix || !igpu_sg.use_subgroup_ops || !igpu_sg.use_int8_storage) {
        std::cerr << "integrated_subgroup profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu;
    upix::apply_profile(dgpu, GpuPrecisionProfile::Discrete);
    // Frozen-pack contract (gpu_precision.hpp): discrete adds fp16 arithmetic
    // and shader local memory on top of packed+storage; uniform-as-fp16 defaults
    // to OFF and is gated on support_fp16_uniform() + discrete local memory.
    if (!dgpu.use_fp16_arithmetic || !dgpu.use_fp16_packed || !dgpu.use_fp16_storage ||
        dgpu.use_fp16_uniform || !dgpu.use_shader_local_memory ||
        dgpu.use_cooperative_matrix || dgpu.use_subgroup_ops || !dgpu.use_int8_storage) {
        std::cerr << "discrete profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_fp16u;
    upix::apply_profile(dgpu_fp16u, GpuPrecisionProfile::Discrete, false, true, true);
    if (!dgpu_fp16u.use_fp16_arithmetic || !dgpu_fp16u.use_fp16_packed || !dgpu_fp16u.use_fp16_storage ||
        !dgpu_fp16u.use_fp16_uniform || dgpu_fp16u.use_int8_uniform || !dgpu_fp16u.use_shader_local_memory ||
        dgpu_fp16u.use_cooperative_matrix || dgpu_fp16u.use_subgroup_ops || !dgpu_fp16u.use_int8_storage) {
        std::cerr << "discrete_fp16u profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_sg;
    upix::apply_profile(dgpu_sg, GpuPrecisionProfile::Discrete, true, true);
    if (!dgpu_sg.use_fp16_arithmetic || !dgpu_sg.use_fp16_packed || !dgpu_sg.use_fp16_storage ||
        dgpu_sg.use_fp16_uniform || dgpu_sg.use_int8_uniform || !dgpu_sg.use_shader_local_memory ||
        dgpu_sg.use_cooperative_matrix || !dgpu_sg.use_subgroup_ops || !dgpu_sg.use_int8_storage) {
        std::cerr << "discrete_subgroup profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_sg_fp16u;
    upix::apply_profile(dgpu_sg_fp16u, GpuPrecisionProfile::Discrete, true, true, true);
    if (!dgpu_sg_fp16u.use_fp16_arithmetic || !dgpu_sg_fp16u.use_fp16_packed || !dgpu_sg_fp16u.use_fp16_storage ||
        !dgpu_sg_fp16u.use_fp16_uniform || dgpu_sg_fp16u.use_int8_uniform || !dgpu_sg_fp16u.use_shader_local_memory ||
        dgpu_sg_fp16u.use_cooperative_matrix || !dgpu_sg_fp16u.use_subgroup_ops || !dgpu_sg_fp16u.use_int8_storage) {
        std::cerr << "discrete_subgroup_fp16u profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_no_lm;
    upix::apply_profile(dgpu_no_lm, GpuPrecisionProfile::Discrete, false, false);
    if (!dgpu_no_lm.use_fp16_arithmetic || dgpu_no_lm.use_fp16_uniform || dgpu_no_lm.use_shader_local_memory ||
        dgpu_no_lm.use_cooperative_matrix || dgpu_no_lm.use_subgroup_ops) {
        std::cerr << "discrete_no_local_mem profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_no_lm_sg;
    upix::apply_profile(dgpu_no_lm_sg, GpuPrecisionProfile::Discrete, true, false);
    if (!dgpu_no_lm_sg.use_fp16_arithmetic || dgpu_no_lm_sg.use_fp16_uniform || dgpu_no_lm_sg.use_shader_local_memory ||
        dgpu_no_lm_sg.use_cooperative_matrix || !dgpu_no_lm_sg.use_subgroup_ops) {
        std::cerr << "discrete_no_local_mem_subgroup profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_tc;
    upix::apply_profile(dgpu_tc, GpuPrecisionProfile::DiscreteTensorCore);
    if (!dgpu_tc.use_fp16_arithmetic || !dgpu_tc.use_fp16_packed || !dgpu_tc.use_fp16_storage ||
        dgpu_tc.use_fp16_uniform || !dgpu_tc.use_shader_local_memory ||
        !dgpu_tc.use_cooperative_matrix || !dgpu_tc.use_subgroup_ops ||
        !dgpu_tc.use_int8_storage) {
        std::cerr << "discrete_tensor_core profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_tc_fp16u;
    upix::apply_profile(dgpu_tc_fp16u, GpuPrecisionProfile::DiscreteTensorCore, true, true, true);
    if (!dgpu_tc_fp16u.use_fp16_arithmetic || !dgpu_tc_fp16u.use_fp16_packed || !dgpu_tc_fp16u.use_fp16_storage ||
        !dgpu_tc_fp16u.use_fp16_uniform || dgpu_tc_fp16u.use_int8_uniform || !dgpu_tc_fp16u.use_shader_local_memory ||
        !dgpu_tc_fp16u.use_cooperative_matrix || !dgpu_tc_fp16u.use_subgroup_ops || !dgpu_tc_fp16u.use_int8_storage) {
        std::cerr << "discrete_tensor_core_fp16u profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_tc_no_lm;
    upix::apply_profile(dgpu_tc_no_lm, GpuPrecisionProfile::DiscreteTensorCore, true, false);
    if (!dgpu_tc_no_lm.use_fp16_arithmetic || !dgpu_tc_no_lm.use_fp16_packed || !dgpu_tc_no_lm.use_fp16_storage ||
        dgpu_tc_no_lm.use_fp16_uniform || dgpu_tc_no_lm.use_shader_local_memory ||
        !dgpu_tc_no_lm.use_cooperative_matrix || !dgpu_tc_no_lm.use_subgroup_ops || !dgpu_tc_no_lm.use_int8_storage) {
        std::cerr << "discrete_tensor_core_no_local_mem profile bits wrong\n";
        return 1;
    }

    // Passing use_fp16_uniform=true on Integrated or allow_shader_local_memory=false
    // profiles must keep opt.use_fp16_uniform=false.
    {
        ncnn::Option gated_igpu;
        upix::apply_profile(gated_igpu, GpuPrecisionProfile::Integrated, true, true, true);
        ncnn::Option gated_dgpu_no_lm;
        upix::apply_profile(gated_dgpu_no_lm, GpuPrecisionProfile::Discrete, true, false, true);
        ncnn::Option gated_tc_no_lm;
        upix::apply_profile(gated_tc_no_lm, GpuPrecisionProfile::DiscreteTensorCore, true, false, true);
        if (gated_igpu.use_fp16_uniform || gated_dgpu_no_lm.use_fp16_uniform || gated_tc_no_lm.use_fp16_uniform) {
            std::cerr << "use_fp16_uniform must stay false on Integrated and no-local-memory profiles\n";
            return 1;
        }
    }

    const uint32_t all_profile_keys[] = {
        upix::option_key(igpu),          upix::option_key(igpu_sg),       upix::option_key(dgpu),
        upix::option_key(dgpu_fp16u),    upix::option_key(dgpu_sg),       upix::option_key(dgpu_sg_fp16u),
        upix::option_key(dgpu_no_lm),    upix::option_key(dgpu_no_lm_sg), upix::option_key(dgpu_tc),
        upix::option_key(dgpu_tc_fp16u), upix::option_key(dgpu_tc_no_lm),
    };
    for (size_t i = 0; i < std::size(all_profile_keys); ++i) {
        for (size_t j = i + 1; j < std::size(all_profile_keys); ++j) {
            if (all_profile_keys[i] == all_profile_keys[j]) {
                std::cerr << "profile keys collided: idx " << i << " and " << j << "\n";
                return 1;
            }
        }
    }

    GpuFeatureCaps phone;
    phone.discrete = false;
    phone.mobile_vendor = true;
    phone.fp16_packed = true;
    phone.fp16_storage = true;
    phone.fp16_arithmetic = true;
    phone.fp16_uniform = true;
    phone.int8_packed = true;
    phone.int8_storage = true;
    phone.cooperative_matrix = true;
    phone.subgroup_ops = true;
    auto p = upix::select_profile(phone, false);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "phone should pick integrated even with arith/coopmat support\n";
        return 1;
    }
    {
        ncnn::Option phone_opt;
        upix::apply_profile(phone_opt, *p, phone.subgroup_ops, phone.discrete, phone.fp16_uniform);
        if (!phone_opt.use_subgroup_ops || phone_opt.use_fp16_arithmetic || phone_opt.use_fp16_uniform ||
            phone_opt.use_cooperative_matrix || phone_opt.use_shader_local_memory) {
            std::cerr << "mobile GPU with subgroup_ops should run Integrated + subgroup_ops=true\n";
            return 1;
        }
    }

    // Mobile vendor reporting discrete=true must still be excluded from
    // DiscreteTensorCore and Discrete unless force_fp16_arith is set.
    GpuFeatureCaps mobile_discrete = phone;
    mobile_discrete.discrete = true;
    p = upix::select_profile(mobile_discrete, false);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "mobile vendor with discrete=true should stay on integrated\n";
        return 1;
    }

    // Capable non-mobile APU selects DiscreteTensorCore with local_memory=false
    // so ncnn::Net::load_param() does not sanitize the frozen option_key.
    GpuFeatureCaps apu_caps;
    apu_caps.discrete = false;
    apu_caps.fp16_packed = true;
    apu_caps.fp16_storage = true;
    apu_caps.fp16_arithmetic = true;
    apu_caps.fp16_uniform = true;
    apu_caps.int8_packed = true;
    apu_caps.int8_storage = true;
    apu_caps.cooperative_matrix = true;
    apu_caps.subgroup_ops = true;
    p = upix::select_profile(apu_caps, false);
    if (!p || *p != GpuPrecisionProfile::DiscreteTensorCore) {
        std::cerr << "capable non-mobile APU should pick discrete_tensor_core\n";
        return 1;
    }
    {
        ncnn::Option apu_opt;
        upix::apply_profile(apu_opt, *p, apu_caps.subgroup_ops, apu_caps.discrete, apu_caps.fp16_uniform);
        if (apu_opt.use_fp16_uniform || upix::option_key(apu_opt) != upix::option_key(dgpu_tc_no_lm)) {
            std::cerr << "capable APU option_key should match discrete_tensor_core_no_local_mem\n";
            return 1;
        }
    }

    // Capable non-mobile APU with disable_coopmat=true falls back to Integrated
    // (or Discrete when force_fp16_arith=true), preserving subgroup_ops=true.
    p = upix::select_profile(apu_caps, false, true);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "capable APU with disable_coopmat=true should fall back to integrated\n";
        return 1;
    }
    p = upix::select_profile(apu_caps, true, true);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "capable APU with force_fp16_arith + disable_coopmat should pick discrete\n";
        return 1;
    }

    // Non-mobile iGPU without coopmat stays on Integrated by default (with subgroup_ops=true).
    GpuFeatureCaps igpu_no_cm = apu_caps;
    igpu_no_cm.cooperative_matrix = false;
    p = upix::select_profile(igpu_no_cm, false);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "iGPU without coopmat should pick integrated\n";
        return 1;
    }

    // Discrete GPU without cooperative matrix / subgroup falls back to Discrete (subgroup_ops=false).
    GpuFeatureCaps nvidia;
    nvidia.discrete = true;
    nvidia.fp16_packed = true;
    nvidia.fp16_storage = true;
    nvidia.fp16_arithmetic = true;
    nvidia.int8_packed = true;
    nvidia.int8_storage = true;
    p = upix::select_profile(nvidia, false);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "dGPU without coopmat should pick discrete\n";
        return 1;
    }
    if (upix::profile_supported(nvidia, GpuPrecisionProfile::Discrete, true) ||
        upix::profile_supported(nvidia, GpuPrecisionProfile::Integrated, true)) {
        std::cerr << "profile_supported should reject use_subgroup_ops when caps.subgroup_ops=false\n";
        return 1;
    }

    // Cooperative matrix without subgroup ops must also fall back to Discrete.
    GpuFeatureCaps nvidia_no_sg = nvidia;
    nvidia_no_sg.cooperative_matrix = true;
    nvidia_no_sg.subgroup_ops = false;
    p = upix::select_profile(nvidia_no_sg, false);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "dGPU without subgroup_ops should fall back to discrete\n";
        return 1;
    }

    // Subgroup ops without cooperative matrix picks Discrete with subgroup_ops=true.
    GpuFeatureCaps nvidia_no_cm = nvidia;
    nvidia_no_cm.cooperative_matrix = false;
    nvidia_no_cm.subgroup_ops = true;
    p = upix::select_profile(nvidia_no_cm, false);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "dGPU without cooperative_matrix should fall back to discrete\n";
        return 1;
    }
    {
        ncnn::Option opt;
        upix::apply_profile(opt, *p, nvidia_no_cm.subgroup_ops, nvidia_no_cm.discrete);
        if (upix::option_key(opt) != upix::option_key(dgpu_sg)) {
            std::cerr << "non-TensorCore dGPU with subgroup_ops should match discrete_subgroup\n";
            return 1;
        }
    }

    // Capable discrete GPU selects DiscreteTensorCore (and enables fp16_uniform when supported).
    GpuFeatureCaps rtx4060 = nvidia;
    rtx4060.fp16_uniform = true;
    rtx4060.cooperative_matrix = true;
    rtx4060.subgroup_ops = true;
    p = upix::select_profile(rtx4060, false);
    if (!p || *p != GpuPrecisionProfile::DiscreteTensorCore) {
        std::cerr << "capable dGPU should pick discrete_tensor_core\n";
        return 1;
    }
    {
        ncnn::Option opt;
        upix::apply_profile(opt, *p, rtx4060.subgroup_ops, rtx4060.discrete, rtx4060.fp16_uniform);
        if (!opt.use_fp16_uniform || upix::option_key(opt) != upix::option_key(dgpu_tc_fp16u)) {
            std::cerr << "capable dGPU with fp16_uniform should match discrete_tensor_core_fp16u\n";
            return 1;
        }
    }

    // Opt-out disable_coopmat forces fallback to Discrete while preserving subgroup_ops=true and fp16_uniform=true.
    p = upix::select_profile(rtx4060, false, true);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "disable_coopmat=true should fall back to discrete\n";
        return 1;
    }
    {
        ncnn::Option opt;
        upix::apply_profile(opt, *p, rtx4060.subgroup_ops, rtx4060.discrete, rtx4060.fp16_uniform);
        if (!opt.use_subgroup_ops || !opt.use_fp16_uniform || opt.use_cooperative_matrix ||
            upix::option_key(opt) != upix::option_key(dgpu_sg_fp16u)) {
            std::cerr << "disable_coopmat=true on RTX should retain subgroup_ops=true and fp16_uniform=true\n";
            return 1;
        }
    }

    // Missing fp16_arithmetic disqualifies both Discrete and DiscreteTensorCore.
    GpuFeatureCaps no_fp16a = rtx4060;
    no_fp16a.fp16_arithmetic = false;
    p = upix::select_profile(no_fp16a, false);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "dGPU without fp16_arithmetic should fall back to integrated\n";
        return 1;
    }

    GpuFeatureCaps weak;
    weak.fp16_packed = true;
    if (upix::select_profile(weak, false)) {
        std::cerr << "missing storage/int8 should not pick a profile\n";
        return 1;
    }

#if NCNN_VULKAN
    // Dynamic shader registry count must exceed the legacy 240 hardcoded cap,
    // and the embedded SPIR-V pack must contain shaders above index 239 plus
    // all local-memory SR convolution/deconvolution shaders on discrete profiles.
    const int shader_count = ncnn::get_layer_shader_registry_entry_count();
    if (shader_count <= 240) {
        std::cerr << "expected ncnn shader count > 240, got " << shader_count << "\n";
        return 1;
    }
    if (!upix::spirv_pack::load_embedded()) {
        std::cerr << "failed to load embedded SPIR-V pack\n";
        return 1;
    }
    const int high_index_shaders[] = {
        ncnn::LayerShaderType::sdpa_cross,
        ncnn::LayerShaderType::rotaryembed,
        ncnn::LayerShaderType::convert_ycbcr,
    };
    for (uint32_t key : all_profile_keys) {
        for (int idx : high_index_shaders) {
            if (idx <= 239) {
                std::cerr << "expected high-index shader > 239, got " << idx << "\n";
                return 1;
            }
            if (upix::spirv_pack::find(upix::spirv_pack::kKindLayer,
                                       static_cast<uint32_t>(idx), key)
                    .empty()) {
                std::cerr << "missing high-index shader " << idx << " for key=0x"
                          << std::hex << key << std::dec << "\n";
                return 1;
            }
        }
    }
    const int discrete_local_mem_shaders[] = {
        ncnn::LayerShaderType::convolution_pack4_3x3s1d1_winograd_gemm,
        ncnn::LayerShaderType::convolution_packed_1x1s1d1,
        ncnn::LayerShaderType::convolution_packed_gemm,
        ncnn::LayerShaderType::deconvolution_gemm_packed,
    };
    const uint32_t discrete_keys[] = {
        upix::option_key(dgpu),          upix::option_key(dgpu_fp16u),    upix::option_key(dgpu_sg),
        upix::option_key(dgpu_sg_fp16u), upix::option_key(dgpu_no_lm),    upix::option_key(dgpu_no_lm_sg),
        upix::option_key(dgpu_tc),       upix::option_key(dgpu_tc_fp16u), upix::option_key(dgpu_tc_no_lm),
    };
    for (uint32_t key : discrete_keys) {
        for (int idx : discrete_local_mem_shaders) {
            if (upix::spirv_pack::find(upix::spirv_pack::kKindLayer,
                                       static_cast<uint32_t>(idx), key)
                    .empty()) {
                std::cerr << "missing local-memory SR shader " << idx << " for key=0x"
                          << std::hex << key << std::dec << "\n";
                return 1;
            }
        }
    }
#endif

    std::cout << "ok integrated=0x" << std::hex << upix::option_key(igpu) << " integrated_sg=0x"
              << upix::option_key(igpu_sg) << " discrete=0x" << upix::option_key(dgpu) << " discrete_fp16u=0x"
              << upix::option_key(dgpu_fp16u) << " discrete_sg=0x" << upix::option_key(dgpu_sg)
              << " discrete_sg_fp16u=0x" << upix::option_key(dgpu_sg_fp16u) << " discrete_tc=0x"
              << upix::option_key(dgpu_tc) << " discrete_tc_fp16u=0x" << upix::option_key(dgpu_tc_fp16u)
              << " discrete_tc_no_lm=0x" << upix::option_key(dgpu_tc_no_lm) << std::dec << "\n";

#if NCNN_VULKAN
    upix::spirv_pack::register_ncnn_lookup();
    if (ncnn::create_gpu_instance() == 0 && ncnn::get_gpu_count() > 0) {
        int rc = 0;
        {
            ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(ncnn::get_default_gpu_index());
            if (vkdev == nullptr) {
                std::cerr << "get_gpu_device returned null\n";
                rc = 1;
            } else {
                ncnn::Option opt;
                opt.use_vulkan_compute = true;
                upix::apply_profile(opt, GpuPrecisionProfile::Integrated);
                if (rc == 0) rc = test_pipeline_cache(vkdev);
                if (rc == 0) rc = test_chw_to_hwc_roundtrip(vkdev, opt);
                if (rc == 0) rc = test_crop_kernels(vkdev, opt);
                if (rc == 0) rc = test_clear_and_quantize(vkdev, opt);
                if (rc == 0) rc = test_accumulate_tta_tile(vkdev, opt);
            }
        }
        ncnn::destroy_gpu_instance();
        if (rc != 0) {
            return rc;
        }
        std::cout << "ok vulkan custom pipeline cache and kernel tests\n";
    } else {
        std::cout << "SKIP: no Vulkan device available for custom kernel tests\n";
    }
#endif

    return 0;
}
