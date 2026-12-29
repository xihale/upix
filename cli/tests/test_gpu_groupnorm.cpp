// GPU GroupNormLayer unit tests:
//   - CPU vs GPU parity for pack1, pack4, aligned pack8, and unaligned pack8
//   - affine=0 and affine=1
//   - 1D, 2D, and 3D blobs (including odd widths and h <= 32 / h > 32)
//   - multi-tile VkCompute command buffer isolation (no cross-tile stats aliasing)
//   - shared ncnn::Pipeline reuse across layers and clean teardown on destroy_pipeline
//
// Built as `test_gpu_groupnorm`.
#include "core/gpu_precision.hpp"
#include "core/groupnorm_layer.hpp"
#include "core/spirv_pack.hpp"

#include <allocator.h>
#include <command.h>
#include <gpu.h>
#include <mat.h>
#include <modelbin.h>
#include <option.h>
#include <paramdict.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

int check_fail(const char* what, const char* file, int line) {
    std::fprintf(stderr, "FAIL: %s:%d: %s\n", file, line, what);
    return 1;
}

#define CHECK(cond)                                       \
    do {                                                  \
        if (!(cond)) {                                    \
            return check_fail(#cond, __FILE__, __LINE__); \
        }                                                 \
    } while (0)

int skip(const char* reason) {
    std::printf("SKIP: %s\n", reason);
    return 0;
}

bool spirv_has_capability(std::span<const uint32_t> spv, uint32_t capability) {
    // SPIR-V header is 5 words: magic, version, generator, bound, schema.
    if (spv.size() < 5 || spv[0] != 0x07230203u) return false;
    size_t i = 5;
    while (i < spv.size()) {
        const uint32_t word0 = spv[i];
        const uint32_t word_count = word0 >> 16;
        const uint32_t opcode = word0 & 0xFFFFu;
        if (word_count == 0 || i + word_count > spv.size()) return false;
        // OpCapability (opcode 17) takes 1 operand: Capability literal.
        if (opcode == 17u && word_count >= 2u && spv[i + 1] == capability) {
            return true;
        }
        i += word_count;
    }
    return false;
}

int verify_spirv_pack_variants() {
    constexpr uint32_t kCapGroupNonUniform = 61u;
    constexpr uint32_t kCapGroupNonUniformArithmetic = 63u;

    auto make_key = [](upix::GpuPrecisionProfile profile, bool subgroup, bool local_mem) {
        ncnn::Option opt;
        opt.use_vulkan_compute = true;
        upix::apply_profile(opt, profile, subgroup, local_mem);
        return upix::option_key(opt);
    };

    const uint32_t key_igpu = make_key(upix::GpuPrecisionProfile::Integrated, false, false);
    const uint32_t key_igpu_sg = make_key(upix::GpuPrecisionProfile::Integrated, true, false);
    const uint32_t key_dgpu = make_key(upix::GpuPrecisionProfile::Discrete, false, true);
    const uint32_t key_dgpu_sg = make_key(upix::GpuPrecisionProfile::Discrete, true, true);
    const uint32_t key_dgpu_no_lm = make_key(upix::GpuPrecisionProfile::Discrete, false, false);
    const uint32_t key_dgpu_no_lm_sg = make_key(upix::GpuPrecisionProfile::Discrete, true, false);
    const uint32_t key_tc = make_key(upix::GpuPrecisionProfile::DiscreteTensorCore, true, true);
    const uint32_t key_tc_no_lm = make_key(upix::GpuPrecisionProfile::DiscreteTensorCore, true, false);

    CHECK(key_igpu_sg != key_igpu);
    CHECK(key_dgpu_sg != key_dgpu);
    CHECK(key_dgpu_no_lm_sg != key_dgpu_no_lm);
    CHECK(key_tc != key_dgpu_sg);
    CHECK(key_tc_no_lm != key_tc);

    const uint32_t subgroup_off_keys[] = {key_igpu, key_dgpu, key_dgpu_no_lm};
    const uint32_t subgroup_on_keys[] = {key_igpu_sg, key_dgpu_sg, key_dgpu_no_lm_sg, key_tc, key_tc_no_lm};

    for (auto shader : {upix::detail::CustomShader::GroupNorm,
                        upix::detail::CustomShader::GroupNormPack4,
                        upix::detail::CustomShader::GroupNormPack8}) {
        const uint32_t id = static_cast<uint32_t>(shader);

        for (uint32_t key : subgroup_off_keys) {
            auto spv = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key);
            CHECK(!spv.empty());
            CHECK(!spirv_has_capability(spv, kCapGroupNonUniform));
            CHECK(!spirv_has_capability(spv, kCapGroupNonUniformArithmetic));
        }

        for (uint32_t key : subgroup_on_keys) {
            auto spv = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key);
            CHECK(!spv.empty());
            CHECK(spirv_has_capability(spv, kCapGroupNonUniformArithmetic));
        }

        // Subgroup-on variants must differ from their subgroup-off counterparts.
        auto spv_igpu = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key_igpu);
        auto spv_igpu_sg = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key_igpu_sg);
        CHECK(spv_igpu_sg.size() != spv_igpu.size() ||
              !std::equal(spv_igpu_sg.begin(), spv_igpu_sg.end(), spv_igpu.begin()));

        auto spv_dgpu = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key_dgpu);
        auto spv_dgpu_sg = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key_dgpu_sg);
        CHECK(spv_dgpu_sg.size() != spv_dgpu.size() ||
              !std::equal(spv_dgpu_sg.begin(), spv_dgpu_sg.end(), spv_dgpu.begin()));

        auto spv_tc = upix::spirv_pack::find(upix::spirv_pack::kKindCustom, id, key_tc);
        CHECK(spv_tc.size() != spv_dgpu.size() ||
              !std::equal(spv_tc.begin(), spv_tc.end(), spv_dgpu.begin()));
    }
    return 0;
}

// Deterministic pseudo-random values in [-2.0, 2.0] with per-channel offsets so
// mean and variance vary noticeably across groups and tiles.
ncnn::Mat make_input_blob(int dims, int w, int h, int c, uint32_t seed) {
    ncnn::Mat m;
    if (dims == 1) {
        m.create(c, static_cast<size_t>(4));
    } else if (dims == 2) {
        m.create(w, c, static_cast<size_t>(4));
    } else {
        m.create(w, h, c, static_cast<size_t>(4));
    }
    uint32_t s = seed;
    auto next_f = [&]() -> float {
        s = s * 1664525u + 1013904223u;
        const float u = static_cast<float>((s >> 8) & 0xFFFFu) / 65535.0f;
        return (u * 4.0f) - 2.0f;
    };
    if (dims == 1) {
        float* ptr = m;
        for (int q = 0; q < c; ++q) {
            ptr[q] = next_f() + 0.15f * static_cast<float>(q % 5);
        }
    } else if (dims == 2) {
        for (int q = 0; q < c; ++q) {
            float* ptr = m.row(q);
            const float bias = 0.1f * static_cast<float>(q % 7);
            for (int x = 0; x < w; ++x) {
                ptr[x] = next_f() + bias;
            }
        }
    } else {
        for (int q = 0; q < c; ++q) {
            float* ptr = m.channel(q);
            const float bias = 0.1f * static_cast<float>(q % 7);
            for (int i = 0; i < w * h; ++i) {
                ptr[i] = next_f() + bias;
            }
        }
    }
    return m;
}

void make_weights(int channels, uint32_t seed, ncnn::Mat& gamma, ncnn::Mat& beta) {
    gamma.create(channels, static_cast<size_t>(4));
    beta.create(channels, static_cast<size_t>(4));
    uint32_t s = seed;
    auto next_u = [&]() -> float {
        s = s * 1664525u + 1013904223u;
        return static_cast<float>((s >> 8) & 0xFFFFu) / 65535.0f;
    };
    float* gptr = gamma;
    float* bptr = beta;
    for (int i = 0; i < channels; ++i) {
        gptr[i] = 0.5f + 1.5f * next_u();
        bptr[i] = next_u() - 0.5f;
    }
}

float max_abs_diff(const ncnn::Mat& a, const ncnn::Mat& b) {
    if (a.dims != b.dims || a.w != b.w || a.h != b.h || a.c != b.c) {
        return 1e9f;
    }
    float max_diff = 0.0f;
    if (a.dims == 1) {
        const float* pa = a;
        const float* pb = b;
        for (int i = 0; i < a.w; ++i) {
            max_diff = std::max(max_diff, std::fabs(pa[i] - pb[i]));
        }
    } else if (a.dims == 2) {
        for (int y = 0; y < a.h; ++y) {
            const float* pa = a.row(y);
            const float* pb = b.row(y);
            for (int x = 0; x < a.w; ++x) {
                max_diff = std::max(max_diff, std::fabs(pa[x] - pb[x]));
            }
        }
    } else {
        for (int q = 0; q < a.c; ++q) {
            const float* pa = a.channel(q);
            const float* pb = b.channel(q);
            for (int i = 0; i < a.w * a.h; ++i) {
                max_diff = std::max(max_diff, std::fabs(pa[i] - pb[i]));
            }
        }
    }
    return max_diff;
}

bool setup_layer(upix::detail::GroupNormLayer& layer, ncnn::VulkanDevice* dev,
                 const ncnn::Option& opt, int group, int channels, float eps, int affine,
                 uint32_t weight_seed) {
    layer.vkdev = dev;
    ncnn::ParamDict pd;
    pd.set(0, group);
    pd.set(1, channels);
    pd.set(2, eps);
    pd.set(3, affine);
    if (layer.load_param(pd) != 0) return false;

    ncnn::Mat gamma;
    ncnn::Mat beta;
    if (affine) {
        make_weights(channels, weight_seed, gamma, beta);
        ncnn::Mat weights[2] = {gamma, beta};
        ncnn::ModelBinFromMatArray mb(weights);
        if (layer.load_model(mb) != 0) return false;
    }

    if (layer.create_pipeline(opt) != 0) return false;
    ncnn::VkTransfer transfer(dev);
    if (layer.upload_model(transfer, opt) != 0) return false;
    transfer.submit_and_wait();
    return true;
}

struct CaseSpec {
    const char* name;
    int dims;
    int w;
    int h;
    int channels;
    int group;
    int target_pack;
    int expected_out_pack;
    int affine;
    uint32_t seed;
    uint64_t expected_dispatches_fp16; // 0 = only check > 0 (e.g. unpack fallback)
    uint64_t expected_dispatches_fp32; // 0 = only check > 0
    uint32_t min_expected_blocks;      // 0 = don't assert n_blocks lower bound
};

int run_parity_suite(ncnn::VulkanDevice* dev, const ncnn::Option& base_opt, const char* profile_tag,
                     float tol) {
    ncnn::VkBlobAllocator blob_alloc(dev);
    ncnn::VkBlobAllocator workspace_alloc(dev);
    ncnn::VkStagingAllocator staging_alloc(dev);

    ncnn::Option opt = base_opt;
    opt.blob_vkallocator = &blob_alloc;
    opt.workspace_vkallocator = &workspace_alloc;
    opt.staging_vkallocator = &staging_alloc;
    opt.use_packing_layout = true;

    const CaseSpec cases[] = {
        // pack1: odd spatial dims, h > 32, affine=0/1
        {"pack1_3d_odd_affine1", 3, 37, 41, 6, 2, 1, 1, 1, 101, 2, 2, 2},
        {"pack1_3d_odd_affine0", 3, 37, 41, 6, 2, 1, 1, 0, 102, 2, 2, 2},
        // pack1: 1D and 2D blobs with odd cstep and odd channels_g (group > 1):
        // FP16 keeps 2 dispatches for cross-group shared word; FP32 fuses to 1 dispatch.
        {"pack1_1d_odd_cg", 1, 1, 1, 6, 2, 1, 1, 1, 103, 2, 1, 1},
        {"pack1_2d_odd_w", 2, 19, 1, 6, 2, 1, 1, 1, 104, 2, 1, 1},
        // pack1: odd cstep with even channels_g or group=1 -> fuses to 1 dispatch even under FP16
        {"pack1_2d_odd_w_even_cg_fused", 2, 19, 1, 6, 3, 1, 1, 1, 105, 1, 1, 1},
        {"pack1_2d_odd_w_g1_fused", 2, 19, 1, 3, 1, 1, 1, 1, 106, 1, 1, 1},
        // pack1: small 3D fused single-block
        {"pack1_3d_small_fused", 3, 9, 5, 6, 2, 1, 1, 1, 107, 1, 1, 1},
        // pack1: group=1 with small h (partitions across channels_g * h > h)
        {"pack1_3d_g1_small_h", 3, 64, 4, 15, 1, 1, 1, 1, 108, 2, 2, 7},
        // pack1: n_blocks > 32 (72 blocks)
        {"pack1_3d_g1_over32_blocks", 3, 64, 64, 9, 1, 1, 1, 1, 109, 2, 2, 72},
        // pack4: h > 32 and small fused 3D/1D/2D
        {"pack4_3d_large_affine1", 3, 64, 64, 16, 4, 4, 4, 1, 201, 2, 2, 2},
        {"pack4_3d_small_affine0_fused", 3, 13, 7, 16, 4, 4, 4, 0, 202, 1, 1, 1},
        {"pack4_1d_affine1_fused", 1, 1, 1, 16, 4, 4, 4, 1, 203, 1, 1, 1},
        {"pack4_2d_affine1_fused", 2, 23, 1, 16, 4, 4, 4, 1, 204, 1, 1, 1},
        // pack4: group=1 with small h (partitions across channels_g * h > h)
        {"pack4_3d_g1_small_h", 3, 64, 4, 64, 1, 4, 4, 1, 205, 2, 2, 8},
        // pack4: n_blocks > 32 (64 and 128 blocks)
        {"pack4_3d_g1_64_blocks", 3, 64, 64, 32, 1, 4, 4, 1, 206, 2, 2, 64},
        {"pack4_3d_g1_128_blocks", 3, 128, 64, 32, 1, 4, 4, 1, 207, 2, 2, 128},
        // aligned pack8: (channels / group) % 8 == 0 -> stays pack8 in place (zero convert_packing)
        {"pack8_aligned_3d_affine1", 3, 64, 64, 32, 4, 8, 8, 1, 301, 2, 2, 2},
        {"pack8_aligned_3d_affine0", 3, 29, 35, 64, 4, 8, 8, 0, 302, 2, 2, 2},
        {"pack8_aligned_1d_affine1_fused", 1, 1, 1, 32, 4, 8, 8, 1, 303, 1, 1, 1},
        {"pack8_aligned_2d_affine1_fused", 2, 17, 1, 32, 4, 8, 8, 1, 304, 1, 1, 1},
        {"pack8_aligned_3d_small_fused", 3, 8, 8, 32, 4, 8, 8, 1, 305, 1, 1, 1},
        // aligned pack8: group=1 with small h and n_blocks > 32
        {"pack8_aligned_3d_g1_small_h", 3, 64, 4, 64, 1, 8, 8, 1, 306, 2, 2, 4},
        {"pack8_aligned_3d_g1_64_blocks", 3, 64, 64, 64, 1, 8, 8, 1, 307, 2, 2, 64},
        // unaligned pack8: (channels / group) % 8 != 0 -> fallback to pack4 or pack1
        {"pack8_unaligned_3d_affine1", 3, 32, 40, 16, 4, 8, 4, 1, 401, 0, 0, 0},
        {"pack8_unaligned_3d_affine0", 3, 15, 19, 16, 4, 8, 4, 0, 402, 0, 0, 0},
        {"pack8_unaligned_to_pack1_3d", 3, 21, 17, 16, 8, 8, 1, 1, 403, 0, 0, 0},
    };

    auto record_upload_packed = [&](const ncnn::Mat& host_pack1, int target_pack,
                                    ncnn::VkMat& gpu_blob, ncnn::VkCompute& cmd,
                                    ncnn::Mat& keep_alive) -> bool {
        ncnn::Mat packed;
        ncnn::convert_packing(host_pack1, packed, target_pack, opt);
        if (packed.elempack != target_pack) return false;
        if (target_pack == 8) {
            if (opt.use_fp16_storage) {
                ncnn::cast_float32_to_float16(packed, keep_alive, opt);
            } else {
                keep_alive = packed;
            }
            cmd.record_clone(keep_alive, gpu_blob, opt);
        } else {
            keep_alive = packed;
            cmd.record_upload(keep_alive, gpu_blob, opt);
        }
        return gpu_blob.elempack == target_pack;
    };

    auto record_download_packed = [&](const ncnn::VkMat& gpu_blob, ncnn::Mat& out_raw,
                                      ncnn::VkCompute& cmd) {
        if (gpu_blob.elempack == 8) {
            cmd.record_clone(gpu_blob, out_raw, opt);
        } else {
            cmd.record_download(gpu_blob, out_raw, opt);
        }
    };

    auto finish_unpack_to_pack1 = [&](const ncnn::Mat& out_raw, int out_pack,
                                      ncnn::Mat& host_out) {
        ncnn::Mat out_f32;
        if (out_pack == 8 && opt.use_fp16_storage) {
            ncnn::cast_float16_to_float32(out_raw, out_f32, opt);
        } else {
            out_f32 = out_raw;
        }
        ncnn::convert_packing(out_f32, host_out, 1, opt);
    };

    for (const auto& tc : cases) {
        upix::detail::GroupNormLayer layer;
        CHECK(setup_layer(layer, dev, opt, tc.group, tc.channels, 1e-5f, tc.affine,
                          tc.seed + 77u));

        const bool expect_pack8_pipe = ((tc.channels / tc.group) % 8 == 0);
        CHECK((layer.pipeline_pack8() != nullptr) == expect_pack8_pipe);
        CHECK(layer.stats_ring_size() == upix::detail::GroupNormLayer::kStatsRingSize);

        ncnn::Mat cpu_blob = make_input_blob(tc.dims, tc.w, tc.h, tc.channels, tc.seed);
        ncnn::Mat gpu_in_host = cpu_blob.clone();

        // CPU reference
        CHECK(layer.forward_inplace(cpu_blob, opt) == 0);

        // Pack host input to target_pack, upload, run GPU GroupNorm, download, unpack to pack1
        ncnn::VkCompute cmd(dev);
        ncnn::Mat upload_keep_alive;
        ncnn::VkMat gpu_blob;
        CHECK(record_upload_packed(gpu_in_host, tc.target_pack, gpu_blob, cmd, upload_keep_alive));
        const uint64_t dispatches_before = cmd.pending_dispatch_total();
        // For in-place paths (no unpack8to4 allocation), pass null workspace/blob
        // allocators to prove forward_inplace performs zero per-call stats allocations.
        ncnn::Option forward_opt = opt;
        if (tc.target_pack == tc.expected_out_pack) {
            forward_opt.workspace_vkallocator = nullptr;
            forward_opt.blob_vkallocator = nullptr;
        }
        CHECK(layer.forward_inplace(gpu_blob, cmd, forward_opt) == 0);
        const uint64_t workgroups_added = cmd.pending_dispatch_total() - dispatches_before;
        CHECK(gpu_blob.elempack == tc.expected_out_pack);
        const uint64_t expected_passes =
            opt.use_fp16_storage ? tc.expected_dispatches_fp16 : tc.expected_dispatches_fp32;
        if (expected_passes > 0u || tc.min_expected_blocks > 0u) {
            const uint32_t blob_w = (gpu_blob.dims == 1) ? 1u : static_cast<uint32_t>(gpu_blob.w);
            const uint32_t blob_h = (gpu_blob.dims <= 2) ? 1u : static_cast<uint32_t>(gpu_blob.h);
            const uint32_t blob_cstep = (gpu_blob.dims == 1)
                                            ? 1u
                                            : ((gpu_blob.dims == 2) ? static_cast<uint32_t>(gpu_blob.w)
                                                                    : static_cast<uint32_t>(gpu_blob.cstep));
            const uint32_t packed_c = (gpu_blob.dims == 1) ? static_cast<uint32_t>(gpu_blob.w)
                                                           : ((gpu_blob.dims == 2) ? static_cast<uint32_t>(gpu_blob.h)
                                                                                   : static_cast<uint32_t>(gpu_blob.c));
            const uint32_t cg_packed = packed_c / static_cast<uint32_t>(tc.group);
            const uint32_t n_blocks = upix::detail::GroupNormLayer::compute_n_blocks(
                blob_w, blob_h, cg_packed, blob_cstep, tc.group, gpu_blob.elempack, opt.use_fp16_storage);
            if (tc.min_expected_blocks > 0u && n_blocks < tc.min_expected_blocks) {
                std::fprintf(stderr, "FAIL [%s] %s: n_blocks=%u < min_expected=%u\n", profile_tag, tc.name, n_blocks,
                             tc.min_expected_blocks);
                layer.destroy_pipeline(opt);
                return 1;
            }
            if (expected_passes > 0u) {
                const uint64_t expected_workgroups =
                    expected_passes * static_cast<uint64_t>(n_blocks) * static_cast<uint64_t>(tc.group);
                if (workgroups_added != expected_workgroups) {
                    std::fprintf(
                        stderr, "FAIL [%s] %s: workgroups_added=%llu != expected=%llu (passes=%llu n_blocks=%u g=%d)\n",
                        profile_tag, tc.name, static_cast<unsigned long long>(workgroups_added),
                        static_cast<unsigned long long>(expected_workgroups),
                        static_cast<unsigned long long>(expected_passes), n_blocks, tc.group);
                    layer.destroy_pipeline(opt);
                    return 1;
                }
            }
        } else {
            CHECK(workgroups_added > 0u);
        }

        ncnn::Mat packed_out;
        record_download_packed(gpu_blob, packed_out, cmd);
        CHECK(cmd.submit_and_wait() == 0);

        ncnn::Mat gpu_out;
        finish_unpack_to_pack1(packed_out, tc.expected_out_pack, gpu_out);

        const float diff = max_abs_diff(cpu_blob, gpu_out);
        if (diff > tol) {
            std::fprintf(stderr, "FAIL [%s] %s: max_abs_diff=%g > tol=%g\n", profile_tag, tc.name,
                         static_cast<double>(diff), static_cast<double>(tol));
            if (cpu_blob.dims == 3) {
                for (int q = 0; q < std::min(8, cpu_blob.c); ++q) {
                    std::fprintf(stderr, "  c=%d cpu=%g gpu=%g\n", q,
                                 static_cast<double>(cpu_blob.channel(q)[0]),
                                 static_cast<double>(gpu_out.channel(q)[0]));
                }
            }
            layer.destroy_pipeline(opt);
            return 1;
        }
        layer.destroy_pipeline(opt);
    }

    // Multi-tile VkCompute command buffer: record 12 distinct tiles (> kStatsRingSize)
    // back-to-back into a single VkCompute submission and verify zero cross-tile
    // stats aliasing and safe ring wrap-around with zero per-call stats allocations.
    {
        upix::detail::GroupNormLayer layer;
        CHECK(setup_layer(layer, dev, opt, 4, 32, 1e-5f, 1, 9001u));

        constexpr size_t kTiles = 12;
        std::vector<ncnn::Mat> cpu_refs(kTiles);
        std::vector<ncnn::Mat> upload_keep_alives(kTiles);
        std::vector<ncnn::VkMat> gpu_blobs(kTiles);
        std::vector<ncnn::Mat> packed_outs(kTiles);

        ncnn::Option no_alloc_opt = opt;
        no_alloc_opt.workspace_vkallocator = nullptr;
        no_alloc_opt.blob_vkallocator = nullptr;

        ncnn::VkCompute cmd(dev);
        for (size_t t = 0; t < kTiles; ++t) {
            ncnn::Mat tile = make_input_blob(3, 32, 48, 32, 5000u + static_cast<uint32_t>(t) * 97u);
            // Scale each tile differently so aliasing would produce large errors.
            const float scale = 0.5f + static_cast<float>(t) * 1.5f;
            const float shift = static_cast<float>(t) * 2.0f - 3.0f;
            for (int q = 0; q < tile.c; ++q) {
                float* ptr = tile.channel(q);
                for (int i = 0; i < tile.w * tile.h; ++i) {
                    ptr[i] = ptr[i] * scale + shift;
                }
            }
            cpu_refs[t] = tile.clone();
            CHECK(layer.forward_inplace(cpu_refs[t], opt) == 0);

            CHECK(record_upload_packed(tile, 8, gpu_blobs[t], cmd, upload_keep_alives[t]));
            CHECK(layer.forward_inplace(gpu_blobs[t], cmd, no_alloc_opt) == 0);
            CHECK(gpu_blobs[t].elempack == 8);
            record_download_packed(gpu_blobs[t], packed_outs[t], cmd);
        }
        CHECK(cmd.submit_and_wait() == 0);

        for (size_t t = 0; t < kTiles; ++t) {
            ncnn::Mat gpu_out;
            finish_unpack_to_pack1(packed_outs[t], 8, gpu_out);
            const float diff = max_abs_diff(cpu_refs[t], gpu_out);
            if (diff > tol) {
                std::fprintf(stderr, "FAIL [%s] multi_tile[%zu]: max_abs_diff=%g > tol=%g\n",
                             profile_tag, t, static_cast<double>(diff), static_cast<double>(tol));
                layer.destroy_pipeline(opt);
                return 1;
            }
        }
        layer.destroy_pipeline(opt);
    }

    // Shared pipeline reuse & clean teardown on destroy_pipeline
    {
        upix::detail::GroupNormLayer l1;
        upix::detail::GroupNormLayer l2;
        CHECK(setup_layer(l1, dev, opt, 4, 32, 1e-5f, 1, 7001u));
        CHECK(setup_layer(l2, dev, opt, 4, 32, 1e-5f, 1, 7002u));

        CHECK(l1.pipeline() != nullptr);
        CHECK(l1.pipeline_pack4() != nullptr);
        CHECK(l1.pipeline_pack8() != nullptr);
        CHECK(l1.stats_ring_size() == upix::detail::GroupNormLayer::kStatsRingSize);
        CHECK(l1.pipeline() == l2.pipeline());
        CHECK(l1.pipeline_pack4() == l2.pipeline_pack4());
        CHECK(l1.pipeline_pack8() == l2.pipeline_pack8());

        l1.destroy_pipeline(opt);
        CHECK(l1.pipeline() == nullptr);
        CHECK(l1.pipeline_pack4() == nullptr);
        CHECK(l1.pipeline_pack8() == nullptr);
        CHECK(l1.stats_ring_size() == 0u);
        // l2 still holds its shared references
        CHECK(l2.pipeline() != nullptr);
        CHECK(l2.stats_ring_size() == upix::detail::GroupNormLayer::kStatsRingSize);

        l2.destroy_pipeline(opt);
        CHECK(l2.pipeline() == nullptr);
        CHECK(l2.pipeline_pack4() == nullptr);
        CHECK(l2.pipeline_pack8() == nullptr);
        CHECK(l2.stats_ring_size() == 0u);
    }

    blob_alloc.clear();
    workspace_alloc.clear();
    staging_alloc.clear();
    std::printf("ok profile=%s tol=%g\n", profile_tag, static_cast<double>(tol));
    return 0;
}

} // namespace

int main() {
    if (const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        force_cpu != nullptr && force_cpu[0] != '\0' &&
        !(force_cpu[0] == '0' && force_cpu[1] == '\0')) {
        return skip("UPIX_FORCE_CPU set; skipping GPU GroupNorm tests");
    }

    upix::spirv_pack::register_ncnn_lookup();
    if (ncnn::create_gpu_instance() != 0 || ncnn::get_gpu_count() == 0) {
        return skip("no Vulkan device present");
    }
    ncnn::VulkanDevice* dev = ncnn::get_gpu_device(0);
    if (dev == nullptr) {
        ncnn::destroy_gpu_instance();
        return skip("Vulkan device unavailable");
    }

    const auto caps = upix::gpu_feature_caps(dev->info);
    int profiles_run = 0;

    // 0. Verify frozen SPIR-V pack contains distinct subgroup vs non-subgroup
    //    GroupNorm variants with expected SPIR-V capabilities.
    if (verify_spirv_pack_variants() != 0) {
        ncnn::destroy_gpu_instance();
        return 1;
    }

    // 1. Test frozen production profiles (Integrated and Discrete with both
    //    subgroup-off and subgroup-on, plus DiscreteTensorCore when subgroup ops
    //    + fp16 are supported; GroupNorm does not use coopmat so
    //    DiscreteTensorCore GroupNorm shaders can run on any subgroup-capable
    //    Vulkan device).
    struct ProfileVariant {
        upix::GpuPrecisionProfile profile;
        bool use_subgroup_ops;
        const char* label;
    };
    const ProfileVariant variants[] = {
        {upix::GpuPrecisionProfile::Integrated, false, "integrated"},
        {upix::GpuPrecisionProfile::Integrated, true, "integrated_subgroup"},
        {upix::GpuPrecisionProfile::Discrete, false, "discrete"},
        {upix::GpuPrecisionProfile::Discrete, true, "discrete_subgroup"},
        {upix::GpuPrecisionProfile::DiscreteTensorCore, true, "discrete_tensor_core"},
    };
    for (const auto& v : variants) {
        const bool supported = (v.profile == upix::GpuPrecisionProfile::DiscreteTensorCore)
                                   ? upix::profile_supported(caps, upix::GpuPrecisionProfile::Discrete, true)
                                   : upix::profile_supported(caps, v.profile, v.use_subgroup_ops);
        if (!supported) continue;
        ncnn::Option opt;
        opt.use_vulkan_compute = true;
        upix::apply_profile(opt, v.profile, v.use_subgroup_ops, caps.discrete);
        // fp16 storage introduces ~1e-2 max error across normalized values.
        if (run_parity_suite(dev, opt, v.label, 2e-2f) != 0) {
            ncnn::destroy_gpu_instance();
            return 1;
        }
        ++profiles_run;
    }

    // 2. Always test fp32 storage profile (packed in spirv_pack.bin as pack_fp32).
    {
        ncnn::Option opt = upix::packing_option(false, false);
        if (run_parity_suite(dev, opt, "pack_fp32", 1e-4f) != 0) {
            ncnn::destroy_gpu_instance();
            return 1;
        }
        ++profiles_run;
    }

    ncnn::destroy_gpu_instance();
    std::printf("test_gpu_groupnorm: all OK (%d profiles verified)\n", profiles_run);
    return 0;
}
