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
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace upix {

#if NCNN_VULKAN
namespace detail {

namespace {

struct CustomPipelineCacheKey {
    const ncnn::VulkanDevice* vkdev;
    uint32_t opt_key;
    CustomShader shader;

    bool operator==(const CustomPipelineCacheKey& o) const {
        return vkdev == o.vkdev && opt_key == o.opt_key && shader == o.shader;
    }
};

struct CustomPipelineCacheKeyHash {
    size_t operator()(const CustomPipelineCacheKey& k) const {
        size_t h = std::hash<const void*>{}(k.vkdev);
        h ^= std::hash<uint32_t>{}(k.opt_key) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint32_t>{}(static_cast<uint32_t>(k.shader)) + 0x9e3779b97f4a7c15ULL +
             (h << 6) + (h >> 2);
        return h;
    }
};

} // namespace

std::shared_ptr<ncnn::Pipeline> acquire_custom_pipeline(
    const ncnn::VulkanDevice* vkdev,
    const ncnn::Option& opt,
    CustomShader shader,
    const char* src,
    int local_size_x,
    int local_size_y,
    int local_size_z) {
    if (vkdev == nullptr || src == nullptr) {
        return nullptr;
    }

    static std::mutex cache_mutex;
    static std::unordered_map<CustomPipelineCacheKey, std::weak_ptr<ncnn::Pipeline>,
                              CustomPipelineCacheKeyHash>
        cache;

    const CustomPipelineCacheKey key{vkdev, option_key(opt), shader};
    std::lock_guard<std::mutex> lock(cache_mutex);

    if (auto it = cache.find(key); it != cache.end()) {
        if (auto existing = it->second.lock()) {
            return existing;
        }
        cache.erase(it);
    }

    std::vector<uint32_t> spv;
    if (!spirv_pack::load_or_compile_custom(shader, src, opt, spv)) {
        LOG_WARNING("Engine", "Failed to compile Vulkan custom shader id={} key=0x{:x}",
                    static_cast<uint32_t>(shader), key.opt_key);
        return nullptr;
    }

    auto pipe = std::make_shared<ncnn::Pipeline>(vkdev);
    pipe->set_optimal_local_size_xyz(local_size_x, local_size_y, local_size_z);
    if (pipe->create(spv.data(), spv.size() * 4, {}) != 0) {
        LOG_WARNING("Engine", "Failed to create Vulkan custom pipeline id={} key=0x{:x}",
                    static_cast<uint32_t>(shader), key.opt_key);
        return nullptr;
    }

    cache.emplace(key, pipe);
    return pipe;
}

} // namespace detail
#endif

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
            stream +=
                std::format(", direct_staging={}, heap_budget_mb={}",
                            detail::should_use_direct_staging_shaders(vkdev_->info) ? 1 : 0, vkdev_->get_heap_budget());
        } else {
            stream += ", direct_staging=0, heap_budget_mb=-1";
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
        ncnn::VkAllocator* blob = vkdev_->acquire_blob_allocator();
        ncnn::VkAllocator* staging = vkdev_->acquire_staging_allocator();
        detail::VkAllocGuard guard{vkdev_, blob, staging};
        ncnn::Option opt = net_->opt;
        opt.blob_vkallocator = blob;
        opt.workspace_vkallocator = blob;
        opt.staging_vkallocator = staging;
        const auto device_submit_mutex = detail::acquire_vulkan_device_submit_mutex(vkdev_);

        auto run_roundtrip = [&](int W, int H, int ch) {
            std::vector<float> src(static_cast<size_t>(W) * static_cast<size_t>(H) *
                                   static_cast<size_t>(ch));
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
            chw.create(W, H, ch, 2u, 1, blob);
            if (auto oom = detail::check_vkmat_allocated(chw, "selftest chw")) {
                LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                return;
            }
            detail::record_hwc_to_chw(cmd, preproc_hwc_to_chw_.get(), in_hwc, chw, W, H, ch);

            ncnn::VkMat out_hwc;
            out_hwc.create(W, H, ch, 4u, 1, blob);
            if (auto oom = detail::check_vkmat_allocated(out_hwc, "selftest out_hwc")) {
                LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                return;
            }
            detail::record_chw_to_hwc(cmd, postproc_chw_to_hwc_.get(), chw, out_hwc, W, H, ch);

            ncnn::Mat hwc_dl;
            cmd.record_clone(out_hwc, hwc_dl, opt);
            ncnn::Mat chw_dl;
            cmd.record_clone(chw, chw_dl, opt);
            const int rc = detail::submit_and_wait_locked(cmd, device_submit_mutex);

            int bad = 0;
            double mx = 0.0;
            if (rc == 0 && hwc_dl.data != nullptr && chw_dl.data != nullptr) {
                const auto* got = static_cast<const float*>(hwc_dl.data);
                for (int i = 0; i < W * H * ch; ++i) {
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
                     W, H, ch, chw.cstep, bad, mx, bad == 0 ? "PASS" : "FAIL");
        };

        auto run_u8_roundtrip = [&](int W, int H, int ch) {
            if (preproc_hwc_u8_to_chw_ == nullptr || postproc_chw_to_hwc_u8_ == nullptr) {
                return;
            }
            const size_t total_bytes =
                static_cast<size_t>(W) * static_cast<size_t>(H) * static_cast<size_t>(ch);
            std::vector<uint8_t> src(total_bytes);
            for (size_t i = 0; i < src.size(); ++i) {
                src[i] = static_cast<uint8_t>((i * 37 + 13) % 256);
            }

            ncnn::VkCompute cmd(vkdev_);
            std::vector<ncnn::VkMat> keep;
            ncnn::VkMat in_u8;
            if (!detail::stage_u8_input(cmd, staging, src.data(), src.size(), opt, in_u8, keep)) {
                LOG_WARNING("Engine", "SELFTEST u8 aborted: input staging allocation failed");
                return;
            }

            ncnn::VkMat chw;
            chw.create(W, H, ch, 2u, 1, blob);
            if (auto oom = detail::check_vkmat_allocated(chw, "selftest u8 chw")) {
                LOG_WARNING("Engine", "SELFTEST u8 aborted: {}", oom->message);
                return;
            }
            detail::record_hwc_u8_to_chw(cmd, preproc_hwc_u8_to_chw_.get(), in_u8, chw, W, H, ch);

            ncnn::VkMat out_u8;
            out_u8.create(static_cast<int>((total_bytes + 3u) / 4u), 4u, blob);
            if (auto oom = detail::check_vkmat_allocated(out_u8, "selftest out_u8")) {
                LOG_WARNING("Engine", "SELFTEST u8 aborted: {}", oom->message);
                return;
            }
            detail::record_chw_to_hwc_u8(cmd, postproc_chw_to_hwc_u8_.get(), chw, out_u8, W, H, ch);

            ncnn::Mat u8_dl = detail::record_u8_download(cmd, out_u8, opt);
            const int rc = detail::submit_and_wait_locked(cmd, device_submit_mutex);

            int bad = 0;
            if (rc == 0 && u8_dl.data != nullptr) {
                const auto* got = static_cast<const uint8_t*>(u8_dl.data);
                for (size_t i = 0; i < total_bytes; ++i) {
                    if (got[i] != src[i]) {
                        if (bad < 6) {
                            LOG_INFO("Engine", "SELFTEST u8 mismatch i={} got={} want={}", i, got[i], src[i]);
                        }
                        ++bad;
                    }
                }
            } else {
                LOG_WARNING("Engine", "SELFTEST u8 submit rc={} data null", rc);
                bad = -1;
            }
            LOG_INFO("Engine",
                     "SELFTEST u8 roundtrip w={}x{}x{} cstep={} bad={} => {}",
                     W, H, ch, chw.cstep, bad, bad == 0 ? "PASS" : "FAIL");
        };

        for (int ch : {1, 3, 4}) {
            for (auto [w, h] : {std::pair{5, 3}, std::pair{8, 4}, std::pair{257, 17}, std::pair{512, 512}}) {
                run_roundtrip(w, h, ch);
                run_u8_roundtrip(w, h, ch);
            }
        }

        auto decode_fp16 = [](uint16_t bits) -> float {
            const uint32_t sgn = (bits >> 15) & 1u;
            const uint32_t exp = (bits >> 10) & 0x1Fu;
            const uint32_t man = bits & 0x3FFu;
            float v;
            if (exp == 0) {
                v = std::ldexp(static_cast<float>(man), -24);
            } else {
                v = std::ldexp(1.0f + static_cast<float>(man) / 1024.0f, static_cast<int>(exp) - 15);
            }
            return sgn != 0u ? -v : v;
        };

        // Part 2: crop-u8 kernel with both mirror and replicate borders across
        // RGB/RGBA inputs and even (in-bounds) / odd (border-overhang) dims.
        if (preproc_hwc_crop_u8_to_chw_ == nullptr) {
            LOG_WARNING("Engine", "SELFTEST crop-u8 pipeline unavailable");
            return;
        }
        struct CropTestCase {
            int src_w;
            int src_h;
            int src_ch;
            int dst_ch;
            int tile_x;
            int tile_y;
            int tile_w;
            int tile_h;
        };
        const CropTestCase crop_cases[] = {
            {5, 3, 3, 3, -1, -1, 7, 5}, {5, 3, 4, 3, -1, -1, 7, 5}, {5, 3, 4, 4, -1, -1, 7, 5},
            {72, 6, 3, 3, 2, 1, 68, 4}, {72, 6, 4, 3, 2, 1, 68, 4}, {72, 6, 4, 4, 2, 1, 68, 4},
        };
        for (const auto& tc : crop_cases) {
            std::vector<uint8_t> src8(static_cast<size_t>(tc.src_w) * static_cast<size_t>(tc.src_h) *
                                      static_cast<size_t>(tc.src_ch));
            for (size_t i = 0; i < src8.size(); ++i) {
                src8[i] = static_cast<uint8_t>((i * 37 + 11) % 256);
            }
            for (bool border_replicate : {false, true}) {
                ncnn::VkCompute cmd2(vkdev_);
                std::vector<ncnn::VkMat> keep2;
                ncnn::VkMat u8_full;
                if (!detail::stage_u8_input(cmd2, staging, src8.data(), src8.size(), opt, u8_full, keep2)) {
                    LOG_WARNING("Engine", "SELFTEST aborted: u8 staging allocation failed");
                    return;
                }
                detail::TilePadInfo crop_pad{};
                crop_pad.net_tile_x = tc.tile_x;
                crop_pad.net_tile_y = tc.tile_y;
                crop_pad.net_in_w = tc.tile_w;
                crop_pad.net_in_h = tc.tile_h;
                ncnn::VkMat chw2;
                chw2.create(crop_pad.net_in_w, crop_pad.net_in_h, tc.dst_ch, 2u, 1, blob);
                if (auto oom = detail::check_vkmat_allocated(chw2, "selftest u8 chw")) {
                    LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                    return;
                }
                detail::record_crop_to_chw(cmd2, preproc_hwc_crop_u8_to_chw_.get(), u8_full, chw2, tc.src_w, tc.src_h,
                                           tc.dst_ch, crop_pad, border_replicate, /*transform_id=*/0, tc.src_ch);
                ncnn::Mat chw2_dl;
                cmd2.record_clone(chw2, chw2_dl, opt);
                const int rc2 = detail::submit_and_wait_locked(cmd2, device_submit_mutex);
                int bad2 = -2;
                if (rc2 == 0 && chw2_dl.data != nullptr) {
                    bad2 = 0;
                    const auto* w16 = static_cast<const uint16_t*>(chw2_dl.data);
                    const std::vector<uint8_t> want_hwc = detail::extract_tile_hwc(
                        src8.data(), tc.src_w, tc.src_h, tc.src_ch, crop_pad, border_replicate);
                    const int plane = crop_pad.net_in_w * crop_pad.net_in_h;
                    for (int c = 0; c < tc.dst_ch && bad2 < 6; ++c) {
                        for (int off = 0; off < plane && bad2 < 6; ++off) {
                            const int e = c * static_cast<int>(chw2.cstep) + off;
                            const float v = decode_fp16(w16[e]);
                            const float want =
                                static_cast<float>(want_hwc[static_cast<size_t>(off) * static_cast<size_t>(tc.src_ch) +
                                                            static_cast<size_t>(c)]) /
                                255.0f;
                            if (std::fabs(v - want) > 2.0f / 255.0f) {
                                LOG_INFO("Engine",
                                         "SELFTEST crop-u8(src={}->{}, {}x{}, rep={}) mismatch e={} got={:.5f} "
                                         "want={:.5f} bits={:04x}",
                                         tc.src_ch, tc.dst_ch, tc.tile_w, tc.tile_h, border_replicate ? 1 : 0, e, v,
                                         want, static_cast<uint32_t>(w16[e]));
                                ++bad2;
                            }
                        }
                    }
                }
                LOG_INFO("Engine", "SELFTEST crop-u8(src={}->{}, {}x{}, rep={}) cstep={} => {}", tc.src_ch, tc.dst_ch,
                         tc.tile_w, tc.tile_h, border_replicate ? 1 : 0, chw2.cstep, bad2 == 0 ? "PASS" : "FAIL");
            }
        }

        // Part 2b: float crop-to-chw kernel for RGB/RGBA across even and odd dims.
        if (preproc_hwc_crop_to_chw_ != nullptr) {
            for (const auto& tc : crop_cases) {
                std::vector<float> srcf(static_cast<size_t>(tc.src_w) * static_cast<size_t>(tc.src_h) *
                                        static_cast<size_t>(tc.src_ch));
                for (size_t i = 0; i < srcf.size(); ++i) {
                    srcf[i] = static_cast<float>((i * 41 + 7) % 251) / 251.0f;
                }
                for (bool border_replicate : {false, true}) {
                    ncnn::VkCompute cmdf(vkdev_);
                    std::vector<ncnn::VkMat> keepf;
                    ncnn::VkMat f32_full;
                    if (!detail::stage_raw_input(cmdf, staging, srcf.data(), srcf.size() * sizeof(float), 4u, opt,
                                                 f32_full, keepf)) {
                        LOG_WARNING("Engine", "SELFTEST aborted: fp32 crop staging allocation failed");
                        return;
                    }
                    detail::TilePadInfo crop_pad{};
                    crop_pad.net_tile_x = tc.tile_x;
                    crop_pad.net_tile_y = tc.tile_y;
                    crop_pad.net_in_w = tc.tile_w;
                    crop_pad.net_in_h = tc.tile_h;
                    ncnn::VkMat chwf;
                    chwf.create(crop_pad.net_in_w, crop_pad.net_in_h, tc.dst_ch, 2u, 1, blob);
                    if (auto oom = detail::check_vkmat_allocated(chwf, "selftest fp32 crop chw")) {
                        LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                        return;
                    }
                    detail::record_crop_to_chw(cmdf, preproc_hwc_crop_to_chw_.get(), f32_full, chwf, tc.src_w, tc.src_h,
                                               tc.dst_ch, crop_pad, border_replicate, /*transform_id=*/0, tc.src_ch);
                    ncnn::Mat chwf_dl;
                    cmdf.record_clone(chwf, chwf_dl, opt);
                    const int rcf = detail::submit_and_wait_locked(cmdf, device_submit_mutex);
                    int badf = -2;
                    if (rcf == 0 && chwf_dl.data != nullptr) {
                        badf = 0;
                        const auto* w16 = static_cast<const uint16_t*>(chwf_dl.data);
                        const std::vector<float> want_hwc = detail::extract_tile_hwc(
                            srcf.data(), tc.src_w, tc.src_h, tc.src_ch, crop_pad, border_replicate);
                        const int plane = crop_pad.net_in_w * crop_pad.net_in_h;
                        for (int c = 0; c < tc.dst_ch && badf < 6; ++c) {
                            for (int off = 0; off < plane && badf < 6; ++off) {
                                const int e = c * static_cast<int>(chwf.cstep) + off;
                                const float v = decode_fp16(w16[e]);
                                const float want = want_hwc[static_cast<size_t>(off) * static_cast<size_t>(tc.src_ch) +
                                                            static_cast<size_t>(c)];
                                if (std::fabs(v - want) > 1.0f / 512.0f) {
                                    LOG_INFO("Engine",
                                             "SELFTEST crop-f32(src={}->{}, {}x{}, rep={}) mismatch e={} got={:.5f} "
                                             "want={:.5f}",
                                             tc.src_ch, tc.dst_ch, tc.tile_w, tc.tile_h, border_replicate ? 1 : 0, e, v,
                                             want);
                                    ++badf;
                                }
                            }
                        }
                    }
                    LOG_INFO("Engine", "SELFTEST crop-f32(src={}->{}, {}x{}, rep={}) cstep={} => {}", tc.src_ch,
                             tc.dst_ch, tc.tile_w, tc.tile_h, border_replicate ? 1 : 0, chwf.cstep,
                             badf == 0 ? "PASS" : "FAIL");
                }
            }
        }

        // Part 3 & 4: BlendTile + NormalizeQuantize across 3/4 channels,
        // 3->4 RGBA output stride, and odd/even dimensions.
        if (blend_tile_pipeline_ != nullptr && normalize_quantize_output_pipeline_ != nullptr &&
            clear_output_pipeline_ != nullptr) {
            struct BlendQuantCase {
                int tw;
                int th;
                int ch;
                int out_ch;
            };
            const BlendQuantCase bq_cases[] = {
                {5, 3, 3, 3}, {5, 3, 3, 4}, {5, 3, 4, 4}, {68, 4, 3, 3}, {68, 4, 3, 4}, {68, 4, 4, 4},
            };
            for (const auto& bq : bq_cases) {
                const int TW = bq.tw;
                const int TH = bq.th;
                const int ch = bq.ch;
                const int out_ch = bq.out_ch;
                ncnn::VkMat tile_ref;
                tile_ref.create(TW, TH, ch, 2u, 1, blob);
                if (auto oom = detail::check_vkmat_allocated(tile_ref, "selftest tile ref")) {
                    LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                    return;
                }
                const int cs = static_cast<int>(tile_ref.cstep);
                std::vector<float> tile_vals(static_cast<size_t>(ch) * static_cast<size_t>(cs), 0.0f);
                for (int c = 0; c < ch; ++c) {
                    for (int off = 0; off < TW * TH; ++off) {
                        tile_vals[static_cast<size_t>(c) * static_cast<size_t>(cs) + static_cast<size_t>(off)] =
                            static_cast<float>((c * 31 + off * 7) % 200) / 200.0f;
                    }
                }
                ncnn::VkCompute cmd3(vkdev_);
                std::vector<ncnn::VkMat> keep3;
                const size_t half_bytes = tile_vals.size() * 2;
                std::vector<uint8_t> f16bytes(half_bytes);
                for (size_t e = 0; e < tile_vals.size(); ++e) {
                    const float v = tile_vals[e];
                    uint16_t h;
                    const uint32_t fb = [&] {
                        uint32_t u;
                        std::memcpy(&u, &v, 4);
                        return u;
                    }();
                    const uint32_t sgn = (fb >> 16) & 0x8000u;
                    int32_t ex = static_cast<int32_t>((fb >> 23) & 0xFFu) - 127 + 15;
                    uint32_t ma = (fb >> 13) & 0x3FFu;
                    if (ex <= 0) {
                        h = 0;
                    } else if (ex >= 31) {
                        h = 0x7C00;
                    } else {
                        h = static_cast<uint16_t>(sgn | (static_cast<uint32_t>(ex) << 10) | ma);
                    }
                    f16bytes[e * 2] = static_cast<uint8_t>(h & 0xFF);
                    f16bytes[e * 2 + 1] = static_cast<uint8_t>(h >> 8);
                    tile_vals[e] = decode_fp16(h);
                }
                ncnn::VkMat tile_f16;
                if (!detail::stage_raw_input(cmd3, staging, f16bytes.data(), half_bytes, 2u, opt, tile_f16, keep3)) {
                    LOG_WARNING("Engine", "SELFTEST aborted: fp16 tile staging allocation failed");
                    return;
                }
                ncnn::VkMat acc, wgt;
                acc.create(TW * TH * ch, 4u, 1, blob);
                wgt.create(TW * TH, 4u, 1, blob);
                if (auto oom = detail::check_vkmat_allocated(acc, "selftest tile accumulator")) {
                    LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                    return;
                }
                if (auto oom = detail::check_vkmat_allocated(wgt, "selftest tile weight map")) {
                    LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                    return;
                }
                detail::record_clear_acc_weight(cmd3, clear_output_pipeline_.get(), acc, TW * TH * ch, wgt, TW * TH);
                std::vector<ncnn::VkMat> bb(3);
                bb[0] = tile_f16;
                bb[1] = acc;
                bb[2] = wgt;
                std::vector<ncnn::vk_constant_type> bc(18);
                bc[0].i = TW;
                bc[1].i = TH;
                bc[2].i = ch;
                bc[3].i = TW;
                bc[4].i = TH;
                bc[5].i = 0;
                bc[6].i = 0;
                bc[7].i = 0;
                bc[8].i = TW;
                bc[9].i = TH;
                bc[10].i = 0;
                bc[11].i = 0;
                bc[12].i = cs;
                bc[13].i = 0;
                bc[14].i = 0;
                bc[15].i = TH;
                bc[16].i = 0;
                bc[17].f = 1.0f;
                ncnn::VkMat bd;
                bd.w = (TW + 1) / 2;
                bd.h = TH;
                bd.c = 1;
                cmd3.record_pipeline(blend_tile_pipeline_.get(), bb, bc, bd);

                const int out_words = (TW * TH * out_ch + 3) / 4;
                ncnn::VkMat u8out;
                u8out.create(out_words, 4u, 1, blob);
                if (auto oom = detail::check_vkmat_allocated(u8out, "selftest u8 output")) {
                    LOG_WARNING("Engine", "SELFTEST aborted: {}", oom->message);
                    return;
                }
                detail::record_normalize_quantize_by_weight(cmd3, normalize_quantize_output_pipeline_.get(), acc, wgt,
                                                            u8out, TW * TH, ch, out_ch);

                ncnn::Mat acc_dl;
                cmd3.record_clone(acc, acc_dl, opt);
                ncnn::Mat u8_dl;
                u8_dl.create(out_words, static_cast<size_t>(4), 1);
                if (u8_dl.data == nullptr) {
                    LOG_WARNING("Engine", "SELFTEST aborted: host download scratch allocation failed");
                    return;
                }
                cmd3.record_clone(u8out, u8_dl, opt);
                const int rc3 = detail::submit_and_wait_locked(cmd3, device_submit_mutex);

                int badb = -3, badq = -3;
                if (rc3 == 0 && acc_dl.data != nullptr && u8_dl.data != nullptr) {
                    badb = 0;
                    badq = 0;
                    const auto* gota = static_cast<const float*>(acc_dl.data);
                    const auto* got8 = static_cast<const uint8_t*>(u8_dl.data);
                    for (int off = 0; off < TW * TH && (badb < 6 || badq < 6); ++off) {
                        for (int c = 0; c < ch && (badb < 6 || badq < 6); ++c) {
                            const int di = off * ch + c;
                            const float want =
                                tile_vals[static_cast<size_t>(c) * static_cast<size_t>(cs) + static_cast<size_t>(off)];
                            if (std::fabs(gota[di] - want) > 1.0f / 512.0f) {
                                LOG_INFO("Engine",
                                         "SELFTEST blend({}x{} ch={}) mismatch px={} c={} got={:.5f} want={:.5f}", TW,
                                         TH, ch, off, c, gota[di], want);
                                ++badb;
                            }
                            const uint8_t wantb =
                                static_cast<uint8_t>(std::lround(std::clamp(want * 255.0f, 0.0f, 255.0f)));
                            const int qi = off * out_ch + c;
                            if (got8[qi] != wantb && badq < 6) {
                                LOG_INFO("Engine", "SELFTEST quant({}x{} ch={}->{}) mismatch e={} got={} want={}", TW,
                                         TH, ch, out_ch, qi, got8[qi], wantb);
                                ++badq;
                            }
                        }
                        if (out_ch > ch && badq < 6) {
                            const int qi = off * out_ch + ch;
                            if (got8[qi] != 0u) {
                                LOG_INFO("Engine", "SELFTEST quant({}x{} ch={}->{}) pad mismatch e={} got={} want=0",
                                         TW, TH, ch, out_ch, qi, got8[qi]);
                                ++badq;
                            }
                        }
                    }
                }
                LOG_INFO("Engine", "SELFTEST blend({}x{} ch={}) => {} quant(ch={}->{}) => {}", TW, TH, ch,
                         badb == 0 ? "PASS" : "FAIL", ch, out_ch, badq == 0 ? "PASS" : "FAIL");
            }
        }
    }

    bool NCNNEngineImpl::init_gpu_layout_pipelines() {
        if (vkdev_ == nullptr) {
            return false;
        }

        preproc_hwc_to_chw_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::HwcToChw, detail::kHwcToChwComp, 256, 1, 1);
        if (preproc_hwc_to_chw_ == nullptr) {
            return false;
        }

        postproc_chw_to_hwc_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::ChwToHwc, detail::kChwToHwcComp, 256, 1, 1);
        if (postproc_chw_to_hwc_ == nullptr) {
            preproc_hwc_to_chw_.reset();
            return false;
        }

        preproc_hwc_u8_to_chw_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::HwcU8ToChw, detail::kHwcU8ToChwComp, 256, 1, 1);
        postproc_chw_to_hwc_u8_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::ChwToHwcU8, detail::kChwToHwcU8Comp, 256, 1, 1);
        quantize_hwc_to_u8_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::HwcFloatToU8, detail::kHwcFloatToU8Comp, 256, 1, 1);

        if (preproc_hwc_u8_to_chw_ == nullptr || postproc_chw_to_hwc_u8_ == nullptr ||
            quantize_hwc_to_u8_ == nullptr) {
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

        preproc_hwc_crop_to_chw_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::HwcCropToChw, detail::kHwcCropToChwComp, 32, 8, 1);
        if (preproc_hwc_crop_to_chw_ == nullptr) {
            return false;
        }

        preproc_hwc_crop_u8_to_chw_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::HwcCropU8ToChw, detail::kHwcCropU8ToChwComp, 32, 8, 1);

        return true;
    }

    bool NCNNEngineImpl::init_gpu_tile_pipelines() {
        if (vkdev_ == nullptr) {
            return false;
        }

        clear_output_pipeline_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::Clear, detail::kClearComp, 256, 1, 1);
        if (clear_output_pipeline_ == nullptr) {
            return false;
        }

        blend_tile_pipeline_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::BlendTile, detail::kBlendTileComp, 32, 8, 1);
        if (blend_tile_pipeline_ == nullptr) {
            clear_output_pipeline_.reset();
            return false;
        }

        accumulate_tta_tile_pipeline_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::AccumulateTtaTile, detail::kAccumulateTtaTileComp, 32, 8, 1);
        if (accumulate_tta_tile_pipeline_ == nullptr) {
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        normalize_output_pipeline_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::NormalizeByWeight, detail::kNormalizeByWeightComp,
            256, 1, 1);
        if (normalize_output_pipeline_ == nullptr) {
            accumulate_tta_tile_pipeline_.reset();
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        normalize_to_dst_output_pipeline_ =
            detail::acquire_custom_pipeline(vkdev_, net_->opt, detail::CustomShader::NormalizeByWeightToDst,
                                            detail::kNormalizeByWeightToDstComp, 256, 1, 1);
        if (normalize_to_dst_output_pipeline_ == nullptr) {
            normalize_output_pipeline_.reset();
            accumulate_tta_tile_pipeline_.reset();
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        normalize_quantize_output_pipeline_ = detail::acquire_custom_pipeline(
            vkdev_, net_->opt, detail::CustomShader::NormalizeQuantizeByWeight,
            detail::kNormalizeQuantizeByWeightComp, 256, 1, 1);
        if (normalize_quantize_output_pipeline_ == nullptr) {
            normalize_to_dst_output_pipeline_.reset();
            normalize_output_pipeline_.reset();
            accumulate_tta_tile_pipeline_.reset();
            blend_tile_pipeline_.reset();
            clear_output_pipeline_.reset();
            return false;
        }

        return true;
    }

} // namespace upix
