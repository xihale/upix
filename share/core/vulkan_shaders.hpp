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
#include <cstddef>
#include <cstdint>
#include <limits>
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

// Defined in ncnn_engine.cpp. Staging retention cap in bytes, configured via
// UPIX_GPU_STAGING_BUDGET_MB (0 = always clear on VkAllocGuard exit; default
// 32 MB covers typical tile passes while clearing oversized full-frame passes).
size_t gpu_staging_retention_budget_from(const char* env_value_or_null);
size_t gpu_staging_retention_budget_bytes();
void reset_gpu_env_budget_caches();

// RAII wrapper that returns blob/staging allocators to their device on scope
// exit. Used by every Vulkan code path that acquires allocators for a tile pass.
struct VkAllocGuard {
    ncnn::VulkanDevice* dev = nullptr;
    ncnn::VkAllocator* blob = nullptr;
    ncnn::VkAllocator* staging = nullptr;
    size_t staging_pass_bytes = std::numeric_limits<size_t>::max();
    bool force_clear_staging = false;

    VkAllocGuard() = default;
    VkAllocGuard(ncnn::VulkanDevice* d, ncnn::VkAllocator* b, ncnn::VkAllocator* s,
                 size_t staging_bytes = std::numeric_limits<size_t>::max())
        : dev(d), blob(b), staging(s), staging_pass_bytes(staging_bytes) {
        if (dev != nullptr && blob != nullptr) {
            begin_budgeted_blob_pass(blob);
        }
    }
    VkAllocGuard(const VkAllocGuard&) = delete;
    VkAllocGuard& operator=(const VkAllocGuard&) = delete;
    VkAllocGuard(VkAllocGuard&&) = delete;
    VkAllocGuard& operator=(VkAllocGuard&&) = delete;

    bool will_retain_staging() const {
        if (staging == nullptr || force_clear_staging) {
            return false;
        }
        const size_t cap = gpu_staging_retention_budget_bytes();
        return cap > 0 && staging_pass_bytes <= cap;
    }

    ~VkAllocGuard() {
        if (dev != nullptr) {
            // Retain host-mapped coherent staging buffers across consecutive
            // tile passes when the pass stays within the configured retention
            // cap (UPIX_GPU_STAGING_BUDGET_MB). Oversized full-frame passes,
            // error exits (force_clear_staging), or cap == 0 clear immediately
            // so host RSS stays bounded; unload_model() clears any retained
            // staging buffers when the engine goes idle.
            if (staging && !will_retain_staging()) {
                staging->clear();
            }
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

// HWC fp32 -> CHW fp16-as-u32-words.
// Dispatch: 1D over ((w * h + 1) / 2, 1, 1), local_size = (256, 1, 1).
// For RGB (channels == 3) with even cstep: uses 6 KiB workgroup shared memory
// (512 RGB pixels) to perform coalesced HWC loads and coalesced per-plane fp16
// stores without 3x input re-reads. Fallback loops over channels for other
// channel counts or odd cstep.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

shared float s_rgb[1536];

void main()
{
    const int plane = p.w * p.h;
    const int q = int(gl_GlobalInvocationID.x);
    const int e0 = q * 2;

    if (p.channels == 3 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_px_base = int(gl_WorkGroupID.x) * 512;
        const int src_wg_base = wg_px_base * 3;
        const int total_floats = plane * 3;

        for (int i = 0; i < 6; ++i) {
            const int s_idx = i * 256 + lid;
            const int g_idx = src_wg_base + s_idx;
            s_rgb[s_idx] = (g_idx < total_floats) ? src_data[g_idx] : 0.0;
        }

        barrier();

        if (e0 < plane) {
            const int s_base = lid * 6;
            const int cstep_words = p.cstep >> 1;
            dst_data[q] = packHalf2x16(vec2(s_rgb[s_base + 0], s_rgb[s_base + 3]));
            dst_data[cstep_words + q] = packHalf2x16(vec2(s_rgb[s_base + 1], s_rgb[s_base + 4]));
            dst_data[2 * cstep_words + q] = packHalf2x16(vec2(s_rgb[s_base + 2], s_rgb[s_base + 5]));
        }
        return;
    }

    if (plane <= 0 || e0 >= plane) {
        return;
    }

    const int e1 = e0 + 1;
    const bool has1 = (e1 < plane);
    const int cstep_words = p.cstep >> 1;
    for (int c = 0; c < p.channels; ++c) {
        const float v0 = src_data[e0 * p.channels + c];
        const float v1 = has1 ? src_data[e1 * p.channels + c] : 0.0;
        dst_data[c * cstep_words + q] = packHalf2x16(vec2(v0, v1));
    }
}
)";

inline constexpr const char* kHwcU8ToChwComp = R"(
#version 450

// HWC u8-as-u32-words -> CHW fp16-as-u32-words.
// For RGB (channels == 3): each invocation reads 3 contiguous uint32 words
// (4 RGB pixels) and writes up to 2 fp16 words per channel plane.
// Dispatch: 1D over ((w * h + 3) / 4, 1, 1) for channels == 3;
//           1D over ((w * h + 1) / 2, 1, 1) otherwise.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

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
    const int plane = p.w * p.h;
    if (plane <= 0) {
        return;
    }

    const int cstep_words = p.cstep >> 1;
    const float inv255 = 1.0 / 255.0;

    if (p.channels == 3) {
        const int g = int(gl_GlobalInvocationID.x);
        const int px0 = g * 4;
        if (px0 >= plane) {
            return;
        }

        const int total_words = (plane * 3 + 3) >> 2;
        const int wbase = g * 3;
        const uint w0 = src_data[wbase + 0];
        const uint w1 = (wbase + 1 < total_words) ? src_data[wbase + 1] : 0u;
        const uint w2 = (wbase + 2 < total_words) ? src_data[wbase + 2] : 0u;

        const bool has1 = (px0 + 1 < plane);
        const bool has2 = (px0 + 2 < plane);
        const bool has3 = (px0 + 3 < plane);

        const float r0 = float(w0 & 0xFFu) * inv255;
        const float g0 = float((w0 >> 8) & 0xFFu) * inv255;
        const float b0 = float((w0 >> 16) & 0xFFu) * inv255;

        const float r1 = has1 ? float((w0 >> 24) & 0xFFu) * inv255 : 0.0;
        const float g1 = has1 ? float(w1 & 0xFFu) * inv255 : 0.0;
        const float b1 = has1 ? float((w1 >> 8) & 0xFFu) * inv255 : 0.0;

        const int q0 = g * 2;
        dst_data[q0] = packHalf2x16(vec2(r0, r1));
        dst_data[cstep_words + q0] = packHalf2x16(vec2(g0, g1));
        dst_data[2 * cstep_words + q0] = packHalf2x16(vec2(b0, b1));

        if (has2) {
            const float r2 = float((w1 >> 16) & 0xFFu) * inv255;
            const float g2 = float((w1 >> 24) & 0xFFu) * inv255;
            const float b2 = float(w2 & 0xFFu) * inv255;

            const float r3 = has3 ? float((w2 >> 8) & 0xFFu) * inv255 : 0.0;
            const float g3 = has3 ? float((w2 >> 16) & 0xFFu) * inv255 : 0.0;
            const float b3 = has3 ? float((w2 >> 24) & 0xFFu) * inv255 : 0.0;

            const int q1 = q0 + 1;
            dst_data[q1] = packHalf2x16(vec2(r2, r3));
            dst_data[cstep_words + q1] = packHalf2x16(vec2(g2, g3));
            dst_data[2 * cstep_words + q1] = packHalf2x16(vec2(b2, b3));
        }
        return;
    }

    const int q = int(gl_GlobalInvocationID.x);
    const int e0 = q * 2;
    if (e0 >= plane) {
        return;
    }

    const int e1 = e0 + 1;
    const bool has1 = (e1 < plane);
    for (int c = 0; c < p.channels; ++c) {
        const int s0 = e0 * p.channels + c;
        const uint b0 = (src_data[s0 >> 2] >> ((s0 & 3) * 8)) & 0xFFu;
        const float v0 = float(b0) * inv255;

        float v1 = 0.0;
        if (has1) {
            const int s1 = e1 * p.channels + c;
            const uint b1 = (src_data[s1 >> 2] >> ((s1 & 3) * 8)) & 0xFFu;
            v1 = float(b1) * inv255;
        }

        dst_data[c * cstep_words + q] = packHalf2x16(vec2(v0, v1));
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
layout (local_size_x = 32, local_size_y = 8, local_size_z = 1) in;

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
    int transform_id;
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

ivec2 inv_dihedral(int dx, int dy, int w, int h, int t)
{
    if (t == 0) return ivec2(dx, dy);
    if (t == 1) return ivec2(dy, h - 1 - dx);
    if (t == 2) return ivec2(w - 1 - dx, h - 1 - dy);
    if (t == 3) return ivec2(w - 1 - dy, dx);
    if (t == 4) return ivec2(w - 1 - dx, dy);
    if (t == 5) return ivec2(w - 1 - dy, h - 1 - dx);
    if (t == 6) return ivec2(dx, h - 1 - dy);
    return ivec2(dy, dx);
}

shared float crop_tile[32][33];

void main()
{
    const bool swap_wh = (p.transform_id & 1) != 0;
    const int dst_w = swap_wh ? p.tile_h : p.tile_w;
    const int dst_h = swap_wh ? p.tile_w : p.tile_h;
    const int cstep_words = p.dst_cstep >> 1;

    if (swap_wh && (dst_w & 1) == 0 && p.channels <= 4) {
        const int lx = int(gl_LocalInvocationID.x);
        const int ly = int(gl_LocalInvocationID.y);
        const int dx_base = int(gl_WorkGroupID.x) * 32;
        const int dy_base = int(gl_WorkGroupID.y) * 32;
        const bool flip_tx = (p.transform_id == 3 || p.transform_id == 5);
        const bool flip_ty = (p.transform_id == 1 || p.transform_id == 5);
        const int dy_local_in = flip_tx ? (31 - lx) : lx;
        const int dy_in = dy_base + dy_local_in;
        const int tx_in = flip_tx ? (p.tile_w - 1 - dy_in) : dy_in;
        const int sx_in = map_coord(tx_in, p.tile_x, p.src_w);
        const int pair_x = lx & 15;
        const int dy_half = lx >> 4;

        for (int c = 0; c < p.channels; ++c) {
            for (int i = 0; i < 32; i += 8) {
                const int dx_local = ly + i;
                const int dx = dx_base + dx_local;
                if (dx < dst_w && dy_in < dst_h) {
                    const int ty = flip_ty ? (p.tile_h - 1 - dx) : dx;
                    const int sy = map_coord(ty, p.tile_y, p.src_h);
                    crop_tile[dy_local_in][dx_local] =
                        src_data[(sy * p.src_w + sx_in) * p.channels + c];
                }
            }
            barrier();

            for (int i = 0; i < 32; i += 16) {
                const int dy_local = i + ly * 2 + dy_half;
                const int dy = dy_base + dy_local;
                const int dx0 = dx_base + pair_x * 2;
                if (dy < dst_h && dx0 < dst_w) {
                    const float v0 = crop_tile[dy_local][pair_x * 2];
                    const float v1 = crop_tile[dy_local][pair_x * 2 + 1];
                    const int word_base = (dy * dst_w + dx0) >> 1;
                    dst_data[c * cstep_words + word_base] = packHalf2x16(vec2(v0, v1));
                }
            }
            barrier();
        }
        return;
    }

    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    if (gy >= dst_h)
        return;

    const int odd_row = (dst_w & 1) & (gy & 1);
    const int x0 = gx * 2 + odd_row;
    if (x0 >= dst_w)
        return;

    const int e0 = gy * dst_w + x0;
    const ivec2 t0 = inv_dihedral(x0, gy, p.tile_w, p.tile_h, p.transform_id);
    const int sx0 = map_coord(t0.x, p.tile_x, p.src_w);
    const int sy0 = map_coord(t0.y, p.tile_y, p.src_h);
    const int base0 = (sy0 * p.src_w + sx0) * p.channels;

    bool has1 = false;
    int base1 = 0;
    if (x0 + 1 < dst_w) {
        has1 = true;
        const ivec2 t1 = inv_dihedral(x0 + 1, gy, p.tile_w, p.tile_h, p.transform_id);
        const int sx1 = map_coord(t1.x, p.tile_x, p.src_w);
        const int sy1 = map_coord(t1.y, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    } else if (gy + 1 < dst_h) {
        has1 = true;
        const ivec2 t1 = inv_dihedral(0, gy + 1, p.tile_w, p.tile_h, p.transform_id);
        const int sx1 = map_coord(t1.x, p.tile_x, p.src_w);
        const int sy1 = map_coord(t1.y, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    }

    const int word_base = e0 >> 1;
    for (int c = 0; c < p.channels; ++c) {
        const float v0 = src_data[base0 + c];
        const float v1 = has1 ? src_data[base1 + c] : 0.0;
        dst_data[c * cstep_words + word_base] = packHalf2x16(vec2(v0, v1));
    }
}
)";

inline constexpr const char* kHwcCropU8ToChwComp = R"(
#version 450

// HWC u8-as-u32-words crop -> CHW fp16-as-u32-words.
// 2D kernel over 2-element horizontal pairs: ((tile_w + 1) / 2, tile_h, 1).
layout (local_size_x = 32, local_size_y = 8, local_size_z = 1) in;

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
    int transform_id;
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

ivec2 inv_dihedral(int dx, int dy, int w, int h, int t)
{
    if (t == 0) return ivec2(dx, dy);
    if (t == 1) return ivec2(dy, h - 1 - dx);
    if (t == 2) return ivec2(w - 1 - dx, h - 1 - dy);
    if (t == 3) return ivec2(w - 1 - dy, dx);
    if (t == 4) return ivec2(w - 1 - dx, dy);
    if (t == 5) return ivec2(w - 1 - dy, h - 1 - dx);
    if (t == 6) return ivec2(dx, h - 1 - dy);
    return ivec2(dy, dx);
}

shared uint crop_u8_tile[32][33];

void main()
{
    const bool swap_wh = (p.transform_id & 1) != 0;
    const int dst_w = swap_wh ? p.tile_h : p.tile_w;
    const int dst_h = swap_wh ? p.tile_w : p.tile_h;
    const int cstep_words = p.dst_cstep >> 1;
    const float inv255 = 1.0 / 255.0;

    if (swap_wh && (dst_w & 1) == 0 && p.channels <= 4) {
        const int lx = int(gl_LocalInvocationID.x);
        const int ly = int(gl_LocalInvocationID.y);
        const int dx_base = int(gl_WorkGroupID.x) * 32;
        const int dy_base = int(gl_WorkGroupID.y) * 32;
        const bool flip_tx = (p.transform_id == 3 || p.transform_id == 5);
        const bool flip_ty = (p.transform_id == 1 || p.transform_id == 5);
        const int dy_local_in = flip_tx ? (31 - lx) : lx;
        const int dy_in = dy_base + dy_local_in;
        const int tx_in = flip_tx ? (p.tile_w - 1 - dy_in) : dy_in;
        const int sx_in = map_coord(tx_in, p.tile_x, p.src_w);

        for (int i = 0; i < 32; i += 8) {
            const int dx_local = ly + i;
            const int dx = dx_base + dx_local;
            if (dx < dst_w && dy_in < dst_h) {
                const int ty = flip_ty ? (p.tile_h - 1 - dx) : dx;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int base = (sy * p.src_w + sx_in) * p.channels;
                uint packed = 0u;
                for (int c = 0; c < p.channels; ++c) {
                    const int s = base + c;
                    const uint b = (src_data[s >> 2] >> ((s & 3) * 8)) & 0xFFu;
                    packed |= (b << (c * 8));
                }
                crop_u8_tile[dy_local_in][dx_local] = packed;
            }
        }
        barrier();

        const int pair_x = lx & 15;
        const int dy_half = lx >> 4;
        for (int i = 0; i < 32; i += 16) {
            const int dy_local = i + ly * 2 + dy_half;
            const int dy = dy_base + dy_local;
            const int dx0 = dx_base + pair_x * 2;
            if (dy < dst_h && dx0 < dst_w) {
                const uint p0 = crop_u8_tile[dy_local][pair_x * 2];
                const uint p1 = crop_u8_tile[dy_local][pair_x * 2 + 1];
                const int word_base = (dy * dst_w + dx0) >> 1;
                for (int c = 0; c < p.channels; ++c) {
                    const float v0 = float((p0 >> (c * 8)) & 0xFFu) * inv255;
                    const float v1 = float((p1 >> (c * 8)) & 0xFFu) * inv255;
                    dst_data[c * cstep_words + word_base] = packHalf2x16(vec2(v0, v1));
                }
            }
        }
        return;
    }

    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    if (gy >= dst_h)
        return;

    const int odd_row = (dst_w & 1) & (gy & 1);
    const int x0 = gx * 2 + odd_row;
    if (x0 >= dst_w)
        return;

    const int e0 = gy * dst_w + x0;
    const ivec2 t0 = inv_dihedral(x0, gy, p.tile_w, p.tile_h, p.transform_id);
    const int sx0 = map_coord(t0.x, p.tile_x, p.src_w);
    const int sy0 = map_coord(t0.y, p.tile_y, p.src_h);
    const int base0 = (sy0 * p.src_w + sx0) * p.channels;

    bool has1 = false;
    int base1 = 0;
    if (x0 + 1 < dst_w) {
        has1 = true;
        const ivec2 t1 = inv_dihedral(x0 + 1, gy, p.tile_w, p.tile_h, p.transform_id);
        const int sx1 = map_coord(t1.x, p.tile_x, p.src_w);
        const int sy1 = map_coord(t1.y, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    } else if (gy + 1 < dst_h) {
        has1 = true;
        const ivec2 t1 = inv_dihedral(0, gy + 1, p.tile_w, p.tile_h, p.transform_id);
        const int sx1 = map_coord(t1.x, p.tile_x, p.src_w);
        const int sy1 = map_coord(t1.y, p.tile_y, p.src_h);
        base1 = (sy1 * p.src_w + sx1) * p.channels;
    }

    const int word_base = e0 >> 1;
    if (has1 && p.channels == 3 && base1 == base0 + 3) {
        const int widx = base0 >> 2;
        const int align = base0 & 3;
        const uint w0 = src_data[widx];
        const uint w1 = src_data[widx + 1];
        uint lo = 0u;
        uint hi = 0u;
        if (align == 0) {
            lo = w0;
            hi = w1;
        } else if (align == 1) {
            lo = (w0 >> 8) | (w1 << 24);
            hi = w1 >> 8;
        } else if (align == 2) {
            lo = (w0 >> 16) | (w1 << 16);
            hi = w1 >> 16;
        } else {
            const uint w2 = src_data[widx + 2];
            lo = (w0 >> 24) | (w1 << 8);
            hi = (w1 >> 24) | (w2 << 8);
        }
        const float r0 = float(lo & 0xFFu) * inv255;
        const float g0 = float((lo >> 8) & 0xFFu) * inv255;
        const float b0 = float((lo >> 16) & 0xFFu) * inv255;
        const float r1 = float((lo >> 24) & 0xFFu) * inv255;
        const float g1 = float(hi & 0xFFu) * inv255;
        const float b1 = float((hi >> 8) & 0xFFu) * inv255;
        dst_data[word_base] = packHalf2x16(vec2(r0, r1));
        dst_data[cstep_words + word_base] = packHalf2x16(vec2(g0, g1));
        dst_data[2 * cstep_words + word_base] = packHalf2x16(vec2(b0, b1));
    } else {
        for (int c = 0; c < p.channels; ++c) {
            const int s0 = base0 + c;
            const uint b0 = (src_data[s0 >> 2] >> ((s0 & 3) * 8)) & 0xFFu;
            const float v0 = float(b0) * inv255;
            float v1 = 0.0;
            if (has1) {
                const int s1 = base1 + c;
                const uint b1 = (src_data[s1 >> 2] >> ((s1 & 3) * 8)) & 0xFFu;
                v1 = float(b1) * inv255;
            }
            dst_data[c * cstep_words + word_base] = packHalf2x16(vec2(v0, v1));
        }
    }
}
)";

inline constexpr const char* kChwToHwcComp = R"(
#version 450

// CHW fp16-as-u32-words -> HWC fp32.
// Dispatch: 1D over ((w * h + 1) / 2, 1, 1), local_size = (256, 1, 1).
// For RGB (channels == 3) with even cstep: unpacks 1 fp16 pair per channel into
// 6 KiB workgroup shared memory (512 RGB pixels), synchronizes, and performs
// coalesced HWC float stores. Fallback handles other channel counts or odd cstep.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { float dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

shared float s_rgb[1536];

float load_half(int e)
{
    const uint word = src_data[e >> 1];
    return (e & 1) == 0 ? unpackHalf2x16(word).x : unpackHalf2x16(word).y;
}

void main()
{
    const int plane = p.w * p.h;
    const int q = int(gl_GlobalInvocationID.x);
    const int e0 = q * 2;

    if (p.channels == 3 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        if (e0 < plane) {
            const int cstep_words = p.cstep >> 1;
            const vec2 r = unpackHalf2x16(src_data[q]);
            const vec2 g = unpackHalf2x16(src_data[cstep_words + q]);
            const vec2 b = unpackHalf2x16(src_data[2 * cstep_words + q]);
            const int s_base = lid * 6;
            s_rgb[s_base + 0] = r.x;
            s_rgb[s_base + 1] = g.x;
            s_rgb[s_base + 2] = b.x;
            s_rgb[s_base + 3] = r.y;
            s_rgb[s_base + 4] = g.y;
            s_rgb[s_base + 5] = b.y;
        }

        barrier();

        const int wg_px_base = int(gl_WorkGroupID.x) * 512;
        const int dst_wg_base = wg_px_base * 3;
        const int total_floats = plane * 3;
        for (int i = 0; i < 6; ++i) {
            const int s_idx = i * 256 + lid;
            const int g_idx = dst_wg_base + s_idx;
            if (g_idx < total_floats) {
                dst_data[g_idx] = s_rgb[s_idx];
            }
        }
        return;
    }

    if (plane <= 0 || e0 >= plane) {
        return;
    }

    const bool has1 = (e0 + 1 < plane);
    const int dst_base0 = e0 * p.channels;

    if ((p.cstep & 1) == 0) {
        const int cstep_words = p.cstep >> 1;
        const int dst_base1 = dst_base0 + p.channels;
        for (int c = 0; c < p.channels; ++c) {
            const vec2 v = unpackHalf2x16(src_data[c * cstep_words + q]);
            dst_data[dst_base0 + c] = v.x;
            if (has1) {
                dst_data[dst_base1 + c] = v.y;
            }
        }
    } else {
        for (int c = 0; c < p.channels; ++c) {
            dst_data[dst_base0 + c] = load_half(c * p.cstep + e0);
        }
        if (has1) {
            const int e1 = e0 + 1;
            const int dst_base1 = dst_base0 + p.channels;
            for (int c = 0; c < p.channels; ++c) {
                dst_data[dst_base1 + c] = load_half(c * p.cstep + e1);
            }
        }
    }
}
)";

inline constexpr const char* kChwToHwcU8Comp = R"(
#version 450

// CHW fp16-as-u32-words -> HWC u8-as-u32-words.
// For RGB (channels == 3): each invocation reads up to 2 fp16 words per channel
// plane (4 RGB pixels) and packs 3 contiguous uint32 output words without
// integer division.
// Dispatch: 1D over ((w * h + 3) / 4, 1, 1) for channels == 3;
//           1D over ((w * h * channels + 3) / 4, 1, 1) otherwise.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int channels;
    int cstep;
} p;

uint qbyte(float val)
{
    const float v = clamp(val * 255.0, 0.0, 255.0);
    return clamp(uint(floor(v + 0.5)), 0u, 255u);
}

float load_half(int e)
{
    const uint word = src_data[e >> 1];
    return (e & 1) == 0 ? unpackHalf2x16(word).x : unpackHalf2x16(word).y;
}

void main()
{
    const int plane = p.w * p.h;
    if (plane <= 0) {
        return;
    }

    if (p.channels == 3) {
        const int g = int(gl_GlobalInvocationID.x);
        const int px0 = g * 4;
        if (px0 >= plane) {
            return;
        }

        const int total_words = (plane * 3 + 3) >> 2;
        const int wbase = g * 3;
        const bool has1 = (px0 + 1 < plane);
        const bool has2 = (px0 + 2 < plane);
        const bool has3 = (px0 + 3 < plane);

        uint r0 = 0u, g0 = 0u, b0 = 0u;
        uint r1 = 0u, g1 = 0u, b1 = 0u;
        uint r2 = 0u, g2 = 0u, b2 = 0u;
        uint r3 = 0u, g3 = 0u, b3 = 0u;

        if ((p.cstep & 1) == 0) {
            const int cstep_words = p.cstep >> 1;
            const int q0 = g * 2;
            const vec2 r01 = unpackHalf2x16(src_data[q0]);
            const vec2 g01 = unpackHalf2x16(src_data[cstep_words + q0]);
            const vec2 b01 = unpackHalf2x16(src_data[2 * cstep_words + q0]);
            r0 = qbyte(r01.x);
            g0 = qbyte(g01.x);
            b0 = qbyte(b01.x);
            if (has1) {
                r1 = qbyte(r01.y);
                g1 = qbyte(g01.y);
                b1 = qbyte(b01.y);
            }
            if (has2) {
                const int q1 = q0 + 1;
                const vec2 r23 = unpackHalf2x16(src_data[q1]);
                const vec2 g23 = unpackHalf2x16(src_data[cstep_words + q1]);
                const vec2 b23 = unpackHalf2x16(src_data[2 * cstep_words + q1]);
                r2 = qbyte(r23.x);
                g2 = qbyte(g23.x);
                b2 = qbyte(b23.x);
                if (has3) {
                    r3 = qbyte(r23.y);
                    g3 = qbyte(g23.y);
                    b3 = qbyte(b23.y);
                }
            }
        } else {
            r0 = qbyte(load_half(px0));
            g0 = qbyte(load_half(p.cstep + px0));
            b0 = qbyte(load_half(2 * p.cstep + px0));
            if (has1) {
                r1 = qbyte(load_half(px0 + 1));
                g1 = qbyte(load_half(p.cstep + px0 + 1));
                b1 = qbyte(load_half(2 * p.cstep + px0 + 1));
            }
            if (has2) {
                r2 = qbyte(load_half(px0 + 2));
                g2 = qbyte(load_half(p.cstep + px0 + 2));
                b2 = qbyte(load_half(2 * p.cstep + px0 + 2));
            }
            if (has3) {
                r3 = qbyte(load_half(px0 + 3));
                g3 = qbyte(load_half(p.cstep + px0 + 3));
                b3 = qbyte(load_half(2 * p.cstep + px0 + 3));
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
    const int total_bytes = plane * p.channels;
    if (total_bytes <= 0 || uint(q) * 4u >= uint(total_bytes)) {
        return;
    }

    const int e0 = q * 4;
    int px = e0 / p.channels;
    int c = e0 - px * p.channels;
    uint word = 0u;
    for (int j = 0; j < 4; ++j) {
        if (e0 + j >= total_bytes) {
            break;
        }
        const int src_idx = c * p.cstep + px;
        word |= qbyte(load_half(src_idx)) << (j * 8);
        ++c;
        if (c == p.channels) {
            c = 0;
            ++px;
        }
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

// Fused accumulator + weight zeroing kernel. Clears up to 4 floats of each
// buffer per invocation in a single compute dispatch.
layout (binding = 0) writeonly buffer acc_blob { float acc_data[]; };
layout (binding = 1) writeonly buffer weight_blob { float weight_data[]; };

layout (push_constant) uniform parameter
{
    int acc_total;
    int weight_total;
} p;

void main()
{
    const int base = int(gl_GlobalInvocationID.x) * 4;
    if (base < p.acc_total) {
        acc_data[base] = 0.0;
        if (base + 1 < p.acc_total) acc_data[base + 1] = 0.0;
        if (base + 2 < p.acc_total) acc_data[base + 2] = 0.0;
        if (base + 3 < p.acc_total) acc_data[base + 3] = 0.0;
    }
    if (base < p.weight_total) {
        weight_data[base] = 0.0;
        if (base + 1 < p.weight_total) weight_data[base + 1] = 0.0;
        if (base + 2 < p.weight_total) weight_data[base + 2] = 0.0;
        if (base + 3 < p.weight_total) weight_data[base + 3] = 0.0;
    }
}
)";

inline constexpr const char* kBlendTileComp = R"(
#version 450

// Net tile output CHW fp16-as-u32-words -> fp32 accumulation.
// 2D clipped pair dispatch: ((tile_w + 1) / 2, clipped_h, 1),
// local_size = (32, 8, 1). Processes two horizontal pixels per invocation so
// aligned packed fp16 words load once via unpackHalf2x16, and accumulates
// across all channels and weight_data once per pixel.
layout (local_size_x = 32, local_size_y = 8, local_size_z = 1) in;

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
    int transform_id;
    float weight_scale;
} p;

ivec2 fwd_dihedral(int x, int y, int w, int h, int t)
{
    if (t == 0) return ivec2(x, y);
    if (t == 1) return ivec2(h - 1 - y, x);
    if (t == 2) return ivec2(w - 1 - x, h - 1 - y);
    if (t == 3) return ivec2(y, w - 1 - x);
    if (t == 4) return ivec2(w - 1 - x, y);
    if (t == 5) return ivec2(h - 1 - y, w - 1 - x);
    if (t == 6) return ivec2(x, h - 1 - y);
    return ivec2(y, x);
}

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
    const int pair_x = int(gl_GlobalInvocationID.x);
    const int ly = int(gl_GlobalInvocationID.y);
    const int gx0 = pair_x * 2;

    if (gx0 >= p.tile_w || ly >= p.clipped_h)
        return;

    const int gy = p.y_start + ly;
    const int out_py = p.out_y + gy;
    const int src_y = p.src_offset_y + gy;
    if (out_py < 0 || out_py >= p.out_h || src_y < 0 || src_y >= p.src_h)
        return;

    const int gx1 = gx0 + 1;
    const int out_px0 = p.out_x + gx0;
    const int out_px1 = p.out_x + gx1;
    const int src_x0 = p.src_offset_x + gx0;
    const int src_x1 = p.src_offset_x + gx1;

    const bool valid0 = (out_px0 >= 0 && out_px0 < p.out_w && src_x0 >= 0 && src_x0 < p.src_w);
    const bool valid1 = (gx1 < p.tile_w && out_px1 >= 0 && out_px1 < p.out_w && src_x1 >= 0 && src_x1 < p.src_w);
    if (!valid0 && !valid1)
        return;

    const float wy = blend_weight(gy, p.tile_h, p.overlap, p.out_y, p.out_h) * p.weight_scale;
    const float w0 = valid0 ? blend_weight(gx0, p.tile_w, p.overlap, p.out_x, p.out_w) * wy : 0.0;
    const float w1 = valid1 ? blend_weight(gx1, p.tile_w, p.overlap, p.out_x, p.out_w) * wy : 0.0;

    const int src_row_w = ((p.transform_id & 1) != 0) ? p.src_h : p.src_w;
    int src_xy0 = 0;
    if (valid0) {
        const ivec2 tf0 = fwd_dihedral(src_x0, src_y, p.src_w, p.src_h, p.transform_id);
        src_xy0 = tf0.y * src_row_w + tf0.x;
    }
    int src_xy1 = 0;
    if (valid1) {
        const ivec2 tf1 = fwd_dihedral(src_x1, src_y, p.src_w, p.src_h, p.transform_id);
        src_xy1 = tf1.y * src_row_w + tf1.x;
    }

    const int dst_row_base = (out_py - p.dst_row0) * p.out_w;
    const int dst_pixel0 = dst_row_base + out_px0;
    const int dst_pixel1 = dst_row_base + out_px1;
    const int dst_base0 = dst_pixel0 * p.channels;
    const int dst_base1 = dst_pixel1 * p.channels;

    if (valid0 && valid1 && (src_xy1 == src_xy0 + 1) && ((src_xy0 & 1) == 0) && ((p.src_cstep & 1) == 0)) {
        const int word_xy = src_xy0 >> 1;
        const int cstep_words = p.src_cstep >> 1;
        for (int c = 0; c < p.channels; ++c) {
            const vec2 v = unpackHalf2x16(src_data[c * cstep_words + word_xy]);
            dst_data[dst_base0 + c] += v.x * w0;
            dst_data[dst_base1 + c] += v.y * w1;
        }
    } else if (valid0 && valid1 && (src_xy1 == src_xy0 - 1) && ((src_xy1 & 1) == 0) && ((p.src_cstep & 1) == 0)) {
        const int word_xy = src_xy1 >> 1;
        const int cstep_words = p.src_cstep >> 1;
        for (int c = 0; c < p.channels; ++c) {
            const vec2 v = unpackHalf2x16(src_data[c * cstep_words + word_xy]);
            dst_data[dst_base0 + c] += v.y * w0;
            dst_data[dst_base1 + c] += v.x * w1;
        }
    } else {
        for (int c = 0; c < p.channels; ++c) {
            if (valid0) {
                const int idx0 = c * p.src_cstep + src_xy0;
                const uint word0 = src_data[idx0 >> 1];
                const float v0 = (idx0 & 1) == 0 ? unpackHalf2x16(word0).x : unpackHalf2x16(word0).y;
                dst_data[dst_base0 + c] += v0 * w0;
            }
            if (valid1) {
                const int idx1 = c * p.src_cstep + src_xy1;
                const uint word1 = src_data[idx1 >> 1];
                const float v1 = (idx1 & 1) == 0 ? unpackHalf2x16(word1).x : unpackHalf2x16(word1).y;
                dst_data[dst_base1 + c] += v1 * w1;
            }
        }
    }

    if (valid0) {
        weight_data[dst_pixel0] += w0;
    }
    if (valid1) {
        weight_data[dst_pixel1] += w1;
    }
}
)";

inline constexpr const char* kAccumulateTtaTileComp = R"(
#version 450

// Per-tile TTA pass accumulation: inverse-maps one TTA pass's CHW
// fp16-as-u32-words inner region into a per-tile CHW fp16-as-u32-words
// scratch accumulator (dst_w is always even so every row starts on a whole
// uint32 word boundary).
// - Even transforms (t = 0, 2, 4, 6): 2D pair dispatch ((tile_w + 1) / 2, tile_h, 1)
//   with forward (src_xy1 == src_xy0 + 1) and reverse (src_xy1 == src_xy0 - 1)
//   single-word packed FP16 loads.
// - Odd transforms (t = 1, 3, 5, 7): 32x32 shared-memory tiled transpose
//   dispatch (tile_w, ((tile_h + 31) / 32) * 8, 1) with +1 bank-conflict
//   padding for coalesced row-major global reads and writes.
layout (local_size_x = 32, local_size_y = 8, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { uint src_data[]; };
layout (binding = 1) buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int tile_w;
    int tile_h;
    int dst_w;
    int channels;
    int src_w;
    int src_h;
    int src_offset_x;
    int src_offset_y;
    int src_cstep;
    int dst_cstep;
    int transform_id;
    int accumulate;
    float scale;
} p;

ivec2 fwd_dihedral(int x, int y, int w, int h, int t)
{
    if (t == 0) return ivec2(x, y);
    if (t == 1) return ivec2(h - 1 - y, x);
    if (t == 2) return ivec2(w - 1 - x, h - 1 - y);
    if (t == 3) return ivec2(y, w - 1 - x);
    if (t == 4) return ivec2(w - 1 - x, y);
    if (t == 5) return ivec2(h - 1 - y, w - 1 - x);
    if (t == 6) return ivec2(x, h - 1 - y);
    return ivec2(y, x);
}

float load_half(int idx)
{
    const uint word = src_data[idx >> 1];
    return (idx & 1) == 0 ? unpackHalf2x16(word).x : unpackHalf2x16(word).y;
}

shared float tta_tile[32][33];

void main()
{
    const int dst_cstep_words = p.dst_cstep >> 1;
    const bool swap_wh = (p.transform_id & 1) != 0;

    if (swap_wh) {
        const int lx = int(gl_LocalInvocationID.x);
        const int ly = int(gl_LocalInvocationID.y);
        const int dx_base = int(gl_WorkGroupID.x) * 32;
        const int dy_base = int(gl_WorkGroupID.y) * 32;
        const bool flip_src_x = (p.transform_id == 1 || p.transform_id == 5);
        const bool flip_src_y = (p.transform_id == 3 || p.transform_id == 5);
        const int dy_local_in = flip_src_x ? (31 - lx) : lx;
        const int dy_in = dy_base + dy_local_in;
        const int src_y_in = p.src_offset_y + dy_in;
        const int tf_x_in = flip_src_x ? (p.src_h - 1 - src_y_in) : src_y_in;
        const int pair_x = lx & 15;
        const int dy_half = lx >> 4;

        for (int c = 0; c < p.channels; ++c) {
            const int src_c_base = c * p.src_cstep;
            for (int i = 0; i < 32; i += 8) {
                const int dx_local = ly + i;
                const int dx = dx_base + dx_local;
                if (dx < p.tile_w && dy_in < p.tile_h) {
                    const int src_x = p.src_offset_x + dx;
                    const int tf_y = flip_src_y ? (p.src_w - 1 - src_x) : src_x;
                    tta_tile[dy_local_in][dx_local] =
                        load_half(src_c_base + tf_y * p.src_h + tf_x_in);
                }
            }
            barrier();

            const int dst_c_base = c * dst_cstep_words;
            for (int i = 0; i < 32; i += 16) {
                const int dy_local = i + ly * 2 + dy_half;
                const int dy = dy_base + dy_local;
                const int dx0 = dx_base + pair_x * 2;
                if (dy < p.tile_h && dx0 < p.tile_w) {
                    const float v0 = tta_tile[dy_local][pair_x * 2];
                    const float v1 = (dx0 + 1 < p.tile_w) ? tta_tile[dy_local][pair_x * 2 + 1] : 0.0;
                    const vec2 contrib = vec2(v0, v1) * p.scale;
                    const int dst_idx = dst_c_base + ((dy * p.dst_w + dx0) >> 1);
                    if (p.accumulate != 0) {
                        const vec2 prev = unpackHalf2x16(dst_data[dst_idx]);
                        dst_data[dst_idx] = packHalf2x16(prev + contrib);
                    } else {
                        dst_data[dst_idx] = packHalf2x16(contrib);
                    }
                }
            }
            barrier();
        }
        return;
    }

    const int pair_x = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    const int gx0 = pair_x * 2;
    if (gx0 >= p.tile_w || gy >= p.tile_h)
        return;

    const int gx1 = gx0 + 1;
    const bool has1 = (gx1 < p.tile_w);
    const int src_y = p.src_offset_y + gy;
    const int src_x0 = p.src_offset_x + gx0;
    const int src_x1 = p.src_offset_x + gx1;

    const ivec2 tf0 = fwd_dihedral(src_x0, src_y, p.src_w, p.src_h, p.transform_id);
    const int src_xy0 = tf0.y * p.src_w + tf0.x;
    int src_xy1 = 0;
    if (has1) {
        const ivec2 tf1 = fwd_dihedral(src_x1, src_y, p.src_w, p.src_h, p.transform_id);
        src_xy1 = tf1.y * p.src_w + tf1.x;
    }

    const int dst_word_xy = (gy * p.dst_w + gx0) >> 1;
    if (has1 && (src_xy1 == src_xy0 + 1) && ((src_xy0 & 1) == 0) && ((p.src_cstep & 1) == 0)) {
        const int src_word_xy = src_xy0 >> 1;
        const int src_cstep_words = p.src_cstep >> 1;
        for (int c = 0; c < p.channels; ++c) {
            const vec2 contrib = unpackHalf2x16(src_data[c * src_cstep_words + src_word_xy]) * p.scale;
            const int dst_idx = c * dst_cstep_words + dst_word_xy;
            if (p.accumulate != 0) {
                dst_data[dst_idx] = packHalf2x16(unpackHalf2x16(dst_data[dst_idx]) + contrib);
            } else {
                dst_data[dst_idx] = packHalf2x16(contrib);
            }
        }
    } else if (has1 && (src_xy1 == src_xy0 - 1) && ((src_xy1 & 1) == 0) && ((p.src_cstep & 1) == 0)) {
        const int src_word_xy = src_xy1 >> 1;
        const int src_cstep_words = p.src_cstep >> 1;
        for (int c = 0; c < p.channels; ++c) {
            const vec2 v = unpackHalf2x16(src_data[c * src_cstep_words + src_word_xy]);
            const vec2 contrib = vec2(v.y, v.x) * p.scale;
            const int dst_idx = c * dst_cstep_words + dst_word_xy;
            if (p.accumulate != 0) {
                dst_data[dst_idx] = packHalf2x16(unpackHalf2x16(dst_data[dst_idx]) + contrib);
            } else {
                dst_data[dst_idx] = packHalf2x16(contrib);
            }
        }
    } else {
        for (int c = 0; c < p.channels; ++c) {
            const float v0 = load_half(c * p.src_cstep + src_xy0);
            const float v1 = has1 ? load_half(c * p.src_cstep + src_xy1) : 0.0;
            const vec2 contrib = vec2(v0, v1) * p.scale;
            const int dst_idx = c * dst_cstep_words + dst_word_xy;
            if (p.accumulate != 0) {
                dst_data[dst_idx] = packHalf2x16(unpackHalf2x16(dst_data[dst_idx]) + contrib);
            } else {
                dst_data[dst_idx] = packHalf2x16(contrib);
            }
        }
    }
}
)";

inline constexpr const char* kNormalizeByWeightComp = R"(
#version 450

// Per-pixel weight normalization over HWC fp32. Dispatch: 1D over
// (total_pixels, 1, 1); loads weight_data[gx] and computes 1.0 / w once per
// pixel across all channels.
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
    if (gx >= p.total_pixels)
        return;

    const float w = weight_data[gx];
    const int dst_base = gx * p.channels;
    if (w <= 1e-6) {
        for (int c = 0; c < p.channels; ++c) {
            dst_data[dst_base + c] = 0.0;
        }
        return;
    }

    const float inv_w = 1.0 / w;
    for (int c = 0; c < p.channels; ++c) {
        dst_data[dst_base + c] = dst_data[dst_base + c] * inv_w;
    }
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

uint qbyte_scaled(float val, float scale)
{
    const float v = clamp(val * scale, 0.0, 255.0);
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
                const float scale = 255.0 / w;
                r0 = qbyte_scaled(src_data[s + 0], scale);
                g0 = qbyte_scaled(src_data[s + 1], scale);
                b0 = qbyte_scaled(src_data[s + 2], scale);
            }
        }

        uint r1 = 0u, g1 = 0u, b1 = 0u;
        const int px1 = px0 + 1;
        if (px1 < p.total_pixels) {
            const float w = weight_data[px1];
            if (w > 1e-6) {
                const int s = px1 * 3;
                const float scale = 255.0 / w;
                r1 = qbyte_scaled(src_data[s + 0], scale);
                g1 = qbyte_scaled(src_data[s + 1], scale);
                b1 = qbyte_scaled(src_data[s + 2], scale);
            }
        }

        uint r2 = 0u, g2 = 0u, b2 = 0u;
        const int px2 = px0 + 2;
        if (px2 < p.total_pixels) {
            const float w = weight_data[px2];
            if (w > 1e-6) {
                const int s = px2 * 3;
                const float scale = 255.0 / w;
                r2 = qbyte_scaled(src_data[s + 0], scale);
                g2 = qbyte_scaled(src_data[s + 1], scale);
                b2 = qbyte_scaled(src_data[s + 2], scale);
            }
        }

        uint r3 = 0u, g3 = 0u, b3 = 0u;
        const int px3 = px0 + 3;
        if (px3 < p.total_pixels) {
            const float w = weight_data[px3];
            if (w > 1e-6) {
                const int s = px3 * 3;
                const float scale = 255.0 / w;
                r3 = qbyte_scaled(src_data[s + 0], scale);
                g3 = qbyte_scaled(src_data[s + 1], scale);
                b3 = qbyte_scaled(src_data[s + 2], scale);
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
            b = qbyte_scaled(src_data[e], 255.0 / w);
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
//   0 = chunked reduce: N_blocks = min(h, 32) 256-wide WGs per group sum
//                       (sum, sqsum) over balanced contiguous row chunks and
//                       write partials to stats_data[(g * n_blocks + b) * 2].
//   2 = normalize:      same N_blocks WGs per group load the N_blocks partials
//                       for their group, reduce them in shared memory to
//                       [mean, rstd], and normalize their row chunk in place.
// Whole-word write ownership is kept over absolute buffer elements, so words
// that straddle a row or channel boundary (odd w / 1D / 2D) are still written
// exactly once with exact per-element group stats and channel weights.
inline constexpr const char* kGroupNormComp = R"(
#version 450

#if NCNN_subgroup_ops
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable
#endif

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

#if NCNN_subgroup_ops
shared float s_sum[64];
shared float s_sq[64];
#else
shared float s_sum[256];
shared float s_sq[256];
#endif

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
#if NCNN_subgroup_ops
    s = subgroupAdd(s);
    sq = subgroupAdd(sq);
    if (subgroupElect())
    {
        s_sum[gl_SubgroupID] = s;
        s_sq[gl_SubgroupID] = sq;
    }
    barrier();
    if (gl_SubgroupID == 0u)
    {
        float sum_s = 0.0;
        float sum_sq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < gl_NumSubgroups; i += gl_SubgroupSize)
        {
            sum_s += s_sum[i];
            sum_sq += s_sq[i];
        }
        sum_s = subgroupAdd(sum_s);
        sum_sq = subgroupAdd(sum_sq);
        if (subgroupElect())
        {
            s_sum[0] = sum_s;
            s_sq[0] = sum_sq;
        }
    }
#else
    const uint tid = gl_LocalInvocationID.x;
    s_sum[tid] = s;
    s_sq[tid] = sq;
    barrier();
    if (tid < 128u) { s_sum[tid] += s_sum[tid + 128u]; s_sq[tid] += s_sq[tid + 128u]; }
    barrier();
    if (tid < 64u)  { s_sum[tid] += s_sum[tid + 64u];  s_sq[tid] += s_sq[tid + 64u]; }
    barrier();
    if (tid < 32u)  { s_sum[tid] += s_sum[tid + 32u];  s_sq[tid] += s_sq[tid + 32u]; }
    barrier();
    if (tid < 16u)  { s_sum[tid] += s_sum[tid + 16u];  s_sq[tid] += s_sq[tid + 16u]; }
    barrier();
    if (tid < 8u)   { s_sum[tid] += s_sum[tid + 8u];   s_sq[tid] += s_sq[tid + 8u]; }
    barrier();
    if (tid < 4u)   { s_sum[tid] += s_sum[tid + 4u];   s_sq[tid] += s_sq[tid + 4u]; }
    barrier();
    if (tid < 2u)   { s_sum[tid] += s_sum[tid + 2u];   s_sq[tid] += s_sq[tid + 2u]; }
    barrier();
    if (tid == 0u)  { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
#endif
}

void main()
{
    const uint tid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint base_rows = p.h / p.n_blocks;
    const uint rem_rows  = p.h % p.n_blocks;
    const uint row_start = block_id * base_rows + min(block_id, rem_rows);
    const uint row_stop  = row_start + base_rows + (block_id < rem_rows ? 1u : 0u);

    const uint plane = p.w * p.h;
    const uint block_begin = g * p.channels_g * p.cstep;

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint seg_begin = block_begin + q * p.cstep + row_start * p.w;
            const uint seg_end   = block_begin + q * p.cstep + row_stop * p.w;
            for (uint e = seg_begin + tid; e < seg_end; e += 256u)
            {
                const float v = load_elem(e);
                s  += v;
                sq += v * v;
            }
        }
        reduceShared(s, sq);
#if NCNN_subgroup_ops
        if (gl_SubgroupID == 0u && subgroupElect())
#else
        if (tid == 0u)
#endif
        {
            const uint off = (g * p.n_blocks + block_id) * 2u;
            stats_data[off + 0u] = s_sum[0];
            stats_data[off + 1u] = s_sq[0];
        }
        return;
    }

#if NCNN_subgroup_ops
    if (gl_SubgroupID == 0u)
    {
        float ps = 0.0;
        float psq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < p.n_blocks; i += gl_SubgroupSize)
        {
            const uint off = (g * p.n_blocks + i) * 2u;
            ps  += stats_data[off + 0u];
            psq += stats_data[off + 1u];
        }
        const float total_s  = subgroupAdd(ps);
        const float total_sq = subgroupAdd(psq);
        if (subgroupElect())
        {
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
    }
    barrier();
#else
    if (p.n_blocks == 1u)
    {
        if (tid == 0u)
        {
            const float total_s  = stats_data[g * 2u + 0u];
            const float total_sq = stats_data[g * 2u + 1u];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
    else
    {
        if (tid < 32u)
        {
            float ps = 0.0;
            float psq = 0.0;
            if (tid < p.n_blocks)
            {
                const uint off = (g * p.n_blocks + tid) * 2u;
                ps  = stats_data[off + 0u];
                psq = stats_data[off + 1u];
            }
            s_sum[tid] = ps;
            s_sq[tid]  = psq;
        }
        barrier();
        if (tid < 16u) { s_sum[tid] += s_sum[tid + 16u]; s_sq[tid] += s_sq[tid + 16u]; }
        barrier();
        if (tid < 8u)  { s_sum[tid] += s_sum[tid + 8u];  s_sq[tid] += s_sq[tid + 8u]; }
        barrier();
        if (tid < 4u)  { s_sum[tid] += s_sum[tid + 4u];  s_sq[tid] += s_sq[tid + 4u]; }
        barrier();
        if (tid < 2u)  { s_sum[tid] += s_sum[tid + 2u];  s_sq[tid] += s_sq[tid + 2u]; }
        barrier();
        if (tid == 0u)
        {
            const float total_s  = s_sum[0] + s_sum[1];
            const float total_sq = s_sq[0]  + s_sq[1];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
#endif

    const float mean = s_sum[0];
    const float rstd = s_sq[0];

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c = g * p.channels_g + q;
        const float gamma_c = p.affine != 0u ? load_weight(c) : 1.0;
        const float beta_c = p.affine != 0u ? load_weight(p.channels + c) : 0.0;
        const float scale_c = gamma_c * rstd;
        const float bias_c = fma(-mean, scale_c, beta_c);

        const uint seg_begin = c * p.cstep + row_start * p.w;
        const uint seg_end   = c * p.cstep + row_stop * p.w;
        const uint chan_end  = (c + 1u) * p.cstep;
#if NCNN_fp16_storage
        const uint e_first = seg_begin + (seg_begin & 1u);
        for (uint e0 = e_first + 2u * tid; e0 < seg_end; e0 += 512u)
        {
            const float n0 = fma(load_elem(e0), scale_c, bias_c);
            uint word = packHalf2x16(vec2(n0, 0.0));
            const uint e1 = e0 + 1u;
            const uint off1 = e1 - c * p.cstep;
            if (e1 < chan_end && off1 < plane)
            {
                const float n1 = fma(load_elem(e1), scale_c, bias_c);
                word |= packHalf2x16(vec2(n1, 0.0)) << 16;
            }
            else if (e1 == chan_end && p.n_blocks == 1u && (c + 1u) < p.channels)
            {
                const uint c1 = c + 1u;
                float m1 = mean;
                float r1 = rstd;
                if (q + 1u == p.channels_g)
                {
                    const uint g1 = g + 1u;
                    const float s1  = stats_data[g1 * 2u + 0u];
                    const float sq1 = stats_data[g1 * 2u + 1u];
                    m1 = s1 * p.inv_count;
                    const float v1 = max(sq1 * p.inv_count - m1 * m1, 0.0);
                    r1 = inversesqrt(v1 + p.eps);
                }
                const float gamma1 = p.affine != 0u ? load_weight(c1) : 1.0;
                const float beta1  = p.affine != 0u ? load_weight(p.channels + c1) : 0.0;
                const float scale1 = gamma1 * r1;
                const float bias1  = fma(-m1, scale1, beta1);
                const float n1 = fma(load_elem(e1), scale1, bias1);
                word |= packHalf2x16(vec2(n1, 0.0)) << 16;
            }
            top_data[e0 >> 1] = word;
        }
#else
        for (uint e = seg_begin + tid; e < seg_end; e += 256u)
        {
            top_data[e] = floatBitsToUint(fma(load_elem(e), scale_c, bias_c));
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

#if NCNN_subgroup_ops
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable
#endif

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

#if NCNN_subgroup_ops
shared float s_sum[64];
shared float s_sq[64];
#else
shared float s_sum[256];
shared float s_sq[256];
#endif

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
#if NCNN_subgroup_ops
    s = subgroupAdd(s);
    sq = subgroupAdd(sq);
    if (subgroupElect())
    {
        s_sum[gl_SubgroupID] = s;
        s_sq[gl_SubgroupID] = sq;
    }
    barrier();
    if (gl_SubgroupID == 0u)
    {
        float sum_s = 0.0;
        float sum_sq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < gl_NumSubgroups; i += gl_SubgroupSize)
        {
            sum_s += s_sum[i];
            sum_sq += s_sq[i];
        }
        sum_s = subgroupAdd(sum_s);
        sum_sq = subgroupAdd(sum_sq);
        if (subgroupElect())
        {
            s_sum[0] = sum_s;
            s_sq[0] = sum_sq;
        }
    }
#else
    const uint tid = gl_LocalInvocationID.x;
    s_sum[tid] = s;
    s_sq[tid] = sq;
    barrier();
    if (tid < 128u) { s_sum[tid] += s_sum[tid + 128u]; s_sq[tid] += s_sq[tid + 128u]; }
    barrier();
    if (tid < 64u)  { s_sum[tid] += s_sum[tid + 64u];  s_sq[tid] += s_sq[tid + 64u]; }
    barrier();
    if (tid < 32u)  { s_sum[tid] += s_sum[tid + 32u];  s_sq[tid] += s_sq[tid + 32u]; }
    barrier();
    if (tid < 16u)  { s_sum[tid] += s_sum[tid + 16u];  s_sq[tid] += s_sq[tid + 16u]; }
    barrier();
    if (tid < 8u)   { s_sum[tid] += s_sum[tid + 8u];   s_sq[tid] += s_sq[tid + 8u]; }
    barrier();
    if (tid < 4u)   { s_sum[tid] += s_sum[tid + 4u];   s_sq[tid] += s_sq[tid + 4u]; }
    barrier();
    if (tid < 2u)   { s_sum[tid] += s_sum[tid + 2u];   s_sq[tid] += s_sq[tid + 2u]; }
    barrier();
    if (tid == 0u)  { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
#endif
}

void main()
{
    const uint tid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint base_rows = p.h / p.n_blocks;
    const uint rem_rows  = p.h % p.n_blocks;
    const uint row_start = block_id * base_rows + min(block_id, rem_rows);
    const uint row_stop  = row_start + base_rows + (block_id < rem_rows ? 1u : 0u);

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint seg_begin = (g * p.channels_g + q) * p.cstep + row_start * p.w;
            const uint seg_end   = (g * p.channels_g + q) * p.cstep + row_stop * p.w;
            for (uint e = seg_begin + tid; e < seg_end; e += 256u)
            {
                const vec4 v = load_elem4(e);
                s  += v.x + v.y + v.z + v.w;
                sq += dot(v, v);
            }
        }
        reduceShared(s, sq);
#if NCNN_subgroup_ops
        if (gl_SubgroupID == 0u && subgroupElect())
#else
        if (tid == 0u)
#endif
        {
            const uint off = (g * p.n_blocks + block_id) * 2u;
            stats_data[off + 0u] = s_sum[0];
            stats_data[off + 1u] = s_sq[0];
        }
        return;
    }

#if NCNN_subgroup_ops
    if (gl_SubgroupID == 0u)
    {
        float ps = 0.0;
        float psq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < p.n_blocks; i += gl_SubgroupSize)
        {
            const uint off = (g * p.n_blocks + i) * 2u;
            ps  += stats_data[off + 0u];
            psq += stats_data[off + 1u];
        }
        const float total_s  = subgroupAdd(ps);
        const float total_sq = subgroupAdd(psq);
        if (subgroupElect())
        {
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
    }
    barrier();
#else
    if (p.n_blocks == 1u)
    {
        if (tid == 0u)
        {
            const float total_s  = stats_data[g * 2u + 0u];
            const float total_sq = stats_data[g * 2u + 1u];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
    else
    {
        if (tid < 32u)
        {
            float ps = 0.0;
            float psq = 0.0;
            if (tid < p.n_blocks)
            {
                const uint off = (g * p.n_blocks + tid) * 2u;
                ps  = stats_data[off + 0u];
                psq = stats_data[off + 1u];
            }
            s_sum[tid] = ps;
            s_sq[tid]  = psq;
        }
        barrier();
        if (tid < 16u) { s_sum[tid] += s_sum[tid + 16u]; s_sq[tid] += s_sq[tid + 16u]; }
        barrier();
        if (tid < 8u)  { s_sum[tid] += s_sum[tid + 8u];  s_sq[tid] += s_sq[tid + 8u]; }
        barrier();
        if (tid < 4u)  { s_sum[tid] += s_sum[tid + 4u];  s_sq[tid] += s_sq[tid + 4u]; }
        barrier();
        if (tid < 2u)  { s_sum[tid] += s_sum[tid + 2u];  s_sq[tid] += s_sq[tid + 2u]; }
        barrier();
        if (tid == 0u)
        {
            const float total_s  = s_sum[0] + s_sum[1];
            const float total_sq = s_sq[0]  + s_sq[1];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
#endif

    const float mean = s_sum[0];
    const float rstd = s_sq[0];

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c4 = g * p.channels_g + q;
        const vec4 gamma4 = p.affine != 0u ? load_weight4(c4) : vec4(1.0);
        const vec4 beta4  = p.affine != 0u ? load_weight4(p.channels + c4) : vec4(0.0);
        const vec4 scale4 = gamma4 * rstd;
        const vec4 bias4  = fma(vec4(-mean), scale4, beta4);
        const uint seg_begin = c4 * p.cstep + row_start * p.w;
        const uint seg_end   = c4 * p.cstep + row_stop * p.w;
        for (uint e = seg_begin + tid; e < seg_end; e += 256u)
        {
            store_elem4(e, fma(load_elem4(e), scale4, bias4));
        }
    }
}
)";

// GroupNorm over a CHW blob in elempack-8 storage (when channels_g % 8 == 0).
// Processes pack8 tensors directly in place without convert_packing round-trips.
// p.channels_g and p.channels are in pack8 units; weight_blob remains scalar
// (gamma[8*p.channels] ++ beta[8*p.channels]).
inline constexpr const char* kGroupNormPack8Comp = R"(
#version 450

#if NCNN_subgroup_ops
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable
#endif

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

#if NCNN_subgroup_ops
shared float s_sum[64];
shared float s_sq[64];
#else
shared float s_sum[256];
shared float s_sq[256];
#endif

void load_elem8(uint e, out vec4 lo, out vec4 hi)
{
#if NCNN_fp16_storage
    const uvec4 w = bottom_data[e];
    lo = vec4(unpackHalf2x16(w.x), unpackHalf2x16(w.y));
    hi = vec4(unpackHalf2x16(w.z), unpackHalf2x16(w.w));
#else
    lo = bottom_data[2u * e];
    hi = bottom_data[2u * e + 1u];
#endif
}

void store_elem8(uint e, vec4 lo, vec4 hi)
{
#if NCNN_fp16_storage
    top_data[e] = uvec4(packHalf2x16(lo.xy), packHalf2x16(lo.zw),
                        packHalf2x16(hi.xy), packHalf2x16(hi.zw));
#else
    top_data[2u * e]      = lo;
    top_data[2u * e + 1u] = hi;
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
#if NCNN_subgroup_ops
    s = subgroupAdd(s);
    sq = subgroupAdd(sq);
    if (subgroupElect())
    {
        s_sum[gl_SubgroupID] = s;
        s_sq[gl_SubgroupID] = sq;
    }
    barrier();
    if (gl_SubgroupID == 0u)
    {
        float sum_s = 0.0;
        float sum_sq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < gl_NumSubgroups; i += gl_SubgroupSize)
        {
            sum_s += s_sum[i];
            sum_sq += s_sq[i];
        }
        sum_s = subgroupAdd(sum_s);
        sum_sq = subgroupAdd(sum_sq);
        if (subgroupElect())
        {
            s_sum[0] = sum_s;
            s_sq[0] = sum_sq;
        }
    }
#else
    const uint tid = gl_LocalInvocationID.x;
    s_sum[tid] = s;
    s_sq[tid] = sq;
    barrier();
    if (tid < 128u) { s_sum[tid] += s_sum[tid + 128u]; s_sq[tid] += s_sq[tid + 128u]; }
    barrier();
    if (tid < 64u)  { s_sum[tid] += s_sum[tid + 64u];  s_sq[tid] += s_sq[tid + 64u]; }
    barrier();
    if (tid < 32u)  { s_sum[tid] += s_sum[tid + 32u];  s_sq[tid] += s_sq[tid + 32u]; }
    barrier();
    if (tid < 16u)  { s_sum[tid] += s_sum[tid + 16u];  s_sq[tid] += s_sq[tid + 16u]; }
    barrier();
    if (tid < 8u)   { s_sum[tid] += s_sum[tid + 8u];   s_sq[tid] += s_sq[tid + 8u]; }
    barrier();
    if (tid < 4u)   { s_sum[tid] += s_sum[tid + 4u];   s_sq[tid] += s_sq[tid + 4u]; }
    barrier();
    if (tid < 2u)   { s_sum[tid] += s_sum[tid + 2u];   s_sq[tid] += s_sq[tid + 2u]; }
    barrier();
    if (tid == 0u)  { s_sum[0]   += s_sum[1];          s_sq[0]   += s_sq[1]; }
#endif
}

void main()
{
    const uint tid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint base_rows = p.h / p.n_blocks;
    const uint rem_rows  = p.h % p.n_blocks;
    const uint row_start = block_id * base_rows + min(block_id, rem_rows);
    const uint row_stop  = row_start + base_rows + (block_id < rem_rows ? 1u : 0u);

    if (p.mode == 0u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = 0u; q < p.channels_g; q++)
        {
            const uint seg_begin = (g * p.channels_g + q) * p.cstep + row_start * p.w;
            const uint seg_end   = (g * p.channels_g + q) * p.cstep + row_stop * p.w;
            for (uint e = seg_begin + tid; e < seg_end; e += 256u)
            {
                vec4 lo, hi;
                load_elem8(e, lo, hi);
                const vec4 sum4 = lo + hi;
                s  += sum4.x + sum4.y + sum4.z + sum4.w;
                sq += dot(lo, lo) + dot(hi, hi);
            }
        }
        reduceShared(s, sq);
#if NCNN_subgroup_ops
        if (gl_SubgroupID == 0u && subgroupElect())
#else
        if (tid == 0u)
#endif
        {
            const uint off = (g * p.n_blocks + block_id) * 2u;
            stats_data[off + 0u] = s_sum[0];
            stats_data[off + 1u] = s_sq[0];
        }
        return;
    }

#if NCNN_subgroup_ops
    if (gl_SubgroupID == 0u)
    {
        float ps = 0.0;
        float psq = 0.0;
        for (uint i = gl_SubgroupInvocationID; i < p.n_blocks; i += gl_SubgroupSize)
        {
            const uint off = (g * p.n_blocks + i) * 2u;
            ps  += stats_data[off + 0u];
            psq += stats_data[off + 1u];
        }
        const float total_s  = subgroupAdd(ps);
        const float total_sq = subgroupAdd(psq);
        if (subgroupElect())
        {
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
    }
    barrier();
#else
    if (p.n_blocks == 1u)
    {
        if (tid == 0u)
        {
            const float total_s  = stats_data[g * 2u + 0u];
            const float total_sq = stats_data[g * 2u + 1u];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
    else
    {
        if (tid < 32u)
        {
            float ps = 0.0;
            float psq = 0.0;
            if (tid < p.n_blocks)
            {
                const uint off = (g * p.n_blocks + tid) * 2u;
                ps  = stats_data[off + 0u];
                psq = stats_data[off + 1u];
            }
            s_sum[tid] = ps;
            s_sq[tid]  = psq;
        }
        barrier();
        if (tid < 16u) { s_sum[tid] += s_sum[tid + 16u]; s_sq[tid] += s_sq[tid + 16u]; }
        barrier();
        if (tid < 8u)  { s_sum[tid] += s_sum[tid + 8u];  s_sq[tid] += s_sq[tid + 8u]; }
        barrier();
        if (tid < 4u)  { s_sum[tid] += s_sum[tid + 4u];  s_sq[tid] += s_sq[tid + 4u]; }
        barrier();
        if (tid < 2u)  { s_sum[tid] += s_sum[tid + 2u];  s_sq[tid] += s_sq[tid + 2u]; }
        barrier();
        if (tid == 0u)
        {
            const float total_s  = s_sum[0] + s_sum[1];
            const float total_sq = s_sq[0]  + s_sq[1];
            const float m = total_s * p.inv_count;
            const float v = max(total_sq * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
#endif

    const float mean = s_sum[0];
    const float rstd = s_sq[0];

    for (uint q = 0u; q < p.channels_g; q++)
    {
        const uint c8 = g * p.channels_g + q;
        const vec4 gamma_lo = p.affine != 0u ? load_weight4(2u * c8) : vec4(1.0);
        const vec4 gamma_hi = p.affine != 0u ? load_weight4(2u * c8 + 1u) : vec4(1.0);
        const vec4 beta_lo  = p.affine != 0u ? load_weight4(2u * (p.channels + c8)) : vec4(0.0);
        const vec4 beta_hi  = p.affine != 0u ? load_weight4(2u * (p.channels + c8) + 1u) : vec4(0.0);
        const vec4 scale_lo = gamma_lo * rstd;
        const vec4 scale_hi = gamma_hi * rstd;
        const vec4 bias_lo  = fma(vec4(-mean), scale_lo, beta_lo);
        const vec4 bias_hi  = fma(vec4(-mean), scale_hi, beta_hi);
        const uint seg_begin = c8 * p.cstep + row_start * p.w;
        const uint seg_end   = c8 * p.cstep + row_stop * p.w;
        for (uint e = seg_begin + tid; e < seg_end; e += 256u)
        {
            vec4 lo, hi;
            load_elem8(e, lo, hi);
            store_elem8(e, fma(lo, scale_lo, bias_lo),
                           fma(hi, scale_hi, bias_hi));
        }
    }
}
)";

// Unpack an elempack-8 VkMat into elempack-4 (used when elempack == 8 arrives
// at a GroupNorm layer whose channels_g % 8 != 0; ncnn 20260526's Packing_vulkan
// only ships pack1<->pack4 shaders).
inline constexpr const char* kGroupNormUnpack8To4Comp = R"(
#version 450

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

#if NCNN_fp16_storage
layout (binding = 0) readonly buffer bottom_blob { uvec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uvec2 top_data[]; };
#else
layout (binding = 0) readonly buffer bottom_blob { vec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { vec4 top_data[]; };
#endif

layout (push_constant) uniform parameter
{
    uint plane;
    uint in_cstep;
    uint out_cstep;
    uint in_c;
} p;

void main()
{
    const uint idx = gl_GlobalInvocationID.x;
    const uint c8  = gl_GlobalInvocationID.y;
    if (idx >= p.plane || c8 >= p.in_c) return;

    const uint src  = c8 * p.in_cstep + idx;
    const uint dst0 = (2u * c8) * p.out_cstep + idx;
    const uint dst1 = (2u * c8 + 1u) * p.out_cstep + idx;
#if NCNN_fp16_storage
    const uvec4 v = bottom_data[src];
    top_data[dst0] = v.xy;
    top_data[dst1] = v.zw;
#else
    top_data[dst0] = bottom_data[2u * src];
    top_data[dst1] = bottom_data[2u * src + 1u];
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
    GroupNormUnpack8To4 = 15,
    AccumulateTtaTile = 16,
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
    {CustomShader::NormalizeQuantizeByWeight, "normalize_quantize_by_weight", kNormalizeQuantizeByWeightComp},
    {CustomShader::GroupNorm, "group_norm", kGroupNormComp},
    {CustomShader::GroupNormPack4, "group_norm_pack4", kGroupNormPack4Comp},
    {CustomShader::GroupNormPack8, "group_norm_pack8", kGroupNormPack8Comp},
    {CustomShader::GroupNormUnpack8To4, "group_norm_unpack8to4", kGroupNormUnpack8To4Comp},
    {CustomShader::AccumulateTtaTile, "accumulate_tta_tile", kAccumulateTtaTileComp},
};

#endif // NCNN_VULKAN

} // namespace upix::detail
