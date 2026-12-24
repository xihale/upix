#include "core/gpu_precision.hpp"

#include <cstdlib>
#include <iostream>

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

    ncnn::Option dgpu;
    upix::apply_profile(dgpu, GpuPrecisionProfile::Discrete);
    // Frozen-pack contract (gpu_precision.hpp): discrete adds fp16 arithmetic
    // on top of packed+storage; uniform-as-fp16 and shader local memory stay
    // OFF in ALL profiles (missing-VkFeature pack desync / shader compile
    // holes in the frozen SPIR-V dump).
    if (!dgpu.use_fp16_arithmetic || !dgpu.use_fp16_packed || !dgpu.use_fp16_storage ||
        dgpu.use_fp16_uniform || dgpu.use_shader_local_memory ||
        dgpu.use_cooperative_matrix || dgpu.use_subgroup_ops || !dgpu.use_int8_storage) {
        std::cerr << "discrete profile bits wrong\n";
        return 1;
    }

    ncnn::Option dgpu_tc;
    upix::apply_profile(dgpu_tc, GpuPrecisionProfile::DiscreteTensorCore);
    if (!dgpu_tc.use_fp16_arithmetic || !dgpu_tc.use_fp16_packed || !dgpu_tc.use_fp16_storage ||
        dgpu_tc.use_fp16_uniform || dgpu_tc.use_shader_local_memory ||
        !dgpu_tc.use_cooperative_matrix || !dgpu_tc.use_subgroup_ops ||
        !dgpu_tc.use_int8_storage) {
        std::cerr << "discrete_tensor_core profile bits wrong\n";
        return 1;
    }

    if (upix::option_key(igpu) == upix::option_key(dgpu) ||
        upix::option_key(igpu) == upix::option_key(dgpu_tc) ||
        upix::option_key(dgpu) == upix::option_key(dgpu_tc)) {
        std::cerr << "profile keys collided\n";
        return 1;
    }

    GpuFeatureCaps phone;
    phone.discrete = false;
    phone.mobile_vendor = true;
    phone.fp16_packed = true;
    phone.fp16_storage = true;
    phone.fp16_arithmetic = true;
    phone.int8_packed = true;
    phone.int8_storage = true;
    phone.cooperative_matrix = true;
    phone.subgroup_ops = true;
    auto p = upix::select_profile(phone, false);
    if (!p || *p != GpuPrecisionProfile::Integrated) {
        std::cerr << "phone should pick integrated even with arith/coopmat support\n";
        return 1;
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

    // Non-discrete GPU with force_fp16_arith and coopmat should pick Discrete,
    // not DiscreteTensorCore.
    GpuFeatureCaps igpu_caps;
    igpu_caps.discrete = false;
    igpu_caps.fp16_packed = true;
    igpu_caps.fp16_storage = true;
    igpu_caps.fp16_arithmetic = true;
    igpu_caps.int8_packed = true;
    igpu_caps.int8_storage = true;
    igpu_caps.cooperative_matrix = true;
    igpu_caps.subgroup_ops = true;
    p = upix::select_profile(igpu_caps, true);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "iGPU with force_fp16_arith should pick discrete, not tensor core\n";
        return 1;
    }

    // Discrete GPU without cooperative matrix / subgroup falls back to Discrete.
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

    // Cooperative matrix without subgroup ops must also fall back to Discrete.
    GpuFeatureCaps nvidia_no_sg = nvidia;
    nvidia_no_sg.cooperative_matrix = true;
    nvidia_no_sg.subgroup_ops = false;
    p = upix::select_profile(nvidia_no_sg, false);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "dGPU without subgroup_ops should fall back to discrete\n";
        return 1;
    }

    // Subgroup ops without cooperative matrix must fall back to Discrete.
    GpuFeatureCaps nvidia_no_cm = nvidia;
    nvidia_no_cm.cooperative_matrix = false;
    nvidia_no_cm.subgroup_ops = true;
    p = upix::select_profile(nvidia_no_cm, false);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "dGPU without cooperative_matrix should fall back to discrete\n";
        return 1;
    }

    // Capable discrete GPU selects DiscreteTensorCore.
    GpuFeatureCaps rtx4060 = nvidia;
    rtx4060.cooperative_matrix = true;
    rtx4060.subgroup_ops = true;
    p = upix::select_profile(rtx4060, false);
    if (!p || *p != GpuPrecisionProfile::DiscreteTensorCore) {
        std::cerr << "capable dGPU should pick discrete_tensor_core\n";
        return 1;
    }

    // Opt-out disable_coopmat forces fallback to Discrete.
    p = upix::select_profile(rtx4060, false, true);
    if (!p || *p != GpuPrecisionProfile::Discrete) {
        std::cerr << "disable_coopmat=true should fall back to discrete\n";
        return 1;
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

    std::cout << "ok integrated=0x" << std::hex << upix::option_key(igpu)
              << " discrete=0x" << upix::option_key(dgpu)
              << " discrete_tensor_core=0x" << upix::option_key(dgpu_tc) << "\n";
    return 0;
}
