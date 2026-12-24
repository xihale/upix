// Vulkan pipeline initialization, runtime snapshot formatter, and kernel selftest.
// Split out of ncnn_gpu_pipeline.cpp for readability.

#include "engine.hpp"
#include "ncnn_engine_impl.hpp"
#include "ncnn_gpu_pipeline_internal.hpp"
#if NCNN_VULKAN
#include "vulkan_shaders.hpp"
#include "spirv_pack.hpp"
#endif
#include "utils/logger.hpp"
#include <net.h>
#if NCNN_VULKAN
#include <gpu.h>
#include <command.h>
#include <pipeline.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace upix {

    auto NCNNEngineImpl::format_vulkan_runtime_snapshot(
        std::string_view stage,
        int width,
        int height,
        int channels,
        size_t submit_budget,
        size_t submit_budget_cap,
        size_t submit_memory_budget_mb,
        double avg_tile_pixels
    ) const -> std::string {
        std::string stream = std::format(
            "stage={}, initialized={}, model_loaded={}, gpu_layout_ready={}, gpu_u8_ready={},"
            " gpu_crop_ready={}, gpu_crop_u8_ready={}, gpu_tile_ready={}, pre_u8={}, post_u8={},"
            " quant_u8={}, fp16_packed={}, fp16_storage={}, fp16_arith={}, int8_storage={},"
            " cooperative_matrix={}, subgroup_ops={}",
            stage, initialized_ ? 1 : 0, model_loaded_ ? 1 : 0,
            gpu_layout_pipeline_ready_ ? 1 : 0, gpu_layout_u8_pipeline_ready_ ? 1 : 0,
            gpu_crop_pipeline_ready_ ? 1 : 0, gpu_crop_u8_pipeline_ready_ ? 1 : 0,
            gpu_tile_pipeline_ready_ ? 1 : 0,
            preproc_hwc_u8_to_chw_ != nullptr ? 1 : 0,
            postproc_chw_to_hwc_u8_ != nullptr ? 1 : 0,
            quantize_hwc_to_u8_ != nullptr ? 1 : 0,
            net_->opt.use_fp16_packed ? 1 : 0, net_->opt.use_fp16_storage ? 1 : 0,
            net_->opt.use_fp16_arithmetic ? 1 : 0, net_->opt.use_int8_storage ? 1 : 0,
            net_->opt.use_cooperative_matrix ? 1 : 0, net_->opt.use_subgroup_ops ? 1 : 0);

        if (vkdev_ != nullptr) {
            stream += std::format(", heap_budget_mb={}", vkdev_->get_heap_budget());
        } else {
            stream += ", heap_budget_mb=-1";
        }

        if (width > 0 && height > 0 && channels > 0) {
            stream += std::format(", input={}x{}x{}, scale={}, output={}x{}",
                                  width, height, channels, scale_factor_,
                                  width * scale_factor_, height * scale_factor_);
        }
        if (submit_budget > 0) {
            stream += std::format(", submit_budget={}", submit_budget);
        }
        if (submit_budget_cap > 0) {
            stream += std::format(", submit_budget_cap={}", submit_budget_cap);
        }
        if (submit_memory_budget_mb > 0) {
            stream += std::format(", submit_mem_budget_mb={}", submit_memory_budget_mb);
        }
        if (avg_tile_pixels >= 0.0) {
            stream += std::format(", avg_tile_pixels={:.6g}", avg_tile_pixels);
        }

        return stream;
    }

    // UPIX_KERNEL_SELFTEST=1: round-trip HWC fp32 -> CHW f16-words -> HWC
    // through the two rewritten layout kernels on deliberately odd dims.
    void NCNNEngineImpl::kernel_selftest() {
        if (vkdev_ == nullptr || preproc_hwc_to_chw_ == nullptr ||
            postproc_chw_to_hwc_ == nullptr) {
            LOG_WARNING("Engine", "SELFTEST pipelines unavailable");
            return;
        }
        constexpr int W = 5, H = 3, C = 3;
        ncnn::VkAllocator* blob = vkdev_->acquire_blob_allocator();
        ncnn::VkAllocator* staging = vkdev_->acquire_staging_allocator();
        detail::VkAllocGuard guard{vkdev_, blob, staging};
        ncnn::Option opt = net_->opt;
        opt.blob_vkallocator = blob;
        opt.workspace_vkallocator = blob;
        opt.staging_vkallocator = staging;

        std::vector<float> src(static_cast<size_t>(W) * H * C);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<float>(i % 251) / 251.0f;
        }

        ncnn::VkCompute cmd(vkdev_);
        std::vector<ncnn::VkMat> keep;
        ncnn::VkMat in_hwc;
        if (!detail::stage_raw_input(cmd, staging, src.data(), src.size() * sizeof(float), 4u,
                             opt, in_hwc, keep)) {
            LOG_WARNING("Engine", "SELFTEST aborted: input staging allocation failed");
            return;
        }

        ncnn::VkMat chw;
        chw.create(W, H, C, 2u, 1, blob);
        if (auto oom = detail::check_vkmat_allocated(chw, "selftest chw")) {
            LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
            return;
        }
        std::vector<ncnn::VkMat> pb(2);
        pb[0] = in_hwc;
        pb[1] = chw;
        std::vector<ncnn::vk_constant_type> pc(4);
        pc[0].i = W; pc[1].i = H; pc[2].i = C; pc[3].i = static_cast<int>(chw.cstep);
        ncnn::VkMat pd;
        pd.w = (C * static_cast<int>(chw.cstep) + 1) / 2; pd.h = 1; pd.c = 1;
        cmd.record_pipeline(preproc_hwc_to_chw_.get(), pb, pc, pd);

        ncnn::VkMat out_hwc;
        out_hwc.create(W, H, C, 4u, 1, blob);
        if (auto oom = detail::check_vkmat_allocated(out_hwc, "selftest out_hwc")) {
            LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
            return;
        }
        std::vector<ncnn::VkMat> qb(2);
        qb[0] = chw;
        qb[1] = out_hwc;
        ncnn::VkMat qd;
        qd.w = W; qd.h = H; qd.c = C;
        cmd.record_pipeline(postproc_chw_to_hwc_.get(), qb, pc, qd);

        ncnn::Mat hwc_dl;
        cmd.record_clone(out_hwc, hwc_dl, opt);
        ncnn::Mat chw_dl;
        cmd.record_clone(chw, chw_dl, opt);
        const int rc = cmd.submit_and_wait();

        int bad = 0;
        double mx = 0.0;
        if (rc == 0 && hwc_dl.data != nullptr && chw_dl.data != nullptr) {
            const auto* got = static_cast<const float*>(hwc_dl.data);
            for (int i = 0; i < W * H * C; ++i) {
                const double d = std::fabs(static_cast<double>(got[i]) - src[static_cast<size_t>(i)]);
                if (d > 1.0 / 512.0) {
                    if (bad < 6) {
                        LOG_INFO("Engine", "SELFTEST mismatch i={} got={:.5f} want={:.5f}", i, got[i], src[static_cast<size_t>(i)]);
                    }
                    ++bad;
                }
                mx = std::max(mx, d);
            }
        } else {
            LOG_WARNING("Engine", "SELFTEST submit rc={} data null", rc);
            bad = -1;
        }
        LOG_INFO("Engine",
                 "SELFTEST roundtrip w={}x{}x{} cstep={} bad={} maxabs={:.5f} => {}",
                 W, H, C, chw.cstep, bad, mx, bad == 0 ? "PASS" : "FAIL");

        // Part 2: crop-u8 kernel with an identity window (mirror border on an
        // exact-size window is the identity map).
        if (preproc_hwc_crop_u8_to_chw_ == nullptr) {
            LOG_WARNING("Engine", "SELFTEST crop-u8 pipeline unavailable");
            return;
        }
        std::vector<uint8_t> src8(static_cast<size_t>(W) * H * C);
        for (size_t i = 0; i < src8.size(); ++i) {
            src8[i] = static_cast<uint8_t>((i * 37) % 256);
        }
        ncnn::VkCompute cmd2(vkdev_);
        std::vector<ncnn::VkMat> keep2;
        ncnn::VkMat u8_full;
        if (!detail::stage_u8_input(cmd2, staging, src8.data(), src8.size(), opt, u8_full, keep2)) {
            LOG_WARNING("Engine", "SELFTEST aborted: u8 staging allocation failed");
            return;
        }
        ncnn::VkMat chw2;
        chw2.create(W, H, C, 2u, 1, blob);
        if (auto oom = detail::check_vkmat_allocated(chw2, "selftest u8 chw")) {
            LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
            return;
        }
        std::vector<ncnn::VkMat> rb(2);
        rb[0] = u8_full;
        rb[1] = chw2;
        std::vector<ncnn::vk_constant_type> rcst(9);
        rcst[0].i = W; rcst[1].i = H; rcst[2].i = C;
        rcst[3].i = 0; rcst[4].i = 0;             // tile_x/y
        rcst[5].i = W; rcst[6].i = H;             // tile_w/h
        rcst[7].i = static_cast<int>(chw2.cstep);
        rcst[8].i = 0;                            // border_replicate → mirror
        ncnn::VkMat rd;
        rd.w = (W + 1) / 2; rd.h = H; rd.c = 1;
        cmd2.record_pipeline(preproc_hwc_crop_u8_to_chw_.get(), rb, rcst, rd);
        ncnn::Mat chw2_dl;
        cmd2.record_clone(chw2, chw2_dl, opt);
        const int rc2 = cmd2.submit_and_wait();
        if (rc2 == 0 && chw2_dl.data != nullptr) {
            const auto* w16dbg = static_cast<const uint16_t*>(chw2_dl.data);
            std::string hex;
            for (int i = 0; i < 8; ++i) {
                hex += std::format("{:04x} ", w16dbg[i]);
            }
            LOG_INFO("Engine", "SELFTEST crop-u8 first halves: {}", hex);
        }
        int bad2 = -2;
        if (rc2 == 0 && chw2_dl.data != nullptr) {
            // create_like may resize to f16 dims — byte layout is identical.
            bad2 = 0;
            const auto* w16 = static_cast<const uint16_t*>(chw2_dl.data);
            for (int c = 0; c < C && bad2 < 6; ++c) {
                for (int off = 0; off < W * H && bad2 < 6; ++off) {
                    const int e = c * static_cast<int>(chw2.cstep) + off;
                    // chw2_dl is an f16-typed Mat: u16 index e IS element e.
                    const uint32_t bits = w16[e];
                    const uint32_t sgn = (bits >> 15) & 1u;
                    const uint32_t exp = (bits >> 10) & 0x1Fu;
                    const uint32_t man = bits & 0x3FFu;
                    float v;
                    if (exp == 0) v = std::ldexp(static_cast<float>(man), -24);
                    else v = std::ldexp(1.0f + static_cast<float>(man) / 1024.0f,
                                        static_cast<int>(exp) - 15);
                    if (sgn) v = -v;
                    const float want =
                        static_cast<float>(src8[(static_cast<size_t>(off) * C) + static_cast<size_t>(c)]) /
                        255.0f;
                    if (std::fabs(v - want) > 2.0f / 255.0f) {
                        LOG_INFO("Engine", "SELFTEST crop-u8 mismatch e={} got={:.5f} want={:.5f} bits={:04x}",
                                 e, v, want, bits);
                        ++bad2;
                    }
                }
            }
        }
        LOG_INFO("Engine", "SELFTEST crop-u8 cstep={} => {}", chw2.cstep,
                 bad2 == 0 ? "PASS" : "FAIL");

        // Part 3: BlendTile lane-read over a synthetic f16 net-output plane.
        if (blend_tile_pipeline_ != nullptr && normalize_quantize_output_pipeline_ != nullptr) {
            constexpr int TW = 5, TH = 3;
            const int cs = static_cast<int>(chw2.cstep);
            std::vector<float> tile_vals(static_cast<size_t>(C) * static_cast<size_t>(cs));
            for (int c = 0; c < C; ++c) {
                for (int off = 0; off < TW * TH; ++off) {
                    tile_vals[static_cast<size_t>(c) * static_cast<size_t>(cs) +
                              static_cast<size_t>(off)] =
                        static_cast<float>((c * 31 + off * 7) % 200) / 200.0f;
                }
            }
            ncnn::VkCompute cmd3(vkdev_);
            std::vector<ncnn::VkMat> keep3;
            // Stage the f16 tile as raw words (bytes identical to an f16 Mat).
            const size_t half_bytes = tile_vals.size() * 2;
            std::vector<uint8_t> f16bytes(half_bytes);
            for (size_t e = 0; e < tile_vals.size(); ++e) {
                // Stage positive synthetic values as truncated fp16 words.
                const float v = tile_vals[e];
                uint16_t h;
                // simple conversion via rounding float bits
                const uint32_t fb = [&] {
                    uint32_t u;
                    std::memcpy(&u, &v, 4);
                    return u;
                }();
                const uint32_t sgn = (fb >> 16) & 0x8000u;
                int32_t ex = static_cast<int32_t>((fb >> 23) & 0xFFu) - 127 + 15;
                uint32_t ma = (fb >> 13) & 0x3FFu;
                if (ex <= 0) { h = 0; } else if (ex >= 31) { h = 0x7C00; }
                else { h = static_cast<uint16_t>(sgn | (static_cast<uint32_t>(ex) << 10) | ma); }
                f16bytes[e * 2] = static_cast<uint8_t>(h & 0xFF);
                f16bytes[e * 2 + 1] = static_cast<uint8_t>(h >> 8);
                // The CPU oracle must quantize the fp16 value actually uploaded,
                // rather than the original float on the other side of a byte boundary.
                const auto exponent = (h >> 10) & 0x1Fu;
                const auto mantissa = h & 0x3FFu;
                tile_vals[e] = exponent == 0
                    ? std::ldexp(static_cast<float>(mantissa), -24)
                    : std::ldexp(1.0f + static_cast<float>(mantissa) / 1024.0f,
                                 static_cast<int>(exponent) - 15);
            }
            ncnn::VkMat tile_f16;
            if (!detail::stage_raw_input(cmd3, staging, f16bytes.data(), half_bytes, 2u,
                                 opt, tile_f16, keep3)) {
                LOG_WARNING("Engine", "SELFTEST aborted: fp16 tile staging allocation failed");
                return;
            }
            ncnn::VkMat acc, wgt;
            acc.create(TW, TH, C, 4u, 1, blob);
            wgt.create(static_cast<int>(TW * TH), 4u, 1, blob);
            if (auto oom = detail::check_vkmat_allocated(acc, "selftest tile accumulator")) {
                LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                return;
            }
            if (auto oom = detail::check_vkmat_allocated(wgt, "selftest tile weight map")) {
                LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                return;
            }
            // Zero the accumulators: blend accumulates with +=.
            {
                std::vector<ncnn::VkMat> cb(1);
                cb[0] = acc;
                std::vector<ncnn::vk_constant_type> cc(1);
                cc[0].i = TW * TH * C;
                ncnn::VkMat cd;
                cd.w = TW * TH * C; cd.h = 1; cd.c = 1;
                cmd3.record_pipeline(clear_output_pipeline_.get(), cb, cc, cd);
                cb[0] = wgt;
                cc[0].i = TW * TH;
                cd.w = TW * TH;
                cmd3.record_pipeline(clear_output_pipeline_.get(), cb, cc, cd);
            }
            std::vector<ncnn::VkMat> bb(3);
            bb[0] = tile_f16;
            bb[1] = acc;
            bb[2] = wgt;
            std::vector<ncnn::vk_constant_type> bc(16);
            bc[0].i = TW; bc[1].i = TH; bc[2].i = C;
            bc[3].i = TW; bc[4].i = TH;             // out_w/h
            bc[5].i = 0;  bc[6].i = 0;              // out_x/y
            bc[7].i = 0;                            // overlap
            bc[8].i = TW; bc[9].i = TH;             // src full dims
            bc[10].i = 0; bc[11].i = 0;             // src offsets
            bc[12].i = cs;                          // src_cstep
            bc[13].i = 0;                            // dst_row0 (full image)
            bc[14].i = 0;                            // y_start
            bc[15].i = TH;                           // clipped_h
            ncnn::VkMat bd;
            bd.w = TW; bd.h = TH; bd.c = 1;
            cmd3.record_pipeline(blend_tile_pipeline_.get(), bb, bc, bd);

            // Part 4: normalize+quantize over the blended result.
            ncnn::VkMat u8out;
            u8out.create((TW * TH * C + 3) / 4, 4u, 1, blob);
            if (auto oom = detail::check_vkmat_allocated(u8out, "selftest u8 output")) {
                LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                return;
            }
            std::vector<ncnn::VkMat> nb(3);
            nb[0] = acc;
            nb[1] = wgt;
            nb[2] = u8out;
            std::vector<ncnn::vk_constant_type> nc2(2);
            nc2[0].i = TW * TH; nc2[1].i = C;
            ncnn::VkMat nd;
            nd.w = (C == 3) ? ((TW * TH + 3) / 4) : ((TW * TH * C + 3) / 4);
            nd.h = 1; nd.c = 1;
            cmd3.record_pipeline(normalize_quantize_output_pipeline_.get(), nb, nc2, nd);

            ncnn::Mat acc_dl;
            cmd3.record_clone(acc, acc_dl, opt);
            ncnn::Mat u8_dl;
            {
                const int words = (TW * TH * C + 3) / 4;
                u8_dl.create(words, static_cast<size_t>(4), 1);
                if (u8_dl.data == nullptr) {
                    LOG_WARNING("Engine", "SELFTEST aborted: host download scratch allocation failed");
                    return;
                }
                cmd3.record_clone(u8out, u8_dl, opt);
            }
            const int rc3 = cmd3.submit_and_wait();

            int badb = -3, badq = -3;
            if (rc3 == 0 && acc_dl.data != nullptr && u8_dl.data != nullptr) {
                badb = 0; badq = 0;
                const auto* gota = static_cast<const float*>(acc_dl.data);
                const auto* got8 = static_cast<const uint8_t*>(u8_dl.data);
                for (int c = 0; c < C && (badb < 6 || badq < 6); ++c) {
                    for (int off = 0; off < TW * TH && (badb < 6 || badq < 6); ++off) {
                        const int di = off * C + c;
                        const float want =
                            tile_vals[static_cast<size_t>(c) * static_cast<size_t>(cs) +
                                      static_cast<size_t>(off)];
                        if (std::fabs(gota[di] - want) > 1.0f / 512.0f) {
                            LOG_INFO("Engine", "SELFTEST blend mismatch px={} c={} got={:.5f} want={:.5f}",
                                     off, c, gota[di], want);
                            ++badb;
                        }
                        const uint8_t wantb = static_cast<uint8_t>(
                            std::lround(std::clamp(want * 255.0f, 0.0f, 255.0f)));
                        if (got8[di] != wantb && badq < 6) {
                            LOG_INFO("Engine", "SELFTEST quant mismatch e={} got={} want={}",
                                     di, got8[di], wantb);
                            ++badq;
                        }
                    }
                }
            }
            LOG_INFO("Engine", "SELFTEST blend => {} quant => {}",
                     badb == 0 ? "PASS" : "FAIL", badq == 0 ? "PASS" : "FAIL");
        }
    }

    bool NCNNEngineImpl::init_gpu_layout_pipelines() {
        if (vkdev_ == nullptr) {
            return false;
        }

        static std::vector<uint32_t> spirv_hwc_to_chw;
        static std::vector<uint32_t> spirv_hwc_u8_to_chw;
        static std::vector<uint32_t> spirv_chw_to_hwc;
        static std::vector<uint32_t> spirv_chw_to_hwc_u8;
        static std::vector<uint32_t> spirv_hwc_to_u8;
        static std::mutex spirv_mutex;

        bool u8_shader_ready = true;
        {
            std::lock_guard<std::mutex> lock(spirv_mutex);
            if (spirv_hwc_to_chw.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcToChw,
                                                        detail::kHwcToChwComp, net_->opt,
                                                        spirv_hwc_to_chw)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan HWC->CHW shader");
                    return false;
                }
            }
            if (spirv_chw_to_hwc.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::ChwToHwc,
                                                        detail::kChwToHwcComp, net_->opt,
                                                        spirv_chw_to_hwc)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan CHW->HWC shader");
                    return false;
                }
            }
            if (spirv_hwc_u8_to_chw.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcU8ToChw,
                                                        detail::kHwcU8ToChwComp, net_->opt,
                                                        spirv_hwc_u8_to_chw)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan HWC-u8->CHW shader");
                    u8_shader_ready = false;
                }
            }
            if (spirv_chw_to_hwc_u8.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::ChwToHwcU8,
                                                        detail::kChwToHwcU8Comp, net_->opt,
                                                        spirv_chw_to_hwc_u8)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan CHW->HWC-u8 shader");
                    u8_shader_ready = false;
                }
            }
            if (spirv_hwc_to_u8.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcFloatToU8,
                                                        detail::kHwcFloatToU8Comp, net_->opt,
                                                        spirv_hwc_to_u8)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan HWC-float->u8 shader");
                    u8_shader_ready = false;
                }
            }
        }

        preproc_hwc_to_chw_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        preproc_hwc_to_chw_->set_optimal_local_size_xyz(64, 1, 1);
        if (preproc_hwc_to_chw_->create(spirv_hwc_to_chw.data(), spirv_hwc_to_chw.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan HWC->CHW pipeline");
            preproc_hwc_to_chw_.reset();
            return false;
        }

        postproc_chw_to_hwc_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        postproc_chw_to_hwc_->set_optimal_local_size_xyz(8, 8, 1);
        if (postproc_chw_to_hwc_->create(spirv_chw_to_hwc.data(), spirv_chw_to_hwc.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan CHW->HWC pipeline");
            postproc_chw_to_hwc_.reset();
            preproc_hwc_to_chw_.reset();
            return false;
        }

        preproc_hwc_u8_to_chw_.reset();
        postproc_chw_to_hwc_u8_.reset();
        quantize_hwc_to_u8_.reset();
        if (u8_shader_ready) {
            preproc_hwc_u8_to_chw_ = std::make_unique<ncnn::Pipeline>(vkdev_);
            preproc_hwc_u8_to_chw_->set_optimal_local_size_xyz(64, 1, 1);
            if (preproc_hwc_u8_to_chw_->create(spirv_hwc_u8_to_chw.data(), spirv_hwc_u8_to_chw.size() * 4, {}) != 0) {
                LOG_WARNING("Engine", "Failed to create Vulkan HWC-u8->CHW pipeline");
                preproc_hwc_u8_to_chw_.reset();
                u8_shader_ready = false;
            }

            if (u8_shader_ready) {
                postproc_chw_to_hwc_u8_ = std::make_unique<ncnn::Pipeline>(vkdev_);
                postproc_chw_to_hwc_u8_->set_optimal_local_size_xyz(64, 1, 1);
                if (postproc_chw_to_hwc_u8_->create(spirv_chw_to_hwc_u8.data(), spirv_chw_to_hwc_u8.size() * 4, {}) != 0) {
                    LOG_WARNING("Engine", "Failed to create Vulkan CHW->HWC-u8 pipeline");
                    postproc_chw_to_hwc_u8_.reset();
                    u8_shader_ready = false;
                }
            }

            if (u8_shader_ready) {
                quantize_hwc_to_u8_ = std::make_unique<ncnn::Pipeline>(vkdev_);
                quantize_hwc_to_u8_->set_optimal_local_size_xyz(256, 1, 1);
                if (quantize_hwc_to_u8_->create(spirv_hwc_to_u8.data(), spirv_hwc_to_u8.size() * 4, {}) != 0) {
                    LOG_WARNING("Engine", "Failed to create Vulkan HWC-float->u8 pipeline");
                    quantize_hwc_to_u8_.reset();
                    u8_shader_ready = false;
                }
            }
        }

        if (!u8_shader_ready) {
            preproc_hwc_u8_to_chw_.reset();
            postproc_chw_to_hwc_u8_.reset();
            quantize_hwc_to_u8_.reset();
        }

        return true;
    }

    bool NCNNEngineImpl::init_gpu_crop_pipeline() {
        if (vkdev_ == nullptr) {
            return false;
        }

        static std::vector<uint32_t> spirv_crop;
        static std::vector<uint32_t> spirv_crop_u8;
        static std::mutex spirv_mutex;

        bool crop_u8_ready = true;
        {
            std::lock_guard<std::mutex> lock(spirv_mutex);
            if (spirv_crop.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcCropToChw,
                                                        detail::kHwcCropToChwComp, net_->opt,
                                                        spirv_crop)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan HWC crop shader");
                    return false;
                }
            }
            if (spirv_crop_u8.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::HwcCropU8ToChw,
                                                        detail::kHwcCropU8ToChwComp, net_->opt,
                                                        spirv_crop_u8)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan HWC-u8 crop shader");
                    crop_u8_ready = false;
                }
            }
        }

        preproc_hwc_crop_to_chw_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        preproc_hwc_crop_to_chw_->set_optimal_local_size_xyz(16, 16, 1);
        if (preproc_hwc_crop_to_chw_->create(spirv_crop.data(), spirv_crop.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan HWC crop pipeline");
            preproc_hwc_crop_to_chw_.reset();
            return false;
        }

        preproc_hwc_crop_u8_to_chw_.reset();
        if (crop_u8_ready) {
            preproc_hwc_crop_u8_to_chw_ = std::make_unique<ncnn::Pipeline>(vkdev_);
            preproc_hwc_crop_u8_to_chw_->set_optimal_local_size_xyz(16, 16, 1);
            if (preproc_hwc_crop_u8_to_chw_->create(spirv_crop_u8.data(), spirv_crop_u8.size() * 4, {}) != 0) {
                LOG_WARNING("Engine", "Failed to create Vulkan HWC-u8 crop pipeline");
                preproc_hwc_crop_u8_to_chw_.reset();
            }
        }

        return true;
    }

    bool NCNNEngineImpl::init_gpu_tile_pipelines() {
        if (vkdev_ == nullptr) {
            return false;
        }

        static std::vector<uint32_t> spirv_clear;
        static std::vector<uint32_t> spirv_blend;
        static std::vector<uint32_t> spirv_normalize;
        static std::vector<uint32_t> spirv_normalize_quantize;
        static std::mutex spirv_mutex;

        {
            std::lock_guard<std::mutex> lock(spirv_mutex);
            if (spirv_clear.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::Clear, detail::kClearComp,
                                                        net_->opt, spirv_clear)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan clear shader");
                    return false;
                }
            }
            if (spirv_blend.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::BlendTile,
                                                        detail::kBlendTileComp, net_->opt,
                                                        spirv_blend)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan blend shader");
                    return false;
                }
            }
            if (spirv_normalize.empty()) {
                if (!spirv_pack::load_or_compile_custom(detail::CustomShader::NormalizeByWeight,
                                                        detail::kNormalizeByWeightComp, net_->opt,
                                                        spirv_normalize)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan normalize shader");
                    return false;
                }
            }
            if (spirv_normalize_quantize.empty()) {
                if (!spirv_pack::load_or_compile_custom(
                        detail::CustomShader::NormalizeQuantizeByWeight,
                        detail::kNormalizeQuantizeByWeightComp, net_->opt,
                        spirv_normalize_quantize)) {
                    LOG_WARNING("Engine", "Failed to compile Vulkan normalize+quantize shader");
                    return false;
                }
            }
        }

        clear_output_pipeline_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        clear_output_pipeline_->set_optimal_local_size_xyz(256, 1, 1);
        if (clear_output_pipeline_->create(spirv_clear.data(), spirv_clear.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan clear pipeline");
            clear_output_pipeline_.reset();
            return false;
        }

        blend_tile_pipeline_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        blend_tile_pipeline_->set_optimal_local_size_xyz(16, 16, 1);
        if (blend_tile_pipeline_->create(spirv_blend.data(), spirv_blend.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan tile blend pipeline");
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        normalize_output_pipeline_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        normalize_output_pipeline_->set_optimal_local_size_xyz(256, 1, 1);
        if (normalize_output_pipeline_->create(spirv_normalize.data(), spirv_normalize.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan normalize pipeline");
            normalize_output_pipeline_.reset();
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        normalize_quantize_output_pipeline_ = std::make_unique<ncnn::Pipeline>(vkdev_);
        normalize_quantize_output_pipeline_->set_optimal_local_size_xyz(256, 1, 1);
        if (normalize_quantize_output_pipeline_->create(spirv_normalize_quantize.data(), spirv_normalize_quantize.size() * 4, {}) != 0) {
            LOG_WARNING("Engine", "Failed to create Vulkan normalize+quantize pipeline");
            normalize_quantize_output_pipeline_.reset();
            normalize_output_pipeline_.reset();
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        return true;
    }

} // namespace upix
