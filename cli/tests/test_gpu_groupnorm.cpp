// Vulkan GroupNormLayer unit tests.
//
// Verifies CPU vs GPU numerical parity and architectural invariants for
// upix::detail::GroupNormLayer:
//   - pack1 (including odd w / odd plane fp16-storage word-boundary cases),
//   - pack4 (channels_g % 4 == 0),
//   - aligned pack8 (channels_g % 8 == 0, processed in place without unpack),
//   - unaligned pack8 (channels_g % 8 != 0, falls back via convert_packing),
//   - affine = 0 and affine = 1,
//   - 1D, 2D, and 3D blobs (including h == 1, 1 < h <= 32, and h > 32 chunking),
//   - multi-tile VkCompute command buffer isolation (no stats aliasing),
//   - shared pipeline cache reuse across layers and clean teardown on destroy_pipeline.
//
// Built as `test_gpu_groupnorm`.

#include "core/gpu_precision.hpp"
#include "core/groupnorm_layer.hpp"
#include "core/spirv_pack.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <print>
#include <vector>

#if NCNN_VULKAN
#include <command.h>
#include <gpu.h>
#include <modelbin.h>
#include <option.h>
#include <paramdict.h>
#endif

namespace {

int check_fail(const char* what, const char* file, int line) {
    std::println(stderr, "FAIL: {}:{}: {}", file, line, what);
    return 1;
}

#define CHECK(cond)                                       \
    do {                                                  \
        if (!(cond)) {                                    \
            return check_fail(#cond, __FILE__, __LINE__); \
        }                                                 \
    } while (0)

int skip(const char* reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

#if NCNN_VULKAN

float deterministic_val(size_t idx, int seed) {
    // Bounded smooth values well within fp16 range to avoid overflow while
    // exercising positive/negative variance and distinct group statistics.
    const uint32_t x = static_cast<uint32_t>(idx * 2654435761u + static_cast<uint32_t>(seed) * 97u);
    const float u = static_cast<float>(x & 0xFFFFu) / 65535.0f;  // [0, 1]
    return (u - 0.5f) * 4.0f + 0.15f * static_cast<float>((seed % 5) - 2);
}

ncnn::Mat make_tensor(int dims, int w, int h, int c, int seed) {
    ncnn::Mat m;
    if (dims == 1) {
        m.create(c, static_cast<size_t>(4));
        float* ptr = static_cast<float*>(m.data);
        for (int i = 0; i < c; ++i) {
            ptr[i] = deterministic_val(static_cast<size_t>(i), seed);
        }
    } else if (dims == 2) {
        m.create(w, c, static_cast<size_t>(4));
        for (int q = 0; q < c; ++q) {
            float* row = m.row(q);
            for (int x = 0; x < w; ++x) {
                row[x] = deterministic_val(static_cast<size_t>(q * w + x), seed);
            }
        }
    } else {
        m.create(w, h, c, static_cast<size_t>(4));
        for (int q = 0; q < c; ++q) {
            float* ch = m.channel(q);
            for (int i = 0; i < w * h; ++i) {
                ch[i] = deterministic_val(static_cast<size_t>(q * w * h + i), seed);
            }
        }
    }
    return m;
}

void make_weights(int channels, int seed, ncnn::Mat& gamma, ncnn::Mat& beta) {
    gamma.create(channels, static_cast<size_t>(4));
    beta.create(channels, static_cast<size_t>(4));
    float* g = static_cast<float*>(gamma.data);
    float* b = static_cast<float*>(beta.data);
    for (int i = 0; i < channels; ++i) {
        g[i] = 0.5f + 0.1f * static_cast<float>((i + seed) % 11);
        b[i] = -0.5f + 0.08f * static_cast<float>((i * 3 + seed) % 13);
    }
}

int init_layer(upix::detail::GroupNormLayer& layer, ncnn::VulkanDevice* vkdev,
               const ncnn::Option& opt, int group, int channels, float eps, int affine,
               int weight_seed) {
    layer.vkdev = vkdev;

    ncnn::ParamDict pd;
    pd.set(0, group);
    pd.set(1, channels);
    pd.set(2, eps);
    pd.set(3, affine);
    if (layer.load_param(pd) != 0) return -1;

    if (affine != 0) {
        ncnn::Mat gamma, beta;
        make_weights(channels, weight_seed, gamma, beta);
        ncnn::Mat weights[2] = {gamma, beta};
        ncnn::ModelBinFromMatArray mb(weights);
        if (layer.load_model(mb) != 0) return -2;
    }

    if (layer.create_pipeline(opt) != 0) return -3;

    ncnn::VkTransfer transfer(vkdev);
    if (layer.upload_model(transfer, opt) != 0) return -4;
    if (transfer.submit_and_wait() != 0) return -5;
    return 0;
}

float max_abs_diff(const ncnn::Mat& a, const ncnn::Mat& b) {
    if (a.dims != b.dims || a.w != b.w || a.h != b.h || a.c != b.c) {
        return 1e9f;
    }
    float max_err = 0.0f;
    if (a.dims == 1) {
        const float* pa = static_cast<const float*>(a.data);
        const float* pb = static_cast<const float*>(b.data);
        for (int i = 0; i < a.w; ++i) {
            max_err = std::max(max_err, std::fabs(pa[i] - pb[i]));
        }
    } else if (a.dims == 2) {
        for (int y = 0; y < a.h; ++y) {
            const float* pa = a.row(y);
            const float* pb = b.row(y);
            for (int x = 0; x < a.w; ++x) {
                max_err = std::max(max_err, std::fabs(pa[x] - pb[x]));
            }
        }
    } else {
        for (int q = 0; q < a.c; ++q) {
            const float* pa = a.channel(q);
            const float* pb = b.channel(q);
            for (int i = 0; i < a.w * a.h; ++i) {
                max_err = std::max(max_err, std::fabs(pa[i] - pb[i]));
            }
        }
    }
    return max_err;
}

struct CaseSpec {
    const char* name;
    int dims;
    int w;
    int h;
    int channels;
    int group;
    int affine;
    int input_pack;        // 1, 4, or 8
    int expect_out_pack;   // expected elempack after forward_inplace
};

void upload_exact_pack(const ncnn::Mat& fp32_pack1, int elempack, ncnn::VkMat& dst,
                       ncnn::VkCompute& cmd, const ncnn::Option& opt) {
    ncnn::Mat packed;
    ncnn::convert_packing(fp32_pack1, packed, elempack, opt);
    ncnn::Mat staged = packed;
    if (opt.use_fp16_storage) {
        ncnn::cast_float32_to_float16(packed, staged, opt);
    }
    cmd.record_clone(staged, dst, opt);
}

ncnn::Mat unpack_downloaded(const ncnn::Mat& raw_out, const ncnn::Option& opt) {
    ncnn::Mat fp32_packed = raw_out;
    if (raw_out.elemsize == static_cast<size_t>(raw_out.elempack) * 2u) {
        ncnn::cast_float16_to_float32(raw_out, fp32_packed, opt);
    }
    ncnn::Mat fp32_pack1;
    ncnn::convert_packing(fp32_packed, fp32_pack1, 1, opt);
    return fp32_pack1;
}

int run_parity_case(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt, const CaseSpec& tc,
                    int seed, float tol) {
    ncnn::VkBlobAllocator blob_alloc(vkdev);
    ncnn::VkBlobAllocator ws_alloc(vkdev);
    ncnn::VkStagingAllocator staging_alloc(vkdev);

    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = &blob_alloc;
    opt.workspace_vkallocator = &ws_alloc;
    opt.staging_vkallocator = &staging_alloc;
    opt.use_packing_layout = true;

    float err = 1e9f;
    {
        upix::detail::GroupNormLayer layer;
        const float eps = 1e-3f;
        if (init_layer(layer, vkdev, opt, tc.group, tc.channels, eps, tc.affine, seed) != 0) {
            std::println(stderr, "FAIL: init_layer failed for case {}", tc.name);
            return 1;
        }

        ncnn::Mat cpu_blob = make_tensor(tc.dims, tc.w, tc.h, tc.channels, seed);
        ncnn::Mat gpu_in_host = cpu_blob.clone();

        // CPU reference.
        if (layer.forward_inplace(cpu_blob, opt) != 0) {
            std::println(stderr, "FAIL: CPU forward_inplace failed for {}", tc.name);
            layer.destroy_pipeline(opt);
            return 1;
        }

        // GPU forward: upload with exact elempack and storage type.
        ncnn::VkCompute cmd(vkdev);
        ncnn::VkMat gpu_blob;
        upload_exact_pack(gpu_in_host, tc.input_pack, gpu_blob, cmd, opt);
        if (gpu_blob.elempack != tc.input_pack) {
            std::println(stderr, "FAIL: {} gpu_blob elempack {}, expected {}", tc.name,
                         gpu_blob.elempack, tc.input_pack);
            layer.destroy_pipeline(opt);
            return 1;
        }

        const int rc = layer.forward_inplace(gpu_blob, cmd, opt);
        if (rc != 0) {
            std::println(stderr, "FAIL: GPU forward_inplace returned {} for {}", rc, tc.name);
            layer.destroy_pipeline(opt);
            return 1;
        }
        if (gpu_blob.elempack != tc.expect_out_pack) {
            std::println(stderr, "FAIL: {} output elempack {}, expected {}", tc.name,
                         gpu_blob.elempack, tc.expect_out_pack);
            layer.destroy_pipeline(opt);
            return 1;
        }

        ncnn::Mat raw_out;
        cmd.record_clone(gpu_blob, raw_out, opt);
        if (cmd.submit_and_wait() != 0) {
            std::println(stderr, "FAIL: submit_and_wait failed for {}", tc.name);
            layer.destroy_pipeline(opt);
            return 1;
        }

        ncnn::Mat gpu_out = unpack_downloaded(raw_out, opt);
        err = max_abs_diff(cpu_blob, gpu_out);
        layer.destroy_pipeline(opt);
    }

    blob_alloc.clear();
    ws_alloc.clear();
    staging_alloc.clear();

    if (!(err <= tol)) {
        std::println(stderr, "FAIL: {} max_abs_diff={} > tol={}", tc.name, err, tol);
        return 1;
    }
    return 0;
}

int test_multi_tile_command_buffer(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt,
                                   float tol) {
    ncnn::VkBlobAllocator blob_alloc(vkdev);
    ncnn::VkBlobAllocator ws_alloc(vkdev);
    ncnn::VkStagingAllocator staging_alloc(vkdev);

    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = &blob_alloc;
    opt.workspace_vkallocator = &ws_alloc;
    opt.staging_vkallocator = &staging_alloc;
    opt.use_packing_layout = true;

    const int group = 4;
    const int channels = 32;  // channels_g = 8 -> native pack8
    const float eps = 1e-3f;

    {
        upix::detail::GroupNormLayer layer;
        CHECK(init_layer(layer, vkdev, opt, group, channels, eps, 1, 77) == 0);

        // Record 3 tiles with distinct shapes & values into ONE VkCompute command buffer
        // to verify per-call stats allocation prevents cross-tile aliasing.
        const int tile_w[3] = {17, 32, 24};
        const int tile_h[3] = {40, 12, 48};
        const int tile_pack[3] = {8, 4, 8};

        ncnn::Mat cpu_ref[3];
        ncnn::Mat raw_out[3];

        ncnn::VkCompute cmd(vkdev);
        for (int t = 0; t < 3; ++t) {
            cpu_ref[t] = make_tensor(3, tile_w[t], tile_h[t], channels, 200 + t * 19);
            ncnn::Mat host_in = cpu_ref[t].clone();
            CHECK(layer.forward_inplace(cpu_ref[t], opt) == 0);

            ncnn::VkMat gpu_blob;
            upload_exact_pack(host_in, tile_pack[t], gpu_blob, cmd, opt);
            CHECK(gpu_blob.elempack == tile_pack[t]);
            CHECK(layer.forward_inplace(gpu_blob, cmd, opt) == 0);
            CHECK(gpu_blob.elempack == tile_pack[t]);
            cmd.record_clone(gpu_blob, raw_out[t], opt);
        }
        CHECK(cmd.submit_and_wait() == 0);

        for (int t = 0; t < 3; ++t) {
            ncnn::Mat gpu_out = unpack_downloaded(raw_out[t], opt);
            const float err = max_abs_diff(cpu_ref[t], gpu_out);
            if (!(err <= tol)) {
                std::println(stderr, "FAIL: multi_tile[{}] max_abs_diff={} > tol={}", t, err, tol);
                layer.destroy_pipeline(opt);
                return 1;
            }
        }

        layer.destroy_pipeline(opt);
    }

    blob_alloc.clear();
    ws_alloc.clear();
    staging_alloc.clear();
    return 0;
}

int test_shared_pipeline_cache(ncnn::VulkanDevice* vkdev, const ncnn::Option& base_opt_a,
                               const ncnn::Option* base_opt_b) {
    ncnn::VkBlobAllocator blob_alloc(vkdev);
    ncnn::VkStagingAllocator staging_alloc(vkdev);

    ncnn::Option opt_a = base_opt_a;
    opt_a.blob_vkallocator = &blob_alloc;
    opt_a.staging_vkallocator = &staging_alloc;

    ncnn::Option opt_b_val;
    const ncnn::Option* opt_b = nullptr;
    if (base_opt_b != nullptr) {
        opt_b_val = *base_opt_b;
        opt_b_val.blob_vkallocator = &blob_alloc;
        opt_b_val.staging_vkallocator = &staging_alloc;
        opt_b = &opt_b_val;
    }

    std::weak_ptr<ncnn::Pipeline> wp1;
    std::weak_ptr<ncnn::Pipeline> wp4;
    std::weak_ptr<ncnn::Pipeline> wp8;

    {
        upix::detail::GroupNormLayer layer1;
        upix::detail::GroupNormLayer layer2;

        CHECK(init_layer(layer1, vkdev, opt_a, 4, 32, 1e-3f, 1, 1) == 0);
        CHECK(init_layer(layer2, vkdev, opt_a, 2, 16, 1e-3f, 0, 2) == 0);

        auto p1_a = layer1.pipeline_handle_for_pack(1).lock();
        auto p4_a = layer1.pipeline_handle_for_pack(4).lock();
        auto p8_a = layer1.pipeline_handle_for_pack(8).lock();
        auto p1_b = layer2.pipeline_handle_for_pack(1).lock();
        auto p4_b = layer2.pipeline_handle_for_pack(4).lock();
        auto p8_b = layer2.pipeline_handle_for_pack(8).lock();

        CHECK(p1_a != nullptr && p1_a == p1_b);
        CHECK(p4_a != nullptr && p4_a == p4_b);
        CHECK(p8_a != nullptr && p8_a == p8_b);

        wp1 = p1_a;
        wp4 = p4_a;
        wp8 = p8_a;

        // Different option_key must get a distinct pipeline.
        if (opt_b != nullptr && upix::option_key(*opt_b) != upix::option_key(opt_a)) {
            upix::detail::GroupNormLayer layer_other;
            CHECK(init_layer(layer_other, vkdev, *opt_b, 4, 32, 1e-3f, 0, 3) == 0);
            auto p1_other = layer_other.pipeline_handle_for_pack(1).lock();
            auto p8_other = layer_other.pipeline_handle_for_pack(8).lock();
            CHECK(p1_other != nullptr && p1_other != p1_a);
            CHECK(p8_other != nullptr && p8_other != p8_a);
            layer_other.destroy_pipeline(*opt_b);
        }

        // Release local strong refs before testing destroy_pipeline lifetime.
        p1_a.reset();
        p4_a.reset();
        p8_a.reset();
        p1_b.reset();
        p4_b.reset();
        p8_b.reset();

        // Destroying layer1 keeps the shared pipelines alive for layer2.
        layer1.destroy_pipeline(opt_a);
        CHECK(!wp1.expired());
        CHECK(!wp4.expired());
        CHECK(!wp8.expired());

        // Destroying layer2 (the last layer) must release all cached pipelines immediately.
        layer2.destroy_pipeline(opt_a);
        CHECK(wp1.expired());
        CHECK(wp4.expired());
        CHECK(wp8.expired());
    }

    // Subsequent layer creation re-populates the cache cleanly.
    {
        upix::detail::GroupNormLayer layer3;
        CHECK(init_layer(layer3, vkdev, opt_a, 4, 32, 1e-3f, 0, 4) == 0);
        CHECK(!layer3.pipeline_handle_for_pack(1).expired());
        CHECK(!layer3.pipeline_handle_for_pack(4).expired());
        CHECK(!layer3.pipeline_handle_for_pack(8).expired());
        layer3.destroy_pipeline(opt_a);
    }

    blob_alloc.clear();
    staging_alloc.clear();
    return 0;
}

#endif  // NCNN_VULKAN

}  // namespace

int main() {
#if !NCNN_VULKAN
    return skip("built without NCNN_VULKAN");
#else
    if (const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        force_cpu != nullptr && force_cpu[0] != '\0' &&
        !(force_cpu[0] == '0' && force_cpu[1] == '\0')) {
        return skip("UPIX_FORCE_CPU set; skipping Vulkan GroupNorm tests");
    }

    upix::spirv_pack::register_ncnn_lookup();
    if (ncnn::create_gpu_instance() != 0) {
        return skip("ncnn::create_gpu_instance failed");
    }
    if (ncnn::get_gpu_count() == 0) {
        ncnn::destroy_gpu_instance();
        return skip("no Vulkan device present");
    }
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(0);
    if (vkdev == nullptr) {
        ncnn::destroy_gpu_instance();
        return skip("Vulkan device unavailable");
    }

    const upix::GpuFeatureCaps caps = upix::gpu_feature_caps(vkdev->info);
    std::vector<ncnn::Option> test_opts;
    std::vector<float> test_tols;

    if (upix::profile_supported(caps, upix::GpuPrecisionProfile::Integrated)) {
        ncnn::Option opt;
        opt.use_vulkan_compute = true;
        upix::apply_profile(opt, upix::GpuPrecisionProfile::Integrated);
        test_opts.push_back(opt);
        test_tols.push_back(1.5e-2f);
    }
    if (upix::profile_supported(caps, upix::GpuPrecisionProfile::Discrete)) {
        ncnn::Option opt;
        opt.use_vulkan_compute = true;
        upix::apply_profile(opt, upix::GpuPrecisionProfile::Discrete);
        test_opts.push_back(opt);
        test_tols.push_back(1.5e-2f);
    }
    // Also exercise the fp32 storage shader branch (present in spirv_pack.bin as pack_fp32).
    test_opts.push_back(upix::packing_option(false, false));
    test_tols.push_back(1e-3f);

    const CaseSpec cases[] = {
        // pack1: 3D (h <= 32, h > 32, odd w), affine=0/1
        {"pack1_3d_h1_aff1", 3, 19, 1, 6, 2, 1, 1, 1},
        {"pack1_3d_h17_oddw_aff1", 3, 17, 17, 6, 3, 1, 1, 1},
        {"pack1_3d_h65_chunked_aff0", 3, 23, 65, 6, 2, 0, 1, 1},
        {"pack1_3d_h48_chunked_aff1", 3, 31, 48, 8, 4, 1, 1, 1},
        // pack1: 1D & 2D
        {"pack1_1d_aff1", 1, 1, 1, 8, 2, 1, 1, 1},
        {"pack1_2d_evenw_aff0", 2, 16, 1, 6, 2, 0, 1, 1},
        {"pack1_2d_oddw_aff1", 2, 13, 1, 8, 2, 1, 1, 1},
        // pack4: 1D, 2D, 3D (h <= 32 and h > 32), affine=0/1
        {"pack4_1d_aff1", 1, 1, 1, 16, 4, 1, 4, 4},
        {"pack4_2d_aff0", 2, 25, 1, 16, 4, 0, 4, 4},
        {"pack4_3d_h12_aff1", 3, 21, 12, 16, 4, 1, 4, 4},
        {"pack4_3d_h64_chunked_aff1", 3, 33, 64, 32, 4, 1, 4, 4},
        {"pack4_3d_h45_chunked_aff0", 3, 19, 45, 24, 3, 0, 4, 4},
        // aligned pack8 (channels_g % 8 == 0): stays elempack == 8 (zero convert_packing)
        {"pack8_aligned_1d_aff1", 1, 1, 1, 16, 2, 1, 8, 8},
        {"pack8_aligned_2d_aff0", 2, 19, 1, 24, 3, 0, 8, 8},
        {"pack8_aligned_3d_h8_aff1", 3, 15, 8, 32, 4, 1, 8, 8},
        {"pack8_aligned_3d_h64_chunked_aff1", 3, 29, 64, 64, 4, 1, 8, 8},
        {"pack8_aligned_3d_h50_chunked_aff0", 3, 27, 50, 32, 2, 0, 8, 8},
        // unaligned pack8 (channels_g % 8 != 0): falls back via convert_packing
        {"pack8_unaligned_to_pack4_aff1", 3, 16, 40, 16, 4, 1, 8, 4},
        {"pack8_unaligned_to_pack1_aff1", 3, 16, 40, 16, 8, 1, 8, 1},
        {"pack8_unaligned_to_pack4_aff0", 3, 13, 12, 24, 6, 0, 8, 4},
    };

    int seed = 10;
    for (size_t oi = 0; oi < test_opts.size(); ++oi) {
        const ncnn::Option& opt = test_opts[oi];
        const float tol = test_tols[oi];
        for (const auto& tc : cases) {
            if (run_parity_case(vkdev, opt, tc, seed++, tol) != 0) {
                ncnn::destroy_gpu_instance();
                return 1;
            }
        }
        if (test_multi_tile_command_buffer(vkdev, opt, tol) != 0) {
            ncnn::destroy_gpu_instance();
            return 1;
        }
    }

    const ncnn::Option* second_opt = test_opts.size() > 1 ? &test_opts[1] : nullptr;
    if (test_shared_pipeline_cache(vkdev, test_opts[0], second_opt) != 0) {
        ncnn::destroy_gpu_instance();
        return 1;
    }

    ncnn::destroy_gpu_instance();
    std::println("test_gpu_groupnorm: PASS ({} profile(s), {} cases)", test_opts.size(),
                 sizeof(cases) / sizeof(cases[0]));
    return 0;
#endif
}
