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
void begin_budgeted_blob_pass(ncnn::VkAllocator* allocator);
void end_budgeted_blob_pass(ncnn::VkAllocator* allocator);
void trim_budgeted_blob_allocator(ncnn::VkAllocator* allocator);

// RAII wrapper that returns blob/staging allocators to their device on scope
// exit. Used by every Vulkan code path that acquires allocators for a tile pass.
struct VkAllocGuard {
    ncnn::VulkanDevice* dev = nullptr;
    ncnn::VkAllocator* blob = nullptr;
    ncnn::VkAllocator* staging = nullptr;

    VkAllocGuard() = default;
    VkAllocGuard(ncnn::VulkanDevice* d, ncnn::VkAllocator* b, ncnn::VkAllocator* s)
        : dev(d), blob(b), staging(s) {
        if (dev != nullptr && blob != nullptr) {
            begin_budgeted_blob_pass(blob);
        }
    }
    VkAllocGuard(const VkAllocGuard&) = delete;
    VkAllocGuard& operator=(const VkAllocGuard&) = delete;
    VkAllocGuard(VkAllocGuard&&) = delete;
    VkAllocGuard& operator=(VkAllocGuard&&) = delete;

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
            if (blob) {
                end_budgeted_blob_pass(blob);
                trim_budgeted_blob_allocator(blob);
            }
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
// 2D kernel over 2-element horizontal pairs: ((tile_w + 1) / 2, tile_h, 1).
// Eliminates per-pixel integer division/modulo while maintaining whole-word
// write ownership for both even and odd tile widths (dst_cstep is even per
// ncnn's 16-byte alignment).
layout (local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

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

int map_coord(int pos, int tile_off, int limit)
{
    int v = tile_off + pos;
    if (p.border_replicate != 0)
    {
        // Pre-padding models: out-of-image context must replicate the edge
        // pixel (BORDER_REPLICATE), matching copy_make_border / the
        // whole-image path, not mirror it.
        return clamp(v, 0, limit - 1);
    }
    v = abs(v);
    return (limit - 1) - abs(v - (limit - 1));
}

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    if (gy >= p.tile_h)
        return;

    const int odd_row = (p.tile_w & 1) & (gy & 1);
    const int x0 = gx * 2 + odd_row;
    if (x0 >= p.tile_w)
        return;

    const int e0 = gy * p.tile_w + x0;
    const int sx0 = map_coord(x0, p.tile_x, p.src_w);
    const int sy0 = map_coord(gy, p.tile_y, p.src_h);
    const int base0 = (sy0 * p.src_w + sx0) * p.channels;

    bool has1 = false;
    int base1 = 0;
    if (x0 + 1 < p.tile_w) {
        has1 = true;
        const int sx1 = map_coord(x0 + 1, p.tile_x, p.src_w);
        base1 = (sy0 * p.src_w + sx1) * p.channels;
    } else if (gy + 1 < p.tile_h) {
        has1 = true;
        const int sx1 = map_coord(0, p.tile_x, p.src_w);
        const int sy1 = map_coord(gy + 1, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    }

    const int word_base = e0 >> 1;
    const int cstep_words = p.dst_cstep >> 1;
    for (int c = 0; c < p.channels; ++c) {
        const uint bits0 = packHalf2x16(vec2(src_data[base0 + c], 0.0));
        uint bits1 = 0u;
        if (has1) {
            bits1 = packHalf2x16(vec2(src_data[base1 + c], 0.0));
        }
        dst_data[c * cstep_words + word_base] = bits0 | (bits1 << 16);
    }
}
)";

inline constexpr const char* kHwcCropU8ToChwComp = R"(
#version 450

// HWC u8-as-u32-words crop -> CHW fp16-as-u32-words.
// 2D kernel over 2-element horizontal pairs: ((tile_w + 1) / 2, tile_h, 1).
layout (local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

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

int map_coord(int pos, int tile_off, int limit)
{
    int v = tile_off + pos;
    if (p.border_replicate != 0)
    {
        return clamp(v, 0, limit - 1);
    }
    v = abs(v);
    return (limit - 1) - abs(v - (limit - 1));
}

void main()
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    if (gy >= p.tile_h)
        return;

    const int odd_row = (p.tile_w & 1) & (gy & 1);
    const int x0 = gx * 2 + odd_row;
    if (x0 >= p.tile_w)
        return;

    const int e0 = gy * p.tile_w + x0;
    const int sx0 = map_coord(x0, p.tile_x, p.src_w);
    const int sy0 = map_coord(gy, p.tile_y, p.src_h);
    const int base0 = (sy0 * p.src_w + sx0) * p.channels;

    bool has1 = false;
    int base1 = 0;
    if (x0 + 1 < p.tile_w) {
        has1 = true;
        const int sx1 = map_coord(x0 + 1, p.tile_x, p.src_w);
        base1 = (sy0 * p.src_w + sx1) * p.channels;
    } else if (gy + 1 < p.tile_h) {
        has1 = true;
        const int sx1 = map_coord(0, p.tile_x, p.src_w);
        const int sy1 = map_coord(gy + 1, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    }

    const int word_base = e0 >> 1;
    const int cstep_words = p.dst_cstep >> 1;
    for (int c = 0; c < p.channels; ++c) {
        const int s0 = base0 + c;
        const uint b0 = (src_data[s0 >> 2] >> ((s0 & 3) * 8)) & 0xFFu;
        const uint bits0 = packHalf2x16(vec2(float(b0) * (1.0 / 255.0), 0.0));
        uint bits1 = 0u;
        if (has1) {
            const int s1 = base1 + c;
            const uint b1 = (src_data[s1 >> 2] >> ((s1 & 3) * 8)) & 0xFFu;
            bits1 = packHalf2x16(vec2(float(b1) * (1.0 / 255.0), 0.0));
        }
        dst_data[c * cstep_words + word_base] = bits0 | (bits1 << 16);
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
    if (total_bytes <= 0 || uint(q) * 4u >= uint(total_bytes)) {
        return;
    }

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
    if (p.total <= 0 || uint(q) * 4u >= uint(p.total)) {
        return;
    }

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

// Net tile output CHW fp16-as-u32-words -> fp32 accumulation.
// 2D clipped dispatch: (tile_w, clipped_h, 1), local_size = (16, 16, 1).
// Computes blend weight once per pixel, accumulates across all channels, and
// updates weight_data once.
layout (local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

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
    // Row-band accumulation support: dst buffers hold the output row window
    // starting at dst_row0; host pre-clips to [y_start, y_start + clipped_h)
    // inside the tile so straddling tiles do not launch wasted workgroups.
    int dst_row0;
    int y_start;
    int clipped_h;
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
    const int ly = int(gl_GlobalInvocationID.y);

    if (gx >= p.tile_w || ly >= p.clipped_h)
        return;

    const int gy = p.y_start + ly;
    const int out_px = p.out_x + gx;
    const int out_py = p.out_y + gy;
    if (out_px < 0 || out_px >= p.out_w || out_py < 0 || out_py >= p.out_h)
        return;

    const int src_x = p.src_offset_x + gx;
    const int src_y = p.src_offset_y + gy;
    if (src_x < 0 || src_x >= p.src_w || src_y < 0 || src_y >= p.src_h)
        return;

    const float wx = blend_weight(gx, p.tile_w, p.overlap, p.out_x, p.out_w);
    const float wy = blend_weight(gy, p.tile_h, p.overlap, p.out_y, p.out_h);
    const float w = wx * wy;

    const int src_xy_idx = src_y * p.src_w + src_x;
    const int dst_pixel = (out_py - p.dst_row0) * p.out_w + out_px;
    const int dst_base = dst_pixel * p.channels;
    for (int c = 0; c < p.channels; ++c) {
        const int src_idx = c * p.src_cstep + src_xy_idx;
        const uint bits = (src_idx & 1) == 0 ? (src_data[src_idx >> 1] & 0xFFFFu)
                                             : (src_data[src_idx >> 1] >> 16);
        dst_data[dst_base + c] += unpackHalf2x16(bits).x * w;
    }
    weight_data[dst_pixel] += w;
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
// For channels == 3 (dominant RGB path): each invocation processes 4 pixels ->
// 3 uint32 words (eliminates e / 3 division and 3x redundant weight loads).
// Dispatch: (total_pixels + 3) / 4 for channels == 3; otherwise
// (total_pixels * channels + 3) / 4.
//
// The sources stay readonly: adjacent invocations read the same weight, so
// clearing them here would race (a byte whose neighbour ran first quantizes
// against a zeroed weight). Slot reuse instead relies on dedicated clear
// submits/commands in the queue pipeline — never an in-command clear of these
// SSBOs after quantize.
layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };
layout (binding = 2) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
} p;

uint qbyte(float val, float w)
{
    const float v = clamp((val / w) * 255.0, 0.0, 255.0);
    return clamp(uint(floor(v + 0.5)), 0u, 255u);
}

void main()
{
    if (p.channels == 3) {
        const int g = int(gl_GlobalInvocationID.x);
        const int px0 = g * 4;
        if (px0 >= p.total_pixels) {
            return;
        }
        const int total_words = (p.total_pixels * 3 + 3) >> 2;
        const int wbase = g * 3;

        uint r0 = 0u, g0 = 0u, b0 = 0u;
        {
            const float w = weight_data[px0];
            if (w > 1e-6) {
                const int s = px0 * 3;
                r0 = qbyte(src_data[s + 0], w);
                g0 = qbyte(src_data[s + 1], w);
                b0 = qbyte(src_data[s + 2], w);
            }
        }

        uint r1 = 0u, g1 = 0u, b1 = 0u;
        const int px1 = px0 + 1;
        if (px1 < p.total_pixels) {
            const float w = weight_data[px1];
            if (w > 1e-6) {
                const int s = px1 * 3;
                r1 = qbyte(src_data[s + 0], w);
                g1 = qbyte(src_data[s + 1], w);
                b1 = qbyte(src_data[s + 2], w);
            }
        }

        uint r2 = 0u, g2 = 0u, b2 = 0u;
        const int px2 = px0 + 2;
        if (px2 < p.total_pixels) {
            const float w = weight_data[px2];
            if (w > 1e-6) {
                const int s = px2 * 3;
                r2 = qbyte(src_data[s + 0], w);
                g2 = qbyte(src_data[s + 1], w);
                b2 = qbyte(src_data[s + 2], w);
            }
        }

        uint r3 = 0u, g3 = 0u, b3 = 0u;
        const int px3 = px0 + 3;
        if (px3 < p.total_pixels) {
            const float w = weight_data[px3];
            if (w > 1e-6) {
                const int s = px3 * 3;
                r3 = qbyte(src_data[s + 0], w);
                g3 = qbyte(src_data[s + 1], w);
                b3 = qbyte(src_data[s + 2], w);
            }
        }

        dst_data[wbase + 0] = r0 | (g0 << 8) | (b0 << 16) | (r1 << 24);
        if (wbase + 1 < total_words) {
            dst_data[wbase + 1] = g1 | (b1 << 8) | (r2 << 16) | (g2 << 24);
        }
        if (wbase + 2 < total_words) {
            dst_data[wbase + 2] = b2 | (r3 << 8) | (g3 << 16) | (b3 << 24);
        }
        return;
    }

    const int q = int(gl_GlobalInvocationID.x);
    const int total_bytes = p.total_pixels * p.channels;
    if (total_bytes <= 0 || uint(q) * 4u >= uint(total_bytes)) {
        return;
    }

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
            b = qbyte(src_data[e], w);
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
// Two dispatch passes share one pipeline, selected by p.mode:
//   0 = chunked reduce: N_blocks = min(h, 32) 256-thread WGs per group sum
//                       (sum, sqsum) over contiguous row chunks [row_start,
//                       row_end) across all channels_g and write partials to
//                       stats_data[(g * n_blocks + block_id) * 2 + 0..1].
//   2 = fused finalize + normalize:
//                       each WG loads the group's N_blocks partial pairs,
//                       reduces them in shared memory to compute (mean, rstd),
//                       and normalizes its row chunk in place with per-channel
//                       weights hoisted outside the spatial loop.
// Whole-word write ownership is kept over absolute buffer elements, so words
// that straddle a chunk boundary (odd w) are still written exactly once — by
// the earlier chunk — with both lanes normalized identically (group stats do
// not depend on the row) and per-element channel weights.
inline constexpr const char* kGroupNormComp = R"(
#version 450

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer bottom_blob { uint bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uint top_data[]; };
layout (binding = 2) buffer stats_blob { float stats_data[]; };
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
    uint n_blocks;
} p;

shared float s_sum[256];
shared float s_sq[256];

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

void reduceShared(float s, float sq)
{
    const uint lid = gl_LocalInvocationID.x;
    s_sum[lid] = s;
    s_sq[lid] = sq;
    barrier();
    if (lid < 128u) { s_sum[lid] += s_sum[lid + 128u]; s_sq[lid] += s_sq[lid + 128u]; }
    barrier();
    if (lid < 64u)  { s_sum[lid] += s_sum[lid + 64u];  s_sq[lid] += s_sq[lid + 64u]; }
    barrier();
    if (lid < 32u)  { s_sum[lid] += s_sum[lid + 32u];  s_sq[lid] += s_sq[lid + 32u]; }
    barrier();
    if (lid < 16u)  { s_sum[lid] += s_sum[lid + 16u];  s_sq[lid] += s_sq[lid + 16u]; }
    barrier();
    if (lid < 8u)   { s_sum[lid] += s_sum[lid + 8u];   s_sq[lid] += s_sq[lid + 8u]; }
    barrier();
    if (lid < 4u)   { s_sum[lid] += s_sum[lid + 4u];   s_sq[lid] += s_sq[lid + 4u]; }
    barrier();
    if (lid < 2u)   { s_sum[lid] += s_sum[lid + 2u];   s_sq[lid] += s_sq[lid + 2u]; }
    barrier();
    if (lid < 1u)   { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
    barrier();
}

void main()
{
    const uint lid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint row_start   = (block_id * p.h) / p.n_blocks;
    const uint row_end     = ((block_id + 1u) * p.h) / p.n_blocks;
    const uint plane       = p.w * p.h;
    const uint block_begin = g * p.channels_g * p.cstep;

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint chunk_begin = block_begin + q * p.cstep + row_start * p.w;
            const uint chunk_end   = block_begin + q * p.cstep + row_end * p.w;
            for (uint e = chunk_begin + 2u * lid; e < chunk_end; e += 512u)
            {
                const float v0 = load_elem(e);
                s += v0;
                sq += v0 * v0;
                const uint e1 = e + 1u;
                if (e1 < chunk_end)
                {
                    const float v1 = load_elem(e1);
                    s += v1;
                    sq += v1 * v1;
                }
            }
        }
        reduceShared(s, sq);
        if (lid == 0u)
        {
            stats_data[(g * p.n_blocks + block_id) * 2u + 0u] = s_sum[0];
            stats_data[(g * p.n_blocks + block_id) * 2u + 1u] = s_sq[0];
        }
        return;
    }

    float mean;
    float rstd;
    if (p.n_blocks == 1u)
    {
        const float sum_g = stats_data[g * 2u + 0u];
        const float sq_g  = stats_data[g * 2u + 1u];
        mean = sum_g * p.inv_count;
        const float var = max(sq_g * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }
    else
    {
        if (lid < p.n_blocks)
        {
            s_sum[lid] = stats_data[(g * p.n_blocks + lid) * 2u + 0u];
            s_sq[lid]  = stats_data[(g * p.n_blocks + lid) * 2u + 1u];
        }
        else if (lid < 32u)
        {
            s_sum[lid] = 0.0;
            s_sq[lid]  = 0.0;
        }
        barrier();
        if (lid < 16u) { s_sum[lid] += s_sum[lid + 16u]; s_sq[lid] += s_sq[lid + 16u]; }
        barrier();
        if (lid < 8u)  { s_sum[lid] += s_sum[lid + 8u];  s_sq[lid] += s_sq[lid + 8u]; }
        barrier();
        if (lid < 4u)  { s_sum[lid] += s_sum[lid + 4u];  s_sq[lid] += s_sq[lid + 4u]; }
        barrier();
        if (lid < 2u)  { s_sum[lid] += s_sum[lid + 2u];  s_sq[lid] += s_sq[lid + 2u]; }
        barrier();
        if (lid < 1u)  { s_sum[0]   += s_sum[1];         s_sq[0]   += s_sq[1]; }
        barrier();
        mean = s_sum[0] * p.inv_count;
        const float var = max(s_sq[0] * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }

#if NCNN_fp16_storage
    if (p.h == 1u && (p.cstep & 1u) != 0u)
    {
        const uint group_end = block_begin + p.channels_g * p.cstep;
        const uint e_first = block_begin + (block_begin & 1u);
        for (uint e0 = e_first + 2u * lid; e0 < group_end; e0 += 512u)
        {
            const uint c0 = g * p.channels_g + (e0 - block_begin) / p.cstep;
            const float g0 = p.affine != 0u ? load_weight(c0) : 1.0;
            const float b0 = p.affine != 0u ? load_weight(p.channels + c0) : 0.0;
            const float n0 = (load_elem(e0) - mean) * (g0 * rstd) + b0;
            uint word = packHalf2x16(vec2(n0, 0.0));
            const uint e1 = e0 + 1u;
            if (e1 < group_end)
            {
                const uint c1 = g * p.channels_g + (e1 - block_begin) / p.cstep;
                const float g1 = p.affine != 0u ? load_weight(c1) : 1.0;
                const float b1 = p.affine != 0u ? load_weight(p.channels + c1) : 0.0;
                const float n1 = (load_elem(e1) - mean) * (g1 * rstd) + b1;
                word |= packHalf2x16(vec2(n1, 0.0)) << 16;
            }
            top_data[e0 >> 1] = word;
        }
        return;
    }
#endif

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c = g * p.channels_g + q;
        const float gamma_c = p.affine != 0u ? load_weight(c) : 1.0;
        const float beta_c = p.affine != 0u ? load_weight(p.channels + c) : 0.0;
        const float scale_c = gamma_c * rstd;

        const uint chan_begin  = c * p.cstep;
        const uint chan_end    = chan_begin + p.cstep;
        const uint chunk_begin = chan_begin + row_start * p.w;
        const uint chunk_end   = chan_begin + row_end * p.w;
#if NCNN_fp16_storage
        const uint e_first = chunk_begin + (chunk_begin & 1u);
        for (uint e0 = e_first + 2u * lid; e0 < chunk_end; e0 += 512u)
        {
            const float n0 = (load_elem(e0) - mean) * scale_c + beta_c;
            uint word = packHalf2x16(vec2(n0, 0.0));
            const uint e1 = e0 + 1u;
            const uint off1 = e1 - chan_begin;
            if (e1 < chan_end && off1 < plane)
            {
                const float n1 = (load_elem(e1) - mean) * scale_c + beta_c;
                word |= packHalf2x16(vec2(n1, 0.0)) << 16;
            }
            top_data[e0 >> 1] = word;
        }
#else
        for (uint e = chunk_begin + lid; e < chunk_end; e += 256u)
        {
            top_data[e] = floatBitsToUint((load_elem(e) - mean) * scale_c + beta_c);
        }
#endif
    }
}
)";

// GroupNorm over a CHW blob in elempack-4 storage (when channels_g % 4 == 0).
// Eliminates ncnn's pack/unpack dispatches around every GroupNorm layer.
// p.channels_g and p.channels are in pack4 units; weight_blob remains scalar
// (gamma[4*p.channels] ++ beta[4*p.channels]).
inline constexpr const char* kGroupNormPack4Comp = R"(
#version 450

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

#if NCNN_fp16_storage
layout (binding = 0) readonly buffer bottom_blob { uvec2 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uvec2 top_data[]; };
#else
layout (binding = 0) readonly buffer bottom_blob { vec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { vec4 top_data[]; };
#endif
layout (binding = 2) buffer stats_blob { float stats_data[]; };
layout (binding = 3) readonly buffer weight_blob { uint weight_data[]; };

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
    uint n_blocks;
} p;

shared float s_sum[256];
shared float s_sq[256];

vec4 load_elem4(uint e)
{
#if NCNN_fp16_storage
    const uvec2 w = bottom_data[e];
    return vec4(unpackHalf2x16(w.x), unpackHalf2x16(w.y));
#else
    return bottom_data[e];
#endif
}

void store_elem4(uint e, vec4 v)
{
#if NCNN_fp16_storage
    top_data[e] = uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw));
#else
    top_data[e] = v;
#endif
}

vec4 load_weight4(uint c4)
{
#if NCNN_fp16_storage
    return vec4(unpackHalf2x16(weight_data[2u * c4]),
                unpackHalf2x16(weight_data[2u * c4 + 1u]));
#else
    const uint base = 4u * c4;
    return vec4(uintBitsToFloat(weight_data[base + 0u]),
                uintBitsToFloat(weight_data[base + 1u]),
                uintBitsToFloat(weight_data[base + 2u]),
                uintBitsToFloat(weight_data[base + 3u]));
#endif
}

void reduceShared(float s, float sq)
{
    const uint lid = gl_LocalInvocationID.x;
    s_sum[lid] = s;
    s_sq[lid] = sq;
    barrier();
    if (lid < 128u) { s_sum[lid] += s_sum[lid + 128u]; s_sq[lid] += s_sq[lid + 128u]; }
    barrier();
    if (lid < 64u)  { s_sum[lid] += s_sum[lid + 64u];  s_sq[lid] += s_sq[lid + 64u]; }
    barrier();
    if (lid < 32u)  { s_sum[lid] += s_sum[lid + 32u];  s_sq[lid] += s_sq[lid + 32u]; }
    barrier();
    if (lid < 16u)  { s_sum[lid] += s_sum[lid + 16u];  s_sq[lid] += s_sq[lid + 16u]; }
    barrier();
    if (lid < 8u)   { s_sum[lid] += s_sum[lid + 8u];   s_sq[lid] += s_sq[lid + 8u]; }
    barrier();
    if (lid < 4u)   { s_sum[lid] += s_sum[lid + 4u];   s_sq[lid] += s_sq[lid + 4u]; }
    barrier();
    if (lid < 2u)   { s_sum[lid] += s_sum[lid + 2u];   s_sq[lid] += s_sq[lid + 2u]; }
    barrier();
    if (lid < 1u)   { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
    barrier();
}

void main()
{
    const uint lid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint row_start = (block_id * p.h) / p.n_blocks;
    const uint row_end   = ((block_id + 1u) * p.h) / p.n_blocks;

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint chunk_begin = (g * p.channels_g + q) * p.cstep + row_start * p.w;
            const uint chunk_end   = (g * p.channels_g + q) * p.cstep + row_end * p.w;
            for (uint e = chunk_begin + lid; e < chunk_end; e += 256u)
            {
                const vec4 v = load_elem4(e);
                s += v.x + v.y + v.z + v.w;
                sq += dot(v, v);
            }
        }
        reduceShared(s, sq);
        if (lid == 0u)
        {
            stats_data[(g * p.n_blocks + block_id) * 2u + 0u] = s_sum[0];
            stats_data[(g * p.n_blocks + block_id) * 2u + 1u] = s_sq[0];
        }
        return;
    }

    float mean;
    float rstd;
    if (p.n_blocks == 1u)
    {
        const float sum_g = stats_data[g * 2u + 0u];
        const float sq_g  = stats_data[g * 2u + 1u];
        mean = sum_g * p.inv_count;
        const float var = max(sq_g * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }
    else
    {
        if (lid < p.n_blocks)
        {
            s_sum[lid] = stats_data[(g * p.n_blocks + lid) * 2u + 0u];
            s_sq[lid]  = stats_data[(g * p.n_blocks + lid) * 2u + 1u];
        }
        else if (lid < 32u)
        {
            s_sum[lid] = 0.0;
            s_sq[lid]  = 0.0;
        }
        barrier();
        if (lid < 16u) { s_sum[lid] += s_sum[lid + 16u]; s_sq[lid] += s_sq[lid + 16u]; }
        barrier();
        if (lid < 8u)  { s_sum[lid] += s_sum[lid + 8u];  s_sq[lid] += s_sq[lid + 8u]; }
        barrier();
        if (lid < 4u)  { s_sum[lid] += s_sum[lid + 4u];  s_sq[lid] += s_sq[lid + 4u]; }
        barrier();
        if (lid < 2u)  { s_sum[lid] += s_sum[lid + 2u];  s_sq[lid] += s_sq[lid + 2u]; }
        barrier();
        if (lid < 1u)  { s_sum[0]   += s_sum[1];         s_sq[0]   += s_sq[1]; }
        barrier();
        mean = s_sum[0] * p.inv_count;
        const float var = max(s_sq[0] * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c4 = g * p.channels_g + q;
        const vec4 gamma4 = p.affine != 0u ? load_weight4(c4) : vec4(1.0);
        const vec4 beta4 = p.affine != 0u ? load_weight4(p.channels + c4) : vec4(0.0);
        const vec4 scale4 = gamma4 * rstd;
        const uint chunk_begin = c4 * p.cstep + row_start * p.w;
        const uint chunk_end   = c4 * p.cstep + row_end * p.w;
        for (uint e = chunk_begin + lid; e < chunk_end; e += 256u)
        {
            store_elem4(e, (load_elem4(e) - mean) * scale4 + beta4);
        }
    }
}
)";

// GroupNorm over a CHW blob in elempack-8 storage (when channels_g % 8 == 0).
// Processes pack8 tensors directly in place without convert_packing copies.
// p.channels_g and p.channels are in pack8 units; weight_blob remains scalar
// (gamma[8*p.channels] ++ beta[8*p.channels]).
inline constexpr const char* kGroupNormPack8Comp = R"(
#version 450

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

#if NCNN_fp16_storage
layout (binding = 0) readonly buffer bottom_blob { uvec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uvec4 top_data[]; };
#else
layout (binding = 0) readonly buffer bottom_blob { vec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { vec4 top_data[]; };
#endif
layout (binding = 2) buffer stats_blob { float stats_data[]; };
layout (binding = 3) readonly buffer weight_blob { uint weight_data[]; };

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
    uint n_blocks;
} p;

shared float s_sum[256];
shared float s_sq[256];

void load_elem8(uint e, out vec4 v0, out vec4 v1)
{
#if NCNN_fp16_storage
    const uvec4 w = bottom_data[e];
    v0 = vec4(unpackHalf2x16(w.x), unpackHalf2x16(w.y));
    v1 = vec4(unpackHalf2x16(w.z), unpackHalf2x16(w.w));
#else
    v0 = bottom_data[2u * e];
    v1 = bottom_data[2u * e + 1u];
#endif
}

void store_elem8(uint e, vec4 v0, vec4 v1)
{
#if NCNN_fp16_storage
    top_data[e] = uvec4(packHalf2x16(v0.xy), packHalf2x16(v0.zw),
                        packHalf2x16(v1.xy), packHalf2x16(v1.zw));
#else
    top_data[2u * e]      = v0;
    top_data[2u * e + 1u] = v1;
#endif
}

vec4 load_weight4(uint c4)
{
#if NCNN_fp16_storage
    return vec4(unpackHalf2x16(weight_data[2u * c4]),
                unpackHalf2x16(weight_data[2u * c4 + 1u]));
#else
    const uint base = 4u * c4;
    return vec4(uintBitsToFloat(weight_data[base + 0u]),
                uintBitsToFloat(weight_data[base + 1u]),
                uintBitsToFloat(weight_data[base + 2u]),
                uintBitsToFloat(weight_data[base + 3u]));
#endif
}

void reduceShared(float s, float sq)
{
    const uint lid = gl_LocalInvocationID.x;
    s_sum[lid] = s;
    s_sq[lid] = sq;
    barrier();
    if (lid < 128u) { s_sum[lid] += s_sum[lid + 128u]; s_sq[lid] += s_sq[lid + 128u]; }
    barrier();
    if (lid < 64u)  { s_sum[lid] += s_sum[lid + 64u];  s_sq[lid] += s_sq[lid + 64u]; }
    barrier();
    if (lid < 32u)  { s_sum[lid] += s_sum[lid + 32u];  s_sq[lid] += s_sq[lid + 32u]; }
    barrier();
    if (lid < 16u)  { s_sum[lid] += s_sum[lid + 16u];  s_sq[lid] += s_sq[lid + 16u]; }
    barrier();
    if (lid < 8u)   { s_sum[lid] += s_sum[lid + 8u];   s_sq[lid] += s_sq[lid + 8u]; }
    barrier();
    if (lid < 4u)   { s_sum[lid] += s_sum[lid + 4u];   s_sq[lid] += s_sq[lid + 4u]; }
    barrier();
    if (lid < 2u)   { s_sum[lid] += s_sum[lid + 2u];   s_sq[lid] += s_sq[lid + 2u]; }
    barrier();
    if (lid < 1u)   { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
    barrier();
}

void main()
{
    const uint lid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint row_start = (block_id * p.h) / p.n_blocks;
    const uint row_end   = ((block_id + 1u) * p.h) / p.n_blocks;

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint chunk_begin = (g * p.channels_g + q) * p.cstep + row_start * p.w;
            const uint chunk_end   = (g * p.channels_g + q) * p.cstep + row_end * p.w;
            for (uint e = chunk_begin + lid; e < chunk_end; e += 256u)
            {
                vec4 v0, v1;
                load_elem8(e, v0, v1);
                s += (v0.x + v0.y + v0.z + v0.w) + (v1.x + v1.y + v1.z + v1.w);
                sq += dot(v0, v0) + dot(v1, v1);
            }
        }
        reduceShared(s, sq);
        if (lid == 0u)
        {
            stats_data[(g * p.n_blocks + block_id) * 2u + 0u] = s_sum[0];
            stats_data[(g * p.n_blocks + block_id) * 2u + 1u] = s_sq[0];
        }
        return;
    }

    float mean;
    float rstd;
    if (p.n_blocks == 1u)
    {
        const float sum_g = stats_data[g * 2u + 0u];
        const float sq_g  = stats_data[g * 2u + 1u];
        mean = sum_g * p.inv_count;
        const float var = max(sq_g * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }
    else
    {
        if (lid < p.n_blocks)
        {
            s_sum[lid] = stats_data[(g * p.n_blocks + lid) * 2u + 0u];
            s_sq[lid]  = stats_data[(g * p.n_blocks + lid) * 2u + 1u];
        }
        else if (lid < 32u)
        {
            s_sum[lid] = 0.0;
            s_sq[lid]  = 0.0;
        }
        barrier();
        if (lid < 16u) { s_sum[lid] += s_sum[lid + 16u]; s_sq[lid] += s_sq[lid + 16u]; }
        barrier();
        if (lid < 8u)  { s_sum[lid] += s_sum[lid + 8u];  s_sq[lid] += s_sq[lid + 8u]; }
        barrier();
        if (lid < 4u)  { s_sum[lid] += s_sum[lid + 4u];  s_sq[lid] += s_sq[lid + 4u]; }
        barrier();
        if (lid < 2u)  { s_sum[lid] += s_sum[lid + 2u];  s_sq[lid] += s_sq[lid + 2u]; }
        barrier();
        if (lid < 1u)  { s_sum[0]   += s_sum[1];         s_sq[0]   += s_sq[1]; }
        barrier();
        mean = s_sum[0] * p.inv_count;
        const float var = max(s_sq[0] * p.inv_count - mean * mean, 0.0);
        rstd = inversesqrt(var + p.eps);
    }

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c8 = g * p.channels_g + q;
        const vec4 gamma0 = p.affine != 0u ? load_weight4(2u * c8) : vec4(1.0);
        const vec4 gamma1 = p.affine != 0u ? load_weight4(2u * c8 + 1u) : vec4(1.0);
        const vec4 beta0  = p.affine != 0u ? load_weight4(2u * (p.channels + c8)) : vec4(0.0);
        const vec4 beta1  = p.affine != 0u ? load_weight4(2u * (p.channels + c8) + 1u) : vec4(0.0);
        const vec4 scale0 = gamma0 * rstd;
        const vec4 scale1 = gamma1 * rstd;
        const uint chunk_begin = c8 * p.cstep + row_start * p.w;
        const uint chunk_end   = c8 * p.cstep + row_end * p.w;
        for (uint e = chunk_begin + lid; e < chunk_end; e += 256u)
        {
            vec4 v0, v1;
            load_elem8(e, v0, v1);
            store_elem8(e, (v0 - mean) * scale0 + beta0, (v1 - mean) * scale1 + beta1);
        }
    }
}
)";

// Unpacks an elempack-8 VkMat into elempack-4 (ncnn 20260526 ships only
// pack1<->pack4 Vulkan utility shaders, so unaligned GroupNorm pack8 inputs
// unpack via this shader before pack4 or vkdev->convert_packing(..., 1, ...)).
inline constexpr const char* kPack8To4Comp = R"(
#version 450

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

#if NCNN_fp16_storage
layout (binding = 0) readonly buffer src_blob { uvec4 src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uvec2 dst_data[]; };
#else
layout (binding = 0) readonly buffer src_blob { vec4 src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { vec4 dst_data[]; };
#endif

layout (push_constant) uniform parameter
{
    uint plane;
    uint src_cstep;
    uint dst_cstep;
    uint src_c;
} p;

void main()
{
    const uint idx = gl_GlobalInvocationID.x;
    const uint c8  = gl_GlobalInvocationID.y;
    if (idx >= p.plane || c8 >= p.src_c) return;

    const uint src_i = c8 * p.src_cstep + idx;
    const uint dst0  = (2u * c8) * p.dst_cstep + idx;
    const uint dst1  = (2u * c8 + 1u) * p.dst_cstep + idx;

#if NCNN_fp16_storage
    const uvec4 v = src_data[src_i];
    dst_data[dst0] = v.xy;
    dst_data[dst1] = v.zw;
#else
    dst_data[dst0] = src_data[2u * src_i];
    dst_data[dst1] = src_data[2u * src_i + 1u];
#endif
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
    GroupNormPack4 = 13,
    GroupNormPack8 = 14,
    Pack8To4 = 15,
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
    {CustomShader::GroupNormPack4, "group_norm_pack4", kGroupNormPack4Comp},
    {CustomShader::GroupNormPack8, "group_norm_pack8", kGroupNormPack8Comp},
    {CustomShader::Pack8To4, "pack8_to_4", kPack8To4Comp},
};

#endif // NCNN_VULKAN

} // namespace upix::detail
