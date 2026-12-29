#pragma once

// Frozen Vulkan precision profiles. Online glslang is replaced by a precompiled
// SPIR-V pack, so Option bits that change shader macros must match the dump
// bit-for-bit. Three profiles cover the devices this app actually runs on:
//
//   Integrated         — phones / laptop iGPUs: fp16 packed+storage, fp32 math
//                        (Adreno/Mali residual blocks overflow fp16's 65504 range).
//   Discrete           — PC dGPUs without cooperative matrix: fp16 packed+storage+arith.
//   DiscreteTensorCore — capable non-mobile GPUs/APUs: fp16 packed+storage+arith +
//                        VK_KHR_cooperative_matrix + subgroup ops (accelerates
//                        convolutions on Tensor Cores / matrix units).
//
// use_subgroup_ops is decoupled from DiscreteTensorCore so any subgroup-capable
// GPU (Integrated, Discrete, mobile, or UPIX_GPU_DISABLE_COOPMAT=1 runs) can
// enable subgroup reductions and subgroup GEMM.
//
// use_shader_local_memory is ON for Discrete and DiscreteTensorCore on discrete
// GPUs (shared-memory tiling for winograd/gemm/deconvolution) and OFF on
// Integrated or non-discrete APUs (matching ncnn::Net::load_param()'s
// `info.type() != 0` rule so the frozen pack key never diverges). When
// use_fp16_uniform is also enabled on discrete GPUs advertising
// support_fp16_uniform(), upstream ncnn uses native f16vec4 local memory; when
// false, the vendored ncnn overlay patches lfpvec4 under
// fp16_storage + fp16_arithmetic (without fp16_uniform) to use portable uvec2
// + packFloat2x16/unpackFloat2x16 instead of uint64_t + pack64, eliminating
// local-memory pack4 compile holes under the frozen dump. fp16 arithmetic
// alone only drops erf and celu, which no SR model uses.
//
// int8 storage stays on (u8 tile queue). int8 uniform stays off so a missing
// VkFeature does not desync the pack key.

#include <platform.h>
#include <option.h>
#include <cstdint>
#include <optional>
#include <string_view>
#if NCNN_VULKAN
#include <gpu.h>
#endif

namespace upix {

enum class GpuPrecisionProfile {
    Integrated = 0,
    Discrete = 1,
    DiscreteTensorCore = 2,
};

struct GpuFeatureCaps {
    bool discrete = false;
    bool mobile_vendor = false;
    bool fp16_packed = false;
    bool fp16_storage = false;
    bool fp16_arithmetic = false;
    bool fp16_uniform = false;
    bool int8_packed = false;
    bool int8_storage = false;
    bool cooperative_matrix = false;
    bool subgroup_ops = false;
};

inline uint32_t option_key(const ncnn::Option& opt) {
    uint32_t k = 0;
    k |= static_cast<uint32_t>(opt.use_fp16_packed) << 0;
    k |= static_cast<uint32_t>(opt.use_fp16_storage) << 1;
    k |= static_cast<uint32_t>(opt.use_fp16_arithmetic) << 2;
    k |= static_cast<uint32_t>(opt.use_fp16_uniform) << 3;
    k |= static_cast<uint32_t>(opt.use_int8_packed) << 4;
    k |= static_cast<uint32_t>(opt.use_int8_storage) << 5;
    k |= static_cast<uint32_t>(opt.use_int8_arithmetic) << 6;
    k |= static_cast<uint32_t>(opt.use_int8_uniform) << 7;
    k |= static_cast<uint32_t>(opt.use_shader_local_memory) << 8;
    k |= static_cast<uint32_t>(opt.use_cooperative_matrix) << 9;
    k |= static_cast<uint32_t>(opt.use_subgroup_ops) << 10;
    return k;
}

inline const char* profile_name(GpuPrecisionProfile profile) {
    switch (profile) {
        case GpuPrecisionProfile::Integrated:
            return "integrated";
        case GpuPrecisionProfile::Discrete:
            return "discrete";
        case GpuPrecisionProfile::DiscreteTensorCore:
            return "discrete_tensor_core";
    }
    return "unknown";
}

inline void apply_profile(ncnn::Option& opt, GpuPrecisionProfile profile, bool use_subgroup_ops = false,
                          bool allow_shader_local_memory = true, bool use_fp16_uniform = false) {
    const bool fp16_arith =
        profile == GpuPrecisionProfile::Discrete || profile == GpuPrecisionProfile::DiscreteTensorCore;
    const bool tensor_core = profile == GpuPrecisionProfile::DiscreteTensorCore;
    opt.use_fp16_packed = true;
    opt.use_fp16_storage = true;
    opt.use_fp16_arithmetic = fp16_arith;
    opt.use_fp16_uniform = fp16_arith && allow_shader_local_memory && use_fp16_uniform;
    opt.use_int8_packed = true;
    opt.use_int8_storage = true;
    opt.use_int8_arithmetic = false;
    opt.use_int8_uniform = false;
    opt.use_shader_local_memory = fp16_arith && allow_shader_local_memory;
    opt.use_cooperative_matrix = tensor_core;
    opt.use_subgroup_ops = tensor_core || use_subgroup_ops;
}

#if NCNN_VULKAN
inline GpuFeatureCaps gpu_feature_caps(const ncnn::GpuInfo& info) {
    GpuFeatureCaps caps;
    caps.discrete = info.type() == 0;
    const char* name_raw = info.device_name();
    const auto name = name_raw ? std::string_view(name_raw) : std::string_view{};
    caps.mobile_vendor =
        name.contains("Adreno") || name.contains("Mali") || name.contains("PowerVR") || name.contains("Imagination");
    caps.fp16_packed = info.support_fp16_packed();
    caps.fp16_storage = info.support_fp16_storage();
    caps.fp16_arithmetic = info.support_fp16_arithmetic();
    caps.fp16_uniform = info.support_fp16_uniform();
    caps.int8_packed = info.support_int8_packed();
    caps.int8_storage = info.support_int8_storage();
    // Frozen SPIR-V pack compiles cooperative matrix shaders with
    // VK_KHR_cooperative_matrix; require both ncnn's feature flag (checked by
    // net_->load_param()) and the KHR extension so NV-only drivers fall back
    // cleanly instead of failing shader module creation.
    caps.cooperative_matrix = info.support_cooperative_matrix() &&
                              info.support_VK_KHR_cooperative_matrix() != 0;
    const uint32_t required_subgroup_ops =
        VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
        VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
    const uint32_t sg_size = info.subgroup_size();
    caps.subgroup_ops =
        (info.support_subgroup_ops() & required_subgroup_ops) == required_subgroup_ops &&
        sg_size >= 4 && sg_size <= 128;
    return caps;
}
#endif

inline bool profile_supported(const GpuFeatureCaps& caps, GpuPrecisionProfile profile, bool use_subgroup_ops = false) {
    if (!caps.fp16_packed || !caps.fp16_storage || !caps.int8_packed || !caps.int8_storage) {
        return false;
    }
    if (use_subgroup_ops && !caps.subgroup_ops) {
        return false;
    }
    if ((profile == GpuPrecisionProfile::Discrete ||
         profile == GpuPrecisionProfile::DiscreteTensorCore) &&
        !caps.fp16_arithmetic) {
        return false;
    }
    if (profile == GpuPrecisionProfile::DiscreteTensorCore &&
        (!caps.cooperative_matrix || !caps.subgroup_ops)) {
        return false;
    }
    return true;
}

inline std::optional<GpuPrecisionProfile> select_profile(const GpuFeatureCaps& caps,
                                                         bool force_fp16_arith,
                                                         bool disable_coopmat = false) {
    if (!caps.mobile_vendor && !disable_coopmat && profile_supported(caps, GpuPrecisionProfile::DiscreteTensorCore)) {
        return GpuPrecisionProfile::DiscreteTensorCore;
    }
    const bool want_discrete = force_fp16_arith || (caps.discrete && !caps.mobile_vendor);
    if (want_discrete && profile_supported(caps, GpuPrecisionProfile::Discrete)) {
        return GpuPrecisionProfile::Discrete;
    }
    if (profile_supported(caps, GpuPrecisionProfile::Integrated)) {
        return GpuPrecisionProfile::Integrated;
    }
    return std::nullopt;
}

// ncnn VulkanDevice packing uops construct a fresh Option with these bits
// (see gpu.cpp get_utility_operator). Dumped as extra pack keys so those
// shaders resolve without glslang.
inline ncnn::Option packing_option(bool use_fp16, bool use_int8) {
    ncnn::Option opt;
    opt.use_vulkan_compute = true;
    opt.use_fp16_packed = use_fp16;
    opt.use_fp16_storage = use_fp16;
    opt.use_fp16_arithmetic = false;
    opt.use_int8_packed = use_int8;
    opt.use_int8_storage = use_int8;
    opt.use_int8_arithmetic = false;
    opt.use_cooperative_matrix = false;
    return opt;
}

} // namespace upix
