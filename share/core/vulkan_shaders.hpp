#pragma once

// Vulkan compute shader sources + the VkAllocGuard RAII helper, shared by
// ncnn_engine.cpp, ncnn_gpu_init.cpp and ncnn_gpu_pipeline.cpp.
//
// ncnn/platform.h defines NCNN_VULKAN; include it first so the guard below is
// honored regardless of include order in the including .cpp. The VkAllocGuard
// destructor calls into ncnn::VulkanDevice, so <gpu.h> (complete type) is
// required when Vulkan is enabled. Inside the shaders, NCNN_fp16_storage /
// NCNN_int8_storage are ncnn-provided macros substituted at VkComp pipeline
// creation time; they are intentionally left untouched here.

#include <platform.h>
#include <cstdint>
#include <mutex>

#if NCNN_VULKAN
#include <gpu.h>
#endif

namespace upix::detail {

#if NCNN_VULKAN

// Defined in ncnn_engine.cpp. Releases fully-free cache blocks of the
// budgeted blob allocator (UPIX_GPU_BLOB_BUDGET_MB) down to its budget cap;
// no-op for plain ncnn allocators. Must only run at a quiescent point — the
// VkAllocGuard destructor below, after the pass's submits completed (ncnn
// tracks command lifetime for images only, so freeing blob memory mid-pass
// is a device-loss hazard).
void trim_budgeted_blob_allocator(ncnn::VkAllocator* allocator);

// RAII wrapper that returns blob/staging allocators to their device on scope
// exit. Used by every Vulkan code path that acquires allocators for a tile pass.
struct VkAllocGuard {
    ncnn::VulkanDevice* dev = nullptr;
    ncnn::VkAllocator* blob = nullptr;
    ncnn::VkAllocator* staging = nullptr;
    ~VkAllocGuard() {
        if (dev != nullptr) {
            // Staging buffers are full-frame host-mapped coherent memory that
            // ncnn caches by size bucket and never shrinks; without this the
            // largest frame ever staged stays resident (and mapped) for the
            // process lifetime. Clearing here — submits are done and the
            // allocator is exclusively ours until reclaim — keeps per-image
            // RSS flat. Blob buffers are VRAM-backed on dGPU and worth
            // reusing across images, so they are kept (trimmed only when a
            // blob budget is configured; see trim_budgeted_blob_allocator).
            if (staging) staging->clear();
            if (blob) trim_budgeted_blob_allocator(blob);
            if (blob) dev->reclaim_blob_allocator(blob);
            if (staging) dev->reclaim_staging_allocator(staging);
        }
    }
};

// Small-type SSBO policy (Adreno workaround):
// Some mobile drivers (Adreno 7xx class) silently fail to execute compute
// shaders whose storage-buffer blocks declare SCALAR float16_t / uint8_t
// members, even though the device advertises the corresponding extensions
// and features. Packed vectors (sfpvec4) and plain ints/floats work. All
// custom kernels therefore treat sub-32-bit payloads as plain uint words
// with explicit lane conversion — core GLSL only (unpackHalf2x16 /
// packHalf2x16 / byte shifts), no extensions, no alignment assumptions.
//
// Write side ownership rule: every invocation stores WHOLE words, partitioned
// over absolute buffer elements (not rows/channels), so two invocations never
// split one word. Padding holes (cstep slack, odd tails) are written zero /
// replicated and are never consumed by the net or the download path.
//
// The fp16/u8 payload formats below are fixed by the host pipeline on BOTH
// frozen precision profiles (both enable fp16+int8 storage), so the former
// NCNN_fp16_storage / NCNN_int8_storage source variants collapsed into one.

inline constexpr const char* kHwcToChwComp = R"(
#version 450

// HWC fp32 -> CHW fp16-as-u32-words. One invocation owns one output word =
// two consecutive CHW halves, mapped over absolute elements so padding and
// odd sizes stay race-free. Dispatch: 1D over (channels*cstep+1)/2.
layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int plane = p.w * p.h;
    const int total = p.channels * p.cstep;

    uint bits0 = 0u;
    uint bits1 = 0u;
    const int e0 = q * 2;
    const int e1 = e0 + 1;
    if (e0 < total) {
        // Within a CHW plane the flat offset IS the HWC pixel index.
        const int c0 = e0 / p.cstep;
        const int off0 = e0 - c0 * p.cstep;
        if (off0 < plane) {
            bits0 = packHalf2x16(vec2(src_data[off0 * p.channels + c0], 0.0));
        }
        if (e1 < total) {
            const int c1 = e1 / p.cstep;
            const int off1 = e1 - c1 * p.cstep;
            if (off1 < plane) {
                bits1 = packHalf2x16(vec2(src_data[off1 * p.channels + c1], 0.0));
            }
        }
        dst_data[q] = bits0 | (bits1 << 16);
    }
}
)";

inline constexpr const char* kHwcU8ToChwComp = R"(
#version 450

// HWC u8-as-u32-words -> CHW fp16-as-u32-words. Same absolute-word ownership
// as kHwcToChwComp. Dispatch: 1D over (channels*cstep+1)/2.
layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int plane = p.w * p.h;
    const int total = p.channels * p.cstep;

    uint bits0 = 0u;
    uint bits1 = 0u;
    const int e0 = q * 2;
    const int e1 = e0 + 1;
    if (e0 < total) {
        const int c0 = e0 / p.cstep;
        const int off0 = e0 - c0 * p.cstep;
        if (off0 < plane) {
            const int s0 = off0 * p.channels + c0;
            const uint b0 = (src_data[s0 >> 2] >> ((s0 & 3) * 8)) & 0xFFu;
            bits0 = packHalf2x16(vec2(float(b0) * (1.0 / 255.0), 0.0));
        }
        if (e1 < total) {
            const int c1 = e1 / p.cstep;
            const int off1 = e1 - c1 * p.cstep;
            if (off1 < plane) {
                const int s1 = off1 * p.channels + c1;
                const uint b1 = (src_data[s1 >> 2] >> ((s1 & 3) * 8)) & 0xFFu;
                bits1 = packHalf2x16(vec2(float(b1) * (1.0 / 255.0), 0.0));
            }
        }
        dst_data[q] = bits0 | (bits1 << 16);
    }
}
)";

inline constexpr const char* kHwcCropToChwComp = R"(
#version 450

// HWC fp32 crop (+replicate/mirror border) -> CHW fp16-as-u32-words.
// Absolute-word ownership over the padded tile planes; padding holes are
// zeroed. Dispatch: 1D over (channels*dst_cstep+1)/2.
layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int src_w;
    int src_h;
    int channels;
    int tile_x;
    int tile_y;
    int tile_w;
    int tile_h;
    int dst_cstep;
    int border_replicate;
} p;

int gather(int c, int off)
{
    const int plane = p.tile_w * p.tile_h;
    if (off >= plane) {
        return -1;
    }
    int src_x = p.tile_x + off % p.tile_w;
    int src_y = p.tile_y + off / p.tile_w;
    if (p.border_replicate != 0)
    {
        // Pre-padding models: out-of-image context must replicate the edge
        // pixel (BORDER_REPLICATE), matching copy_make_border / the
        // whole-image path, not mirror it.
        src_x = clamp(src_x, 0, p.src_w - 1);
        src_y = clamp(src_y, 0, p.src_h - 1);
    }
    else
    {
        src_x = abs(src_x);
        src_y = abs(src_y);
        src_x = (p.src_w - 1) - abs(src_x - (p.src_w - 1));
        src_y = (p.src_h - 1) - abs(src_y - (p.src_h - 1));
    }
    return (src_y * p.src_w + src_x) * p.channels + c;
}

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int total = p.channels * p.dst_cstep;

    uint bits0 = 0u;
    uint bits1 = 0u;
    const int e0 = q * 2;
    if (e0 < total) {
        const int c0 = e0 / p.dst_cstep;
        const int s0 = gather(c0, e0 - c0 * p.dst_cstep);
        if (s0 >= 0) {
            bits0 = packHalf2x16(vec2(src_data[s0], 0.0));
        }
        const int e1 = e0 + 1;
        if (e1 < total) {
            const int c1 = e1 / p.dst_cstep;
            const int s1 = gather(c1, e1 - c1 * p.dst_cstep);
            if (s1 >= 0) {
                bits1 = packHalf2x16(vec2(src_data[s1], 0.0));
            }
        }
        dst_data[q] = bits0 | (bits1 << 16);
    }
}
)";

inline constexpr const char* kHwcCropU8ToChwComp = R"(
#version 450

// HWC u8-as-u32-words crop -> CHW fp16-as-u32-words.
// Dispatch: 1D over (channels*dst_cstep+1)/2.
layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int src_w;
    int src_h;
    int channels;
    int tile_x;
    int tile_y;
    int tile_w;
    int tile_h;
    int dst_cstep;
    int border_replicate;
} p;

int gather_byte(int c, int off)
{
    const int plane = p.tile_w * p.tile_h;
    if (off >= plane) {
        return -1;
    }
    int src_x = p.tile_x + off % p.tile_w;
    int src_y = p.tile_y + off / p.tile_w;
    if (p.border_replicate != 0)
    {
        src_x = clamp(src_x, 0, p.src_w - 1);
        src_y = clamp(src_y, 0, p.src_h - 1);
    }
    else
    {
        src_x = abs(src_x);
        src_y = abs(src_y);
        src_x = (p.src_w - 1) - abs(src_x - (p.src_w - 1));
        src_y = (p.src_h - 1) - abs(src_y - (p.src_h - 1));
    }
    return (src_y * p.src_w + src_x) * p.channels + c;
}

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int total = p.channels * p.dst_cstep;

    uint bits0 = 0u;
    uint bits1 = 0u;
    const int e0 = q * 2;
    if (e0 < total) {
        const int c0 = e0 / p.dst_cstep;
        const int s0 = gather_byte(c0, e0 - c0 * p.dst_cstep);
        if (s0 >= 0) {
            const uint b0 = (src_data[s0 >> 2] >> ((s0 & 3) * 8)) & 0xFFu;
            bits0 = packHalf2x16(vec2(float(b0) * (1.0 / 255.0), 0.0));
        }
        const int e1 = e0 + 1;
        if (e1 < total) {
            const int c1 = e1 / p.dst_cstep;
            const int s1 = gather_byte(c1, e1 - c1 * p.dst_cstep);
            if (s1 >= 0) {
                const uint b1 = (src_data[s1 >> 2] >> ((s1 & 3) * 8)) & 0xFFu;
                bits1 = packHalf2x16(vec2(float(b1) * (1.0 / 255.0), 0.0));
            }
        }
        dst_data[q] = bits0 | (bits1 << 16);
    }
}
)";

inline constexpr const char* kChwToHwcComp = R"(
#version 450

// CHW fp16-as-u32-words -> HWC fp32. Read-only lane extraction; dispatch
// grid unchanged (w, h, channels).
layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { float dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

float load_half(int e)
{
    const uint bits = (e & 1) == 0 ? (src_data[e >> 1] & 0xFFFFu)
                                   : (src_data[e >> 1] >> 16);
    return unpackHalf2x16(bits).x;
}

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    const int gz = int(gl_GlobalInvocationID.z);

    if (gx >= p.w || gy >= p.h || gz >= p.channels)
        return;

    const int src_idx = gz * p.cstep + gy * p.w + gx;
    const int dst_idx = (gy * p.w + gx) * p.channels + gz;
    dst_data[dst_idx] = load_half(src_idx);
}
)";

inline constexpr const char* kChwToHwcU8Comp = R"(
#version 450

// CHW fp16-as-u32-words -> HWC u8-as-u32-words. One invocation owns one
// output word = four consecutive HWC bytes. Dispatch: 1D over
// (w*h*channels+3)/4.
layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int total_bytes = p.w * p.h * p.channels;

    uint word = 0u;
    for (int j = 3; j >= 0; --j) {
        const int e = q * 4 + j;
        if (e >= total_bytes) {
            continue;
        }
        const int px = e / p.channels;
        const int c = e - px * p.channels;
        const int src_idx = c * p.cstep + px;
        const uint bits = (src_idx & 1) == 0 ? (src_data[src_idx >> 1] & 0xFFFFu)
                                             : (src_data[src_idx >> 1] >> 16);
        const float v = clamp(unpackHalf2x16(bits).x * 255.0, 0.0, 255.0);
        word |= clamp(uint(floor(v + 0.5)), 0u, 255u) << (j * 8);
    }
    dst_data[q] = word;
}
)";

inline constexpr const char* kHwcFloatToU8Comp = R"(
#version 450

// HWC fp32 -> HWC u8-as-u32-words. One invocation owns four consecutive
// output bytes. Dispatch: 1D over (total+3)/4.
layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int total;
} p;

void main()
{
    const int q = int(gl_GlobalInvocationID.x);

    uint word = 0u;
    for (int j = 3; j >= 0; --j) {
        const int e = q * 4 + j;
        if (e >= p.total) {
            continue;
        }
        const float v = clamp(src_data[e] * 255.0, 0.0, 255.0);
        word |= clamp(uint(floor(v + 0.5)), 0u, 255u) << (j * 8);
    }
    dst_data[q] = word;
}
)";

inline constexpr const char* kClearComp = R"(
#version 450

layout (binding = 0) writeonly buffer dst_blob { float dst_data[]; };

layout (push_constant) uniform parameter
{
    int total;
} p;

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    if (gx >= p.total)
        return;
    dst_data[gx] = 0.0;
}
)";

inline constexpr const char* kBlendTileComp = R"(
#version 450

// Net tile output CHW fp16-as-u32-words -> fp32 accumulation. Read-only lane
// extraction; dispatch grid unchanged.
layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) buffer dst_blob { float dst_data[]; };
layout (binding = 2) buffer weight_blob { float weight_data[]; };

layout (push_constant) uniform parameter
{
    int tile_w;
    int tile_h;
    int channels;
    int out_w;
    int out_h;
    int out_x;
    int out_y;
    int overlap;
    int src_w;
    int src_h;
    int src_offset_x;
    int src_offset_y;
    int src_cstep;
    // Row-band accumulation support: dst buffers may hold the output row
    // window [clip_y0, clip_y1) instead of the whole image. out_x/out_y and
    // out_w/out_h stay ABSOLUTE (they drive blend_weight's border ramps), the
    // write lands at row (out_py - dst_row0) of the band buffer, and rows
    // outside [clip_y0, clip_y1) are skipped. Full-image callers pass
    // (0, 0, out_h) and keep the exact former behavior.
    int dst_row0;
    int clip_y0;
    int clip_y1;
} p;

float blend_weight(int pos, int size, int overlap, int tile_start, int full_size)
{
    const int effective_overlap = min(overlap, size);
    if (effective_overlap <= 0)
        return 1.0;
    float w = 1.0;
    if (tile_start > 0 && pos < effective_overlap)
        w = float(pos + 1) / float(effective_overlap);
    else if (tile_start + size < full_size && pos >= size - effective_overlap)
        w = float(size - pos) / float(effective_overlap);
    return w * w;
}

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    const int gz = int(gl_GlobalInvocationID.z);

    if (gx >= p.tile_w || gy >= p.tile_h || gz >= p.channels)
        return;

    const int out_px = p.out_x + gx;
    const int out_py = p.out_y + gy;
    if (out_px < 0 || out_px >= p.out_w || out_py < 0 || out_py >= p.out_h)
        return;
    if (out_py < p.clip_y0 || out_py >= p.clip_y1)
        return;

    const float wx = blend_weight(gx, p.tile_w, p.overlap, p.out_x, p.out_w);
    const float wy = blend_weight(gy, p.tile_h, p.overlap, p.out_y, p.out_h);
    const float w = wx * wy;

    const int src_x = p.src_offset_x + gx;
    const int src_y = p.src_offset_y + gy;
    if (src_x < 0 || src_x >= p.src_w || src_y < 0 || src_y >= p.src_h)
        return;

    const int src_xy_idx = src_y * p.src_w + src_x;
    const int src_idx = gz * p.src_cstep + src_xy_idx;
    const int dst_idx = ((out_py - p.dst_row0) * p.out_w + out_px) * p.channels + gz;
    const uint bits = (src_idx & 1) == 0 ? (src_data[src_idx >> 1] & 0xFFFFu)
                                         : (src_data[src_idx >> 1] >> 16);
    dst_data[dst_idx] += unpackHalf2x16(bits).x * w;
    if (gz == 0) {
        const int weight_idx = (out_py - p.dst_row0) * p.out_w + out_px;
        weight_data[weight_idx] += w;
    }
}
)";

inline constexpr const char* kNormalizeByWeightComp = R"(
#version 450

layout (binding = 0) buffer dst_blob { float dst_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
} p;

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gz = int(gl_GlobalInvocationID.z);
    if (gx >= p.total_pixels || gz >= p.channels)
        return;

    const float w = weight_data[gx];
    const int dst_idx = gx * p.channels + gz;
    if (w <= 1e-6) {
        dst_data[dst_idx] = 0.0;
        return;
    }

    const float inv_w = 1.0 / w;
    dst_data[dst_idx] = dst_data[dst_idx] * inv_w;
}
)";

inline constexpr const char* kNormalizeQuantizeByWeightComp = R"(
#version 450

// HWC fp32 accumulation + per-pixel weight -> HWC u8-as-u32-words.
// One invocation owns four consecutive output bytes. Dispatch: 1D over
// (total_pixels*channels+3)/4.
//
// The sources stay readonly: adjacent invocations read the same weight, so
// clearing them here would race (a byte whose neighbour ran first quantizes
// against a zeroed weight). Slot reuse instead relies on dedicated clear
// submits in the queue pipeline — never an in-command clear of these SSBOs,
// which corrupted tile inference on real drivers (see
// cli/tests/test_gpu_band_pipeline.cpp).
layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };
layout (binding = 2) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
} p;

void main()
{
    const int q = int(gl_GlobalInvocationID.x);
    const int total_bytes = p.total_pixels * p.channels;

    uint word = 0u;
    for (int j = 3; j >= 0; --j) {
        const int e = q * 4 + j;
        if (e >= total_bytes) {
            continue;
        }
        const int px = e / p.channels;
        const float w = weight_data[px];
        uint b = 0u;
        if (w > 1e-6) {
            const float normalized = src_data[e] / w;
            const float v = clamp(normalized * 255.0, 0.0, 255.0);
            b = clamp(uint(floor(v + 0.5)), 0u, 255u);
        }
        word |= b << (j * 8);
    }
    dst_data[q] = word;
}
)";

// GroupNorm over a CHW blob in elempack-1 storage: fp16-as-u32-words when the
// pack variant has NCNN_fp16_storage, plain fp32 words otherwise. Upstream
// ncnn ships no Vulkan GroupNorm (CPU-only layer), so every GroupNorm inside a
// GPU graph forces a device round-trip plus a full queue drain per call —
// RealPLKSR carries 28 per tile. The engine registers a Layer that runs this
// shader in-place instead.
//
// Two dispatch modes share one pipeline, selected by p.mode:
//   0 = reduce:    one workgroup per (group,row) sums sum/sqsum over its
//                  row across every channel of the group
//   1 = normalize: one workgroup per (group,row) folds its group's partials
//                  into mean/rstd, then rewrites its row in place
// Dispatch grid (both modes): x = 2 (a single 64-wide workgroup per
// (group,row)), y = h, z = group. Runs must stay race-free when bottom and
// top alias (in-place): reads only touch the invoking workgroup's own words,
// cross-workgroup facts travel exclusively through the stats buffer, and the
// barrier between the two recorded dispatches orders stats behind reduce.
// Whole-word write ownership is kept over absolute buffer elements, so words
// that straddle a row boundary (odd w) are still written exactly once — by
// the earlier row — with both lanes normalized identically (group stats do
// not depend on the row) and per-element channel weights.
inline constexpr const char* kGroupNormComp = R"(
#version 450

layout (local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer bottom_blob { uint bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uint top_data[]; };
layout (binding = 2) buffer stats_blob { float stats_data[]; };            // 2 floats per (group,row)
layout (binding = 3) readonly buffer weight_blob { uint weight_data[]; }; // gamma[channels] ++ beta[channels]

layout (push_constant) uniform parameter
{
    uint w;
    uint h;
    uint cstep;
    uint channels_g;
    uint channels;
    uint mode;
    uint affine;
    float eps;
    float inv_count;
} p;

shared float s_sum[64];
shared float s_sq[64];

float load_elem(uint e)
{
#if NCNN_fp16_storage
    const uint word = bottom_data[e >> 1];
    return unpackHalf2x16((e & 1u) == 0u ? word : (word >> 16)).x;
#else
    return uintBitsToFloat(bottom_data[e]);
#endif
}

// Weights ride the same record_upload auto-cast as every ncnn weight: the
// buffer holds fp16 pairs under fp16-storage profiles and raw fp32 words
// otherwise. Scalar float16_t SSBO members stay banned (Adreno).
float load_weight(uint idx)
{
#if NCNN_fp16_storage
    const uint word = weight_data[idx >> 1];
    return unpackHalf2x16((idx & 1u) == 0u ? word : (word >> 16)).x;
#else
    return uintBitsToFloat(weight_data[idx]);
#endif
}

void reduceShared(inout float s, inout float sq)
{
    s_sum[gl_LocalInvocationID.x] = s;
    s_sq[gl_LocalInvocationID.x] = sq;
    barrier();
    for (uint stride = 32u; stride >= 1u; stride >>= 1)
    {
        if (gl_LocalInvocationID.x < stride)
        {
            s_sum[gl_LocalInvocationID.x] += s_sum[gl_LocalInvocationID.x + stride];
            s_sq[gl_LocalInvocationID.x] += s_sq[gl_LocalInvocationID.x + stride];
        }
        barrier();
    }
}

void main()
{
    const uint gx  = gl_GlobalInvocationID.x;  // thread within the workgroup
    const uint row = gl_GlobalInvocationID.y;
    const uint g   = gl_GlobalInvocationID.z;

    const uint plane = p.w * p.h;
    const uint block_begin = g * p.channels_g * p.cstep;
    const uint block_end = block_begin + p.channels_g * p.cstep;

    if (p.mode == 0u)
    {
        // reduce: one workgroup sums its (group,row) over every channel of
        // the group. The odd trailing element of an odd-w row is skipped per
        // channel here (guarded) — it still lands in the row partial because
        // the pair loop covers e and e+1 up to the row end.
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint row_begin = block_begin + q * p.cstep + row * p.w;
            const uint row_end = row_begin + p.w;
            for (uint e = row_begin + 2u * gx; e < row_end; e += 128u)
            {
                const float v0 = load_elem(e);
                s += v0;
                sq += v0 * v0;
                const uint e1 = e + 1u;
                if (e1 < row_end)
                {
                    const float v1 = load_elem(e1);
                    s += v1;
                    sq += v1 * v1;
                }
            }
        }
        reduceShared(s, sq);
        if (gx == 0u)
        {
            stats_data[(g * p.h + row) * 2u + 0u] = s_sum[0];
            stats_data[(g * p.h + row) * 2u + 1u] = s_sq[0];
        }
        return;
    }

    // normalize, phase A: fold the group's row partials into mean / rstd
    float s = 0.0;
    float sq = 0.0;
    for (uint r = gx; r < p.h; r += 64u)
    {
        s  += stats_data[(g * p.h + r) * 2u + 0u];
        sq += stats_data[(g * p.h + r) * 2u + 1u];
    }
    reduceShared(s, sq);
    const float mean = s_sum[0] * p.inv_count;
    const float var = max(s_sq[0] * p.inv_count - mean * mean, 0.0);
    const float rstd = inversesqrt(var + p.eps);

    // normalize, phase B: rewrite this (group,row) stripe, one whole word at
    // a time. Words start at even element indices; a row that begins on an
    // odd index leaves its first element to the previous channel's row WG —
    // that lane is normalized identically (group stats are row-independent)
    // with the per-element channel weight. Lanes past the group block or the
    // image plane are padding holes and are zeroed.
    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c = g * p.channels_g + q;
        const uint row_begin = c * p.cstep + row * p.w;
        const uint row_end = row_begin + p.w;
        const uint chan_end = (c + 1u) * p.cstep;
        const uint e_first = row_begin + (row_begin & 1u);
        for (uint e0 = e_first + 2u * gx; e0 < row_end; e0 += 128u)
        {
            const float n0 = (load_elem(e0) - mean) * rstd *
                (p.affine != 0u ? load_weight(c) : 1.0) +
                (p.affine != 0u ? load_weight(p.channels + c) : 0.0);
            uint word = packHalf2x16(vec2(n0, 0.0));
            const uint e1 = e0 + 1u;
            const uint c1 = e1 / p.cstep;
            const uint off1 = e1 - c1 * p.cstep;
            if (e1 < chan_end && off1 < plane)
            {
                const float n1 = (load_elem(e1) - mean) * rstd *
                    (p.affine != 0u ? load_weight(c1) : 1.0) +
                    (p.affine != 0u ? load_weight(p.channels + c1) : 0.0);
                word |= packHalf2x16(vec2(n1, 0.0)) << 16;
            }
            top_data[e0 >> 1] = word;
        }
    }
}
)";

enum class CustomShader : uint32_t {
    HwcToChw = 1,
    HwcU8ToChw = 2,
    HwcCropToChw = 3,
    HwcCropU8ToChw = 4,
    ChwToHwc = 5,
    ChwToHwcU8 = 6,
    HwcFloatToU8 = 7,
    Clear = 8,
    BlendTile = 9,
    NormalizeByWeight = 10,
    NormalizeQuantizeByWeight = 11,
    GroupNorm = 12,
};

// Diagnostic micro-kernels (scalar float16_t SSBO bisect).
struct CustomShaderSrc {
    CustomShader id;
    const char* name;
    const char* source;
};

inline constexpr CustomShaderSrc kCustomShaders[] = {
    {CustomShader::HwcToChw, "hwc_to_chw", kHwcToChwComp},
    {CustomShader::HwcU8ToChw, "hwc_u8_to_chw", kHwcU8ToChwComp},
    {CustomShader::HwcCropToChw, "hwc_crop_to_chw", kHwcCropToChwComp},
    {CustomShader::HwcCropU8ToChw, "hwc_crop_u8_to_chw", kHwcCropU8ToChwComp},
    {CustomShader::ChwToHwc, "chw_to_hwc", kChwToHwcComp},
    {CustomShader::ChwToHwcU8, "chw_to_hwc_u8", kChwToHwcU8Comp},
    {CustomShader::HwcFloatToU8, "hwc_float_to_u8", kHwcFloatToU8Comp},
    {CustomShader::Clear, "clear", kClearComp},
    {CustomShader::BlendTile, "blend_tile", kBlendTileComp},
    {CustomShader::NormalizeByWeight, "normalize_by_weight", kNormalizeByWeightComp},
    {CustomShader::NormalizeQuantizeByWeight, "normalize_quantize_by_weight",
     kNormalizeQuantizeByWeightComp},
    {CustomShader::GroupNorm, "group_norm", kGroupNormComp},
};

#endif // NCNN_VULKAN

} // namespace upix::detail
