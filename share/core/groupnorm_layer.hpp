#pragma once

// Vulkan-capable GroupNorm registered as an overwrite of ncnn's builtin
// CPU-only GroupNorm type. Upstream ncnn ships no groupnorm_vulkan: a GPU
// graph containing GroupNorm drains the whole queue (download, CPU pass,
// upload) once per layer — 28 times per tile on RealPLKSR — which is why
// that family idles at ~30% GPU utilization. With this override the layer
// stays on the device end to end (share/core/vulkan_shaders.hpp kGroupNormComp).
//
// The class must implement the CPU path too: the overwrite registry replaces
// the builtin in every net this process creates, including CPU-only engines.
// The CPU forward mirrors ncnn's builtin groupnorm.cpp math (two-pass
// mean/variance per group) so CPU output stays identical to the builtin.
//
// Concurrency: one ncnn::Net is driven by one worker at a time, and multiple
// tiles may be recorded into a single VkCompute command buffer. A fixed-capacity
// ring of stats workspaces (each sized for 2 * group_ * max_blocks_per_group(group_)
// floats) is pre-allocated in create_pipeline() from a shared per-device
// VkBlobAllocator and released in destroy_pipeline(). Each forward_inplace()
// call advances the ring slot atomically with zero per-call allocations,
// preventing cross-tile aliasing and mid-command-buffer resize/free hazards.

#include "core/spirv_pack.hpp"
#include "core/vulkan_shaders.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <layer.h>
#include <mat.h>
#include <net.h>
#include <option.h>
#include <paramdict.h>

#if NCNN_VULKAN
#include <command.h>
#include <gpu.h>
#include <pipeline.h>
#endif

namespace upix::detail {

class GroupNormLayer : public ncnn::Layer {
public:
    GroupNormLayer() {
        one_blob_only = true;
        support_inplace = true;
        // Globally replacing a builtin layer means CPU-mode engines run this
        // class as well, so Vulkan stays opt-in per net option.
#if NCNN_VULKAN
        support_vulkan = true;
        // Updated in load_param() once group_ and channels_ are known:
        // pack4 is enabled whenever channels_g % 4 == 0 so every group aligns
        // cleanly on vec4 boundaries without cross-channel packing round-trips.
        support_vulkan_packing = false;
#endif
    }

    int load_param(const ncnn::ParamDict& pd) override {
        group_ = pd.get(0, 1);
        channels_ = pd.get(1, 0);
        eps_ = pd.get(2, 0.001f);
        affine_ = pd.get(3, 1);
#if NCNN_VULKAN
        support_vulkan_packing =
            (group_ > 0 && channels_ > 0 && channels_ % group_ == 0 &&
             (channels_ / group_) % 4 == 0);
        support_pack8_ =
            (group_ > 0 && channels_ > 0 && channels_ % group_ == 0 &&
             (channels_ / group_) % 8 == 0);
#endif
        return 0;
    }

    int load_model(const ncnn::ModelBin& mb) override {
        if (affine_ == 0) return 0;
        gamma_ = mb.load(channels_, 1);
        if (gamma_.empty()) return -100;
        beta_ = mb.load(channels_, 1);
        if (beta_.empty()) return -100;
        return 0;
    }

    // CPU path — two-pass mean/variance per group, same as the builtin. The
    // engine TU builds without OpenMP (ncnn's simpleomp lives inside the
    // ncnn package), so this stays serial; the CPU engine path for RealPLKSR
    // is dominated by the convs around the norm anyway.
    int forward_inplace(ncnn::Mat& bottom_top_blob, const ncnn::Option& /*opt*/) const override {
        const int channels_g = channels_ / group_;

        if (bottom_top_blob.dims == 1) {
            for (int g = 0; g < group_; g++) {
                groupnorm(static_cast<float*>(bottom_top_blob.range(g * channels_g, channels_g).data),
                          affine_ ? (const float*)gamma_ + g * channels_g : nullptr,
                          affine_ ? (const float*)beta_ + g * channels_g : nullptr,
                          eps_, channels_g, 1, 1);
            }
            return 0;
        }
        if (bottom_top_blob.dims == 2) {
            const int w = bottom_top_blob.w;
            for (int g = 0; g < group_; g++) {
                groupnorm(static_cast<float*>(bottom_top_blob.row_range(g * channels_g, channels_g).data),
                          affine_ ? (const float*)gamma_ + g * channels_g : nullptr,
                          affine_ ? (const float*)beta_ + g * channels_g : nullptr,
                          eps_, channels_g, w, static_cast<size_t>(w));
            }
            return 0;
        }

        const int size = bottom_top_blob.w * bottom_top_blob.h * bottom_top_blob.d;
        const size_t cstep = bottom_top_blob.cstep;
        for (int g = 0; g < group_; g++) {
            groupnorm(static_cast<float*>(bottom_top_blob.channel_range(g * channels_g, channels_g).data),
                      affine_ ? (const float*)gamma_ + g * channels_g : nullptr,
                      affine_ ? (const float*)beta_ + g * channels_g : nullptr,
                      eps_, channels_g, size, cstep);
        }
        return 0;
    }

#if NCNN_VULKAN
    static constexpr uint32_t kMaxBlocksPerGroup = 128u;
    static constexpr uint32_t kTargetTotalWorkgroups = 256u;
    static constexpr uint32_t kPackedElemsPerBlock = 512u;
    static constexpr size_t kStatsRingSize = 8u;

    static uint32_t max_blocks_per_group(int group) {
        if (group <= 0) return 1u;
        const uint32_t g = static_cast<uint32_t>(group);
        const uint32_t per_group = (kTargetTotalWorkgroups + g - 1u) / g;
        return std::clamp(per_group, 1u, kMaxBlocksPerGroup);
    }

    static uint32_t compute_n_blocks(uint32_t w, uint32_t h, uint32_t channels_g_packed, uint32_t cstep, int group,
                                     int elempack, bool use_fp16_storage) {
        if (elempack == 1 && use_fp16_storage && ((cstep & 1u) != 0u)) {
            return 1u;
        }
        const uint32_t total_slices = channels_g_packed * h;
        if (total_slices <= 1u) return 1u;
        const uint64_t packed_elems_per_group = static_cast<uint64_t>(total_slices) * w;
        const uint64_t work_blocks = std::max<uint64_t>(1u, packed_elems_per_group / kPackedElemsPerBlock);
        const uint32_t cap = std::min(total_slices, max_blocks_per_group(group));
        return static_cast<uint32_t>(std::min<uint64_t>(work_blocks, static_cast<uint64_t>(std::max(1u, cap))));
    }

    int create_pipeline(const ncnn::Option& opt) override {
        if (!opt.use_vulkan_compute) return 0;

        pipeline_ = acquire_pipeline(vkdev, opt, CustomShader::GroupNorm, kGroupNormComp);
        if (!pipeline_) {
            destroy_pipeline(opt);
            return -1;
        }
        if (support_vulkan_packing) {
            pipeline_pack4_ =
                acquire_pipeline(vkdev, opt, CustomShader::GroupNormPack4, kGroupNormPack4Comp);
            if (!pipeline_pack4_) {
                destroy_pipeline(opt);
                return -1;
            }
        }
        if (support_pack8_) {
            pipeline_pack8_ =
                acquire_pipeline(vkdev, opt, CustomShader::GroupNormPack8, kGroupNormPack8Comp);
            if (!pipeline_pack8_) {
                destroy_pipeline(opt);
                return -1;
            }
        } else {
            pipeline_unpack8to4_ = acquire_pipeline(vkdev, opt, CustomShader::GroupNormUnpack8To4,
                                                    kGroupNormUnpack8To4Comp);
            if (!pipeline_unpack8to4_) {
                destroy_pipeline(opt);
                return -1;
            }
        }

        stats_ring_.clear();
        stats_slot_.store(0u, std::memory_order_relaxed);
        if (group_ > 0) {
            stats_allocator_ = acquire_stats_allocator(vkdev);
            if (!stats_allocator_) {
                destroy_pipeline(opt);
                return -100;
            }
            const uint32_t cap_blocks = max_blocks_per_group(group_);
            const int max_stats_elems = static_cast<int>(2u * static_cast<size_t>(group_) * cap_blocks);
            stats_ring_.resize(kStatsRingSize);
            for (auto& slot : stats_ring_) {
                slot.create(max_stats_elems, 4u, 1, stats_allocator_.get());
                if (slot.data == nullptr) {
                    destroy_pipeline(opt);
                    return -100;
                }
            }
        }
        return 0;
    }

    int destroy_pipeline(const ncnn::Option& /*opt*/) override {
        stats_ring_.clear();
        stats_allocator_.reset();
        stats_slot_.store(0u, std::memory_order_relaxed);
        pipeline_.reset();
        pipeline_pack4_.reset();
        pipeline_pack8_.reset();
        pipeline_unpack8to4_.reset();
        return 0;
    }

    const ncnn::Pipeline* pipeline() const { return pipeline_.get(); }
    const ncnn::Pipeline* pipeline_pack4() const { return pipeline_pack4_.get(); }
    const ncnn::Pipeline* pipeline_pack8() const { return pipeline_pack8_.get(); }
    size_t stats_ring_size() const { return stats_ring_.size(); }

    int upload_model(ncnn::VkTransfer& cmd, const ncnn::Option& opt) override {
        // The pipeline layout always binds weights; affine=0 binds a
        // one-float placeholder that the shader never reads.
        ncnn::Mat host(affine_ ? 2 * channels_ : 1, static_cast<size_t>(4));
        if (affine_) {
            std::memcpy(host.data, gamma_.data, static_cast<size_t>(channels_) * sizeof(float));
            std::memcpy(static_cast<float*>(host.data) + channels_, beta_.data,
                        static_cast<size_t>(channels_) * sizeof(float));
        } else {
            static_cast<float*>(host.data)[0] = 0.f;
        }
        cmd.record_upload(host, weights_gpu_, opt);
        return 0;
    }

    int forward_inplace(ncnn::VkMat& bottom_top_blob, ncnn::VkCompute& cmd,
                        const ncnn::Option& opt) const override {
        // Process elempack == 8 directly when (channels_ / group_) % 8 == 0;
        // when pack8 groups are unaligned, unpack pack8 -> pack4 (and then
        // vkdev->convert_packing pack4 -> pack1 if pack4 is also unaligned).
        if (bottom_top_blob.elempack == 8 && (!support_pack8_ || !pipeline_pack8_)) {
            if (!pipeline_unpack8to4_) return -1;
            ncnn::VkAllocator* blob_alloc =
                opt.blob_vkallocator ? opt.blob_vkallocator : opt.workspace_vkallocator;
            ncnn::VkMat unpacked_p4;
            uint32_t plane = 1u;
            uint32_t in_cstep = 1u;
            uint32_t out_cstep = 1u;
            uint32_t in_c = 1u;
            const size_t elem4_size = bottom_top_blob.elemsize / 2u;
            if (bottom_top_blob.dims == 1) {
                unpacked_p4.create(bottom_top_blob.w * 2, elem4_size, 4, blob_alloc);
                plane = 1u;
                in_cstep = 1u;
                out_cstep = 1u;
                in_c = static_cast<uint32_t>(bottom_top_blob.w);
            } else if (bottom_top_blob.dims == 2) {
                unpacked_p4.create(bottom_top_blob.w, bottom_top_blob.h * 2, elem4_size, 4,
                                   blob_alloc);
                plane = static_cast<uint32_t>(bottom_top_blob.w);
                in_cstep = plane;
                out_cstep = plane;
                in_c = static_cast<uint32_t>(bottom_top_blob.h);
            } else {
                unpacked_p4.create(bottom_top_blob.w, bottom_top_blob.h, bottom_top_blob.c * 2,
                                   elem4_size, 4, blob_alloc);
                plane = static_cast<uint32_t>(bottom_top_blob.w * bottom_top_blob.h);
                in_cstep = static_cast<uint32_t>(bottom_top_blob.cstep);
                out_cstep = static_cast<uint32_t>(unpacked_p4.cstep);
                in_c = static_cast<uint32_t>(bottom_top_blob.c);
            }
            if (unpacked_p4.data == nullptr) return -100;

            std::vector<ncnn::vk_constant_type> unpack_consts(4);
            unpack_consts[0].i = static_cast<int>(plane);
            unpack_consts[1].i = static_cast<int>(in_cstep);
            unpack_consts[2].i = static_cast<int>(out_cstep);
            unpack_consts[3].i = static_cast<int>(in_c);

            ncnn::VkMat unpack_disp;
            unpack_disp.dims = 3;
            unpack_disp.w = static_cast<int>(plane);
            unpack_disp.h = static_cast<int>(in_c);
            unpack_disp.c = 1;
            unpack_disp.elemsize = 4u;
            unpack_disp.elempack = 1;

            std::vector<ncnn::VkMat> unpack_bindings(2);
            unpack_bindings[0] = bottom_top_blob;
            unpack_bindings[1] = unpacked_p4;
            cmd.record_pipeline(pipeline_unpack8to4_.get(), unpack_bindings, unpack_consts,
                                unpack_disp);

            const int dst_pack =
                (group_ > 0 && channels_ > 0 && channels_ % group_ == 0 &&
                 (channels_ / group_) % 4 == 0 && pipeline_pack4_ != nullptr)
                    ? 4
                    : 1;
            if (dst_pack == 1) {
                ncnn::VkMat unpacked_p1;
                vkdev->convert_packing(unpacked_p4, unpacked_p1, 1, cmd, opt);
                if (unpacked_p1.data == nullptr) return -100;
                bottom_top_blob = unpacked_p1;
            } else {
                bottom_top_blob = unpacked_p4;
            }
        }
        const int elempack = bottom_top_blob.elempack;
        if (elempack != 1 && elempack != 4 && elempack != 8) return -100;
        ncnn::Pipeline* pipe = (elempack == 8)
                                   ? pipeline_pack8_.get()
                                   : ((elempack == 4) ? pipeline_pack4_.get() : pipeline_.get());
        if (pipe == nullptr) return -1;

        // Flatten every blob rank onto the shader's (w, h, cstep) row model.
        uint32_t w, h, cstep, packed_channels;
        if (bottom_top_blob.dims == 1) {
            w = 1;
            h = 1;
            cstep = 1;
            packed_channels = static_cast<uint32_t>(bottom_top_blob.w);
        } else if (bottom_top_blob.dims == 2) {
            w = static_cast<uint32_t>(bottom_top_blob.w);
            h = 1;
            cstep = static_cast<uint32_t>(bottom_top_blob.w);
            packed_channels = static_cast<uint32_t>(bottom_top_blob.h);
        } else {
            w = static_cast<uint32_t>(bottom_top_blob.w);
            h = static_cast<uint32_t>(bottom_top_blob.h);
            cstep = static_cast<uint32_t>(bottom_top_blob.cstep);
            packed_channels = static_cast<uint32_t>(bottom_top_blob.c);
        }
        if (group_ <= 0 || h == 0u || packed_channels % static_cast<uint32_t>(group_) != 0) {
            return -100;
        }
        const uint32_t channels_g_packed = packed_channels / static_cast<uint32_t>(group_);
        const uint32_t channels_g_scalar = channels_g_packed * static_cast<uint32_t>(elempack);

        // Partition workgroups across channels_g_packed * h slices, bounded by
        // packed work size and per-group cap. Odd-cstep FP16 pack1 stays at 1
        // block so cross-channel 32-bit half-pair words are written once.
        const uint32_t n_blocks =
            compute_n_blocks(w, h, channels_g_packed, cstep, group_, elempack, opt.use_fp16_storage);
        const bool odd_group_boundary_fp16_pack1 =
            (elempack == 1 && opt.use_fp16_storage && group_ > 1 && (((channels_g_packed * cstep) & 1u) != 0u));
        const bool fused_single_block = (n_blocks == 1u && !odd_group_boundary_fp16_pack1);

        // Reuse a pre-allocated fixed-capacity stats workspace slot from the ring:
        //   [0 .. 2*group_*n_blocks - 1] = per-(group,block) [sum, sqsum] partials.
        // Fused single-block dispatches never read or write stats_data.
        if (stats_ring_.empty()) return -100;
        const uint32_t slot =
            fused_single_block
                ? 0u
                : (stats_slot_.fetch_add(1u, std::memory_order_relaxed) % static_cast<uint32_t>(stats_ring_.size()));
        const ncnn::VkMat& stats = stats_ring_[slot];
        if (stats.data == nullptr) return -100;

        std::vector<ncnn::vk_constant_type> constants(10);
        constants[0].i = static_cast<int>(w);
        constants[1].i = static_cast<int>(h);
        constants[2].i = static_cast<int>(cstep);
        constants[3].i = static_cast<int>(channels_g_packed);
        constants[4].i = static_cast<int>(packed_channels);
        constants[5].i = fused_single_block ? 1 : 0; // mode: 1=fused, 0=chunked reduce
        constants[6].i = affine_;
        constants[7].f = eps_;
        constants[8].f = 1.0f / static_cast<float>(channels_g_scalar * w * h);
        constants[9].i = static_cast<int>(n_blocks);

        // Grid: n_blocks 256-wide workgroups per group.
        ncnn::VkMat dispatcher;
        dispatcher.dims = 3;
        dispatcher.w = 1;
        dispatcher.h = static_cast<int>(n_blocks);
        dispatcher.c = static_cast<int>(group_);
        dispatcher.elemsize = 4u;
        dispatcher.elempack = 1;

        std::vector<ncnn::VkMat> bindings(4);
        bindings[0] = bottom_top_blob;
        bindings[1] = bottom_top_blob;
        bindings[2] = stats;
        bindings[3] = weights_gpu_;
        cmd.record_pipeline(pipe, bindings, constants, dispatcher);

        if (!fused_single_block) {
            constants[5].i = 2; // mode: fused finalize + normalize
            cmd.record_pipeline(pipe, bindings, constants, dispatcher);
        }
        return 0;
    }
#endif  // NCNN_VULKAN

private:
    // Operates on one group's channel range, same math as ncnn groupnorm.cpp.
    static void groupnorm(float* x, const float* gamma, const float* beta, float eps,
                          int channels, int size, size_t cstep) {
        const float count = static_cast<float>(channels * size);
        float sum = 0.f;
        for (int q = 0; q < channels; q++) {
            const float* ptr0 = x + cstep * static_cast<size_t>(q);
            for (int i = 0; i < size; i++) {
                sum += ptr0[i];
            }
        }
        const float mean = sum / count;
        float sqsum = 0.f;
        for (int q = 0; q < channels; q++) {
            const float* ptr0 = x + cstep * static_cast<size_t>(q);
            for (int i = 0; i < size; i++) {
                const float v = ptr0[i] - mean;
                sqsum += v * v;
            }
        }
        const float var = sqsum / count;
        const float a = 1.f / std::sqrt(var + eps);
        const float b = -mean * a;
        if (gamma && beta) {
            for (int q = 0; q < channels; q++) {
                float* ptr0 = x + cstep * static_cast<size_t>(q);
                const float gam = gamma[q];
                const float bet = beta[q];
                for (int i = 0; i < size; i++) {
                    ptr0[i] = (ptr0[i] * a + b) * gam + bet;
                }
            }
        } else {
            for (int q = 0; q < channels; q++) {
                float* ptr0 = x + cstep * static_cast<size_t>(q);
                for (int i = 0; i < size; i++) {
                    ptr0[i] = ptr0[i] * a + b;
                }
            }
        }
    }

#if NCNN_VULKAN
    struct PipelineCacheKey {
        const ncnn::VulkanDevice* vkdev;
        uint32_t opt_key;
        CustomShader shader;

        bool operator==(const PipelineCacheKey& o) const {
            return vkdev == o.vkdev && opt_key == o.opt_key && shader == o.shader;
        }
    };

    struct PipelineCacheKeyHash {
        size_t operator()(const PipelineCacheKey& k) const {
            size_t h = std::hash<const void*>{}(k.vkdev);
            h ^= std::hash<uint32_t>{}(k.opt_key) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<uint32_t>{}(static_cast<uint32_t>(k.shader)) + 0x9e3779b97f4a7c15ULL +
                 (h << 6) + (h >> 2);
            return h;
        }
    };

    static std::shared_ptr<ncnn::Pipeline> acquire_pipeline(const ncnn::VulkanDevice* vkdev,
                                                            const ncnn::Option& opt,
                                                            CustomShader shader, const char* src) {
        static std::mutex cache_mutex;
        static std::unordered_map<PipelineCacheKey, std::weak_ptr<ncnn::Pipeline>,
                                  PipelineCacheKeyHash>
            cache;

        const PipelineCacheKey key{vkdev, option_key(opt), shader};
        std::lock_guard<std::mutex> lock(cache_mutex);

        if (auto it = cache.find(key); it != cache.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
            cache.erase(it);
        }

        std::vector<uint32_t> spv;
        if (!spirv_pack::load_or_compile_custom(shader, src, opt, spv)) {
            return nullptr;
        }

        auto pipe = std::make_shared<ncnn::Pipeline>(vkdev);
        pipe->set_optimal_local_size_xyz(256, 1, 1);
        if (pipe->create(spv.data(), spv.size() * 4, {}) != 0) {
            return nullptr;
        }
        cache.emplace(key, pipe);
        return pipe;
    }

    static std::shared_ptr<ncnn::VkBlobAllocator> acquire_stats_allocator(
        const ncnn::VulkanDevice* vkdev) {
        if (vkdev == nullptr) return nullptr;
        static std::mutex alloc_mutex;
        static std::unordered_map<const ncnn::VulkanDevice*, std::weak_ptr<ncnn::VkBlobAllocator>>
            alloc_cache;

        std::lock_guard<std::mutex> lock(alloc_mutex);
        if (auto it = alloc_cache.find(vkdev); it != alloc_cache.end()) {
            if (auto existing = it->second.lock()) {
                return existing;
            }
            alloc_cache.erase(it);
        }

        constexpr size_t kStatsAllocatorBlockSize = 256u * 1024u;
        auto alloc = std::make_shared<ncnn::VkBlobAllocator>(vkdev, kStatsAllocatorBlockSize);
        alloc_cache.emplace(vkdev, alloc);
        return alloc;
    }

    bool support_pack8_ = false;
    std::shared_ptr<ncnn::Pipeline> pipeline_;
    std::shared_ptr<ncnn::Pipeline> pipeline_pack4_;
    std::shared_ptr<ncnn::Pipeline> pipeline_pack8_;
    std::shared_ptr<ncnn::Pipeline> pipeline_unpack8to4_;
    // Declaration order matters: stats_ring_ must be destroyed before stats_allocator_.
    std::shared_ptr<ncnn::VkBlobAllocator> stats_allocator_;
    std::vector<ncnn::VkMat> stats_ring_;
    mutable std::atomic<uint32_t> stats_slot_{0};
    ncnn::VkMat weights_gpu_;
#endif

private:
    int group_ = 1;
    int channels_ = 0;
    float eps_ = 0.001f;
    int affine_ = 1;
    ncnn::Mat gamma_;
    ncnn::Mat beta_;
};

inline void register_groupnorm_override(ncnn::Net& net) {
    net.register_custom_layer(
        "GroupNorm",
        [](void*) -> ncnn::Layer* { return new GroupNormLayer(); },
        [](ncnn::Layer* layer, void*) { delete layer; },
        nullptr);
}

} // namespace upix::detail
