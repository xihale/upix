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
// tiles may be recorded into a single VkCompute command buffer. The stats
// workspace is therefore allocated per forward_inplace() call from
// opt.workspace_vkallocator (falling back to opt.blob_vkallocator) rather than
// cached as a mutable layer member, keeping back-to-back tiles free of
// cross-tile buffer aliasing or resize hazards.

#include "core/gpu_precision.hpp"
#include "core/spirv_pack.hpp"
#include "core/vulkan_shaders.hpp"

#include <algorithm>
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

#if NCNN_VULKAN
struct GroupNormPipelineKey {
    const ncnn::VulkanDevice* vkdev;
    uint32_t opt_key;
    CustomShader shader;

    bool operator==(const GroupNormPipelineKey&) const = default;
};

struct GroupNormPipelineKeyHash {
    size_t operator()(const GroupNormPipelineKey& k) const noexcept {
        size_t h = std::hash<const void*>{}(k.vkdev);
        h ^= std::hash<uint32_t>{}(k.opt_key) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint32_t>{}(static_cast<uint32_t>(k.shader)) + 0x9e3779b97f4a7c15ULL +
             (h << 6) + (h >> 2);
        return h;
    }
};

// Thread-safe shared pipeline cache keyed by (vkdev, option_key(opt), shader).
// Stores weak_ptr entries only so the last layer on a vkdev releases the
// ncnn::Pipeline automatically inside destroy_pipeline() before device teardown.
inline std::shared_ptr<ncnn::Pipeline> acquire_groupnorm_pipeline(
    const ncnn::VulkanDevice* vkdev, const ncnn::Option& opt, CustomShader shader,
    const char* src) {
    static std::mutex cache_mutex;
    static std::unordered_map<GroupNormPipelineKey, std::weak_ptr<ncnn::Pipeline>,
                              GroupNormPipelineKeyHash>
        cache;

    const GroupNormPipelineKey key{vkdev, upix::option_key(opt), shader};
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

    cache[key] = pipe;
    return pipe;
}
#endif

class GroupNormLayer : public ncnn::Layer {
public:
    static constexpr uint32_t kMaxBlocksPerGroup = 32u;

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
        const bool valid_groups = (group_ > 0 && channels_ > 0 && channels_ % group_ == 0);
        support_vulkan_packing = valid_groups && ((channels_ / group_) % 4 == 0);
        support_pack8_ = valid_groups && ((channels_ / group_) % 8 == 0);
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
    int create_pipeline(const ncnn::Option& opt) override {
        if (!opt.use_vulkan_compute) return 0;

        pipeline_ = acquire_groupnorm_pipeline(vkdev, opt, CustomShader::GroupNorm, kGroupNormComp);
        if (!pipeline_) {
            return -1;
        }
        if (support_vulkan_packing) {
            pipeline_pack4_ = acquire_groupnorm_pipeline(vkdev, opt, CustomShader::GroupNormPack4,
                                                         kGroupNormPack4Comp);
            if (!pipeline_pack4_) {
                pipeline_.reset();
                return -1;
            }
        }
        if (support_pack8_) {
            pipeline_pack8_ = acquire_groupnorm_pipeline(vkdev, opt, CustomShader::GroupNormPack8,
                                                         kGroupNormPack8Comp);
            if (!pipeline_pack8_) {
                pipeline_pack4_.reset();
                pipeline_.reset();
                return -1;
            }
        } else {
            pipeline_pack8to4_ = acquire_groupnorm_pipeline(vkdev, opt, CustomShader::Pack8To4,
                                                            kPack8To4Comp);
            if (!pipeline_pack8to4_) {
                pipeline_pack4_.reset();
                pipeline_.reset();
                return -1;
            }
        }
        return 0;
    }

    int destroy_pipeline(const ncnn::Option& /*opt*/) override {
        pipeline_.reset();
        pipeline_pack4_.reset();
        pipeline_pack8_.reset();
        pipeline_pack8to4_.reset();
        return 0;
    }

    std::weak_ptr<ncnn::Pipeline> pipeline_handle_for_pack(int elempack) const {
        if (elempack == 8) return pipeline_pack8_;
        if (elempack == 4) return pipeline_pack4_;
        return pipeline_;
    }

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
        // Process elempack == 8 directly when channels_g % 8 == 0; only unpack
        // when a group is not pack8-aligned (unpacking pack8 -> pack4 first
        // because ncnn 20260526 ships only pack1<->pack4 utility shaders, then
        // vkdev->convert_packing to pack1 when channels_g % 4 != 0).
        if (bottom_top_blob.elempack == 8 && (!support_pack8_ || !pipeline_pack8_)) {
            const int dst_pack =
                (group_ > 0 && channels_ > 0 && channels_ % group_ == 0 &&
                 (channels_ / group_) % 4 == 0 && pipeline_pack4_ != nullptr)
                    ? 4
                    : 1;
            if (pipeline_pack8to4_ == nullptr) return -1;
            ncnn::VkMat unpacked4;
            const size_t dst_elemsize = bottom_top_blob.elemsize / 2u;
            uint32_t plane = 1u;
            uint32_t src_cstep = 1u;
            uint32_t dst_cstep = 1u;
            uint32_t src_c = 1u;
            if (bottom_top_blob.dims == 1) {
                unpacked4.create(bottom_top_blob.w * 2, dst_elemsize, 4, opt.blob_vkallocator);
                plane = 1u;
                src_cstep = 1u;
                dst_cstep = 1u;
                src_c = static_cast<uint32_t>(bottom_top_blob.w);
            } else if (bottom_top_blob.dims == 2) {
                unpacked4.create(bottom_top_blob.w, bottom_top_blob.h * 2, dst_elemsize, 4,
                                 opt.blob_vkallocator);
                plane = static_cast<uint32_t>(bottom_top_blob.w);
                src_cstep = plane;
                dst_cstep = plane;
                src_c = static_cast<uint32_t>(bottom_top_blob.h);
            } else {
                unpacked4.create(bottom_top_blob.w, bottom_top_blob.h, bottom_top_blob.c * 2,
                                 dst_elemsize, 4, opt.blob_vkallocator);
                plane = static_cast<uint32_t>(bottom_top_blob.w) *
                        static_cast<uint32_t>(bottom_top_blob.h);
                src_cstep = static_cast<uint32_t>(bottom_top_blob.cstep);
                dst_cstep = static_cast<uint32_t>(unpacked4.cstep);
                src_c = static_cast<uint32_t>(bottom_top_blob.c);
            }
            if (unpacked4.data == nullptr) return -100;

            std::vector<ncnn::vk_constant_type> p8_const(4);
            p8_const[0].i = static_cast<int>(plane);
            p8_const[1].i = static_cast<int>(src_cstep);
            p8_const[2].i = static_cast<int>(dst_cstep);
            p8_const[3].i = static_cast<int>(src_c);

            ncnn::VkMat p8_disp;
            p8_disp.dims = 3;
            p8_disp.w = static_cast<int>(plane);
            p8_disp.h = static_cast<int>(src_c);
            p8_disp.c = 1;
            p8_disp.elemsize = 4u;
            p8_disp.elempack = 1;

            std::vector<ncnn::VkMat> p8_bind(2);
            p8_bind[0] = bottom_top_blob;
            p8_bind[1] = unpacked4;
            cmd.record_pipeline(pipeline_pack8to4_.get(), p8_bind, p8_const, p8_disp);

            if (dst_pack == 1) {
                ncnn::VkMat unpacked1;
                vkdev->convert_packing(unpacked4, unpacked1, 1, cmd, opt);
                if (unpacked1.data == nullptr) return -100;
                bottom_top_blob = unpacked1;
            } else {
                bottom_top_blob = unpacked4;
            }
        }
        const int elempack = bottom_top_blob.elempack;
        if (elempack != 1 && elempack != 4 && elempack != 8) return -100;
        ncnn::Pipeline* pipe = nullptr;
        if (elempack == 8) {
            pipe = pipeline_pack8_.get();
        } else if (elempack == 4) {
            pipe = pipeline_pack4_.get();
        } else {
            pipe = pipeline_.get();
        }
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
        if (group_ <= 0 || w == 0u || h == 0u ||
            packed_channels % static_cast<uint32_t>(group_) != 0) {
            return -100;
        }
        const uint32_t channels_g_packed = packed_channels / static_cast<uint32_t>(group_);
        const uint32_t channels_g_scalar = channels_g_packed * static_cast<uint32_t>(elempack);
        const uint32_t n_blocks = std::min(h, kMaxBlocksPerGroup);

        // Per-call stats workspace: 2 * group_ * n_blocks floats storing
        // per-(group, block) [sum, sqsum] partials. Prefer workspace_vkallocator
        // with blob_vkallocator fallback.
        const size_t stats_elems =
            2u * static_cast<size_t>(group_) * static_cast<size_t>(n_blocks);
        ncnn::VkAllocator* stats_alloc =
            opt.workspace_vkallocator ? opt.workspace_vkallocator : opt.blob_vkallocator;
        ncnn::VkMat stats;
        stats.create(static_cast<int>(stats_elems), 4u, 1, stats_alloc);
        if (stats.data == nullptr) return -100;

        std::vector<ncnn::vk_constant_type> constants(10);
        constants[0].i = static_cast<int>(w);
        constants[1].i = static_cast<int>(h);
        constants[2].i = static_cast<int>(cstep);
        constants[3].i = static_cast<int>(channels_g_packed);
        constants[4].i = static_cast<int>(packed_channels);
        constants[5].i = 0;  // pass 0: chunked reduce
        constants[6].i = affine_;
        constants[7].f = eps_;
        constants[8].f = 1.0f / static_cast<float>(channels_g_scalar * w * h);
        constants[9].i = static_cast<int>(n_blocks);

        // Grid: one 256-wide workgroup per (group, block) for both pass 0
        // (chunked reduce) and pass 1 (fused finalize + normalize).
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

        constants[5].i = 2;  // pass 1: fused finalize + normalize
        cmd.record_pipeline(pipe, bindings, constants, dispatcher);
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
    std::shared_ptr<ncnn::Pipeline> pipeline_;
    std::shared_ptr<ncnn::Pipeline> pipeline_pack4_;
    std::shared_ptr<ncnn::Pipeline> pipeline_pack8_;
    std::shared_ptr<ncnn::Pipeline> pipeline_pack8to4_;
    bool support_pack8_ = false;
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
