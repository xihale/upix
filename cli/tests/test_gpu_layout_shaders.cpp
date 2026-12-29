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
    CHECK(hwc_to_chw != nullptr);
    CHECK(chw_to_hwc != nullptr);
    CHECK(hwc_u8_to_chw != nullptr);
    CHECK(chw_to_hwc_u8 != nullptr);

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
    }

    hwc_to_chw.reset();
    chw_to_hwc.reset();
    hwc_u8_to_chw.reset();
    chw_to_hwc_u8.reset();
    vkdev->reclaim_blob_allocator(blob);
    vkdev->reclaim_staging_allocator(staging);
    ncnn::destroy_gpu_instance();

    std::println("test_gpu_layout_shaders: all OK");
    return 0;
#endif
}
