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
// For RGB (channels == 3) and RGBA (channels == 4) with even cstep: uses
// 8.25 KiB workgroup shared memory (512 pixels) to perform coalesced HWC loads
// and coalesced per-plane fp16 stores without per-channel input re-reads.
// Fallback loops over channels for other channel counts or odd cstep.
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

shared float s_buf[2112];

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
            const int block32 = s_idx >> 5;
            const int q3 = int(uint(block32) / 3u);
            const int r3 = block32 - q3 * 3;
            s_buf[q3 * 97 + r3 * 32 + (lid & 31)] = (g_idx < total_floats) ? src_data[g_idx] : 0.0;
        }

        barrier();

        if (e0 < plane) {
            const int row = (lid >> 4) * 97 + (lid & 15) * 6;
            const int cstep_words = p.cstep >> 1;
            dst_data[q] = packHalf2x16(vec2(s_buf[row + 0], s_buf[row + 3]));
            dst_data[cstep_words + q] = packHalf2x16(vec2(s_buf[row + 1], s_buf[row + 4]));
            dst_data[2 * cstep_words + q] = packHalf2x16(vec2(s_buf[row + 2], s_buf[row + 5]));
        }
        return;
    }

    if (p.channels == 4 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_px_base = int(gl_WorkGroupID.x) * 512;
        const int src_wg_base = wg_px_base * 4;
        const int total_floats = plane * 4;

        for (int i = 0; i < 8; ++i) {
            const int s_idx = i * 256 + lid;
            const int g_idx = src_wg_base + s_idx;
            s_buf[s_idx + (s_idx >> 5)] = (g_idx < total_floats) ? src_data[g_idx] : 0.0;
        }

        barrier();

        if (e0 < plane) {
            const int b0 = lid * 8 + (lid >> 2);
            const int cstep_words = p.cstep >> 1;
            dst_data[q] = packHalf2x16(vec2(s_buf[b0 + 0], s_buf[b0 + 4]));
            dst_data[cstep_words + q] = packHalf2x16(vec2(s_buf[b0 + 1], s_buf[b0 + 5]));
            dst_data[2 * cstep_words + q] = packHalf2x16(vec2(s_buf[b0 + 2], s_buf[b0 + 6]));
            dst_data[3 * cstep_words + q] = packHalf2x16(vec2(s_buf[b0 + 3], s_buf[b0 + 7]));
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
// For RGB (channels == 3): each workgroup (256 threads) stages 768 uint32 words
// (1024 RGB pixels) coalesced through shared memory and writes 512 fp16-pair
// words per plane coalesced without stride-3 loads or stride-2 stores.
// For RGBA (channels == 4): stages 512 RGBA uint32 words coalesced through
// shared memory and writes 256 fp16-pair words per plane directly.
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

shared uint s_in[768];
shared uint s_out[3][528];

void main()
{
    const int plane = p.w * p.h;
    if (plane <= 0) {
        return;
    }

    const int cstep_words = p.cstep >> 1;
    const float inv255 = 1.0 / 255.0;

    if (p.channels == 3) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_id = int(gl_WorkGroupID.x);
        const int total_words = (plane * 3 + 3) >> 2;
        const int wg_word_base = wg_id * 768;

        for (int i = 0; i < 3; ++i) {
            const int w_local = i * 256 + lid;
            const int w_global = wg_word_base + w_local;
            s_in[w_local] = (w_global < total_words) ? src_data[w_global] : 0u;
        }
        barrier();

        const int px0 = wg_id * 1024 + lid * 4;
        uint r01 = 0u, g01 = 0u, b01 = 0u;
        uint r23 = 0u, g23 = 0u, b23 = 0u;
        if (px0 < plane) {
            const int wb = lid * 3;
            const uint w0 = s_in[wb + 0];
            const uint w1 = s_in[wb + 1];
            const uint w2 = s_in[wb + 2];

            const bool has1 = (px0 + 1 < plane);
            const bool has2 = (px0 + 2 < plane);
            const bool has3 = (px0 + 3 < plane);

            const float r0 = float(w0 & 0xFFu) * inv255;
            const float g0 = float((w0 >> 8) & 0xFFu) * inv255;
            const float b0 = float((w0 >> 16) & 0xFFu) * inv255;

            const float r1 = has1 ? float((w0 >> 24) & 0xFFu) * inv255 : 0.0;
            const float g1 = has1 ? float(w1 & 0xFFu) * inv255 : 0.0;
            const float b1 = has1 ? float((w1 >> 8) & 0xFFu) * inv255 : 0.0;

            r01 = packHalf2x16(vec2(r0, r1));
            g01 = packHalf2x16(vec2(g0, g1));
            b01 = packHalf2x16(vec2(b0, b1));

            if (has2) {
                const float r2 = float((w1 >> 16) & 0xFFu) * inv255;
                const float g2 = float((w1 >> 24) & 0xFFu) * inv255;
                const float b2 = float(w2 & 0xFFu) * inv255;

                const float r3 = has3 ? float((w2 >> 8) & 0xFFu) * inv255 : 0.0;
                const float g3 = has3 ? float((w2 >> 16) & 0xFFu) * inv255 : 0.0;
                const float b3 = has3 ? float((w2 >> 24) & 0xFFu) * inv255 : 0.0;

                r23 = packHalf2x16(vec2(r2, r3));
                g23 = packHalf2x16(vec2(g2, g3));
                b23 = packHalf2x16(vec2(b2, b3));
            }
        }

        const int s0 = lid * 2 + (lid >> 4);
        s_out[0][s0] = r01;
        s_out[0][s0 + 1] = r23;
        s_out[1][s0] = g01;
        s_out[1][s0 + 1] = g23;
        s_out[2][s0] = b01;
        s_out[2][s0 + 1] = b23;
        barrier();

        const int plane_words = (plane + 1) >> 1;
        const int wg_q_base = wg_id * 512;
        for (int i = 0; i < 2; ++i) {
            const int q_local = i * 256 + lid;
            const int q_global = wg_q_base + q_local;
            if (q_global < plane_words) {
                const int s_idx = q_local + (q_local >> 5);
                dst_data[q_global] = s_out[0][s_idx];
                dst_data[cstep_words + q_global] = s_out[1][s_idx];
                dst_data[2 * cstep_words + q_global] = s_out[2][s_idx];
            }
        }
        return;
    }

    if (p.channels == 4) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_id = int(gl_WorkGroupID.x);
        const int wg_px_base = wg_id * 512;

        for (int i = 0; i < 2; ++i) {
            const int px_local = i * 256 + lid;
            const int px_global = wg_px_base + px_local;
            s_in[px_local + (px_local >> 5)] = (px_global < plane) ? src_data[px_global] : 0u;
        }
        barrier();

        const int q = int(gl_GlobalInvocationID.x);
        const int e0 = q * 2;
        if (e0 < plane) {
            const int s0 = lid * 2 + (lid >> 4);
            const uint w0 = s_in[s0];
            const uint w1 = s_in[s0 + 1];

            dst_data[q] = packHalf2x16(vec2(float(w0 & 0xFFu) * inv255, float(w1 & 0xFFu) * inv255));
            dst_data[cstep_words + q] =
                packHalf2x16(vec2(float((w0 >> 8) & 0xFFu) * inv255, float((w1 >> 8) & 0xFFu) * inv255));
            dst_data[2 * cstep_words + q] =
                packHalf2x16(vec2(float((w0 >> 16) & 0xFFu) * inv255, float((w1 >> 16) & 0xFFu) * inv255));
            dst_data[3 * cstep_words + q] =
                packHalf2x16(vec2(float((w0 >> 24) & 0xFFu) * inv255, float((w1 >> 24) & 0xFFu) * inv255));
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

// Private compile-time GLSL helper fragments shared across the crop, layout
// conversion, tile blending, and TTA accumulation compute shaders below.
// All UPIX_GLSL_* macros are #undef'd immediately after kAccumulateTtaTileComp.
#define UPIX_GLSL_CROP_PUSH_CONSTANTS                                                                                  \
    R"(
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
    int src_channels;
} p;
)"

#define UPIX_GLSL_MAP_COORD                                                                                            \
    R"(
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
)"

#define UPIX_GLSL_INV_DIHEDRAL                                                                                         \
    R"(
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
)"

#define UPIX_GLSL_CROP_INDEX_HELPERS                                                                                   \
    R"(
struct CropTransposeIndex
{
    int ly;
    int dx_base;
    int dy_base;
    bool flip_ty;
    int dy_local_in;
    int dy_in;
    int sx_in;
    int pair_x;
    int dy_half;
};

CropTransposeIndex make_crop_transpose_index()
{
    const int lx = int(gl_LocalInvocationID.x);
    const bool flip_tx = (p.transform_id == 3 || p.transform_id == 5);
    CropTransposeIndex ti;
    ti.ly = int(gl_LocalInvocationID.y);
    ti.dx_base = int(gl_WorkGroupID.x) * 32;
    ti.dy_base = int(gl_WorkGroupID.y) * 32;
    ti.flip_ty = (p.transform_id == 1 || p.transform_id == 5);
    ti.dy_local_in = flip_tx ? (31 - lx) : lx;
    ti.dy_in = ti.dy_base + ti.dy_local_in;
    const int tx_in = flip_tx ? (p.tile_w - 1 - ti.dy_in) : ti.dy_in;
    ti.sx_in = map_coord(tx_in, p.tile_x, p.src_w);
    ti.pair_x = lx & 15;
    ti.dy_half = lx >> 4;
    return ti;
}

int crop_src_base(int dx, int dy)
{
    const ivec2 t = inv_dihedral(dx, dy, p.tile_w, p.tile_h, p.transform_id);
    const int sx = map_coord(t.x, p.tile_x, p.src_w);
    const int sy = map_coord(t.y, p.tile_y, p.src_h);
    return (sy * p.src_w + sx) * p.src_channels;
}

bool lookup_crop_pair(int dst_w, int dst_h, out int base0, out bool has1, out int base1, out int word_base)
{
    const int gx = int(gl_GlobalInvocationID.x);
    const int gy = int(gl_GlobalInvocationID.y);
    if (gy >= dst_h)
        return false;

    const int odd_row = (dst_w & 1) & (gy & 1);
    const int x0 = gx * 2 + odd_row;
    if (x0 >= dst_w)
        return false;

    const int e0 = gy * dst_w + x0;
    base0 = crop_src_base(x0, gy);

    has1 = false;
    base1 = 0;
    if (x0 + 1 < dst_w) {
        has1 = true;
        base1 = crop_src_base(x0 + 1, gy);
    } else if (gy + 1 < dst_h) {
        has1 = true;
        base1 = crop_src_base(0, gy + 1);
    }

    word_base = e0 >> 1;
    return true;
}
)"

#define UPIX_GLSL_FWD_DIHEDRAL                                                                                         \
    R"(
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
)"

#define UPIX_GLSL_LOAD_HALF                                                                                            \
    R"(
float load_half(int idx)
{
    const uint word = src_data[idx >> 1];
    return (idx & 1) == 0 ? unpackHalf2x16(word).x : unpackHalf2x16(word).y;
}
)"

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
)" UPIX_GLSL_CROP_PUSH_CONSTANTS UPIX_GLSL_MAP_COORD UPIX_GLSL_INV_DIHEDRAL UPIX_GLSL_CROP_INDEX_HELPERS R"(
shared uint s_buf[2112];

void main()
{
    const bool swap_wh = (p.transform_id & 1) != 0;
    const int dst_w = swap_wh ? p.tile_h : p.tile_w;
    const int dst_h = swap_wh ? p.tile_w : p.tile_h;
    const int cstep_words = p.dst_cstep >> 1;

    if (swap_wh && (dst_w & 1) == 0 && p.channels >= 1 && p.channels <= 4) {
        const CropTransposeIndex ti = make_crop_transpose_index();

        for (int i = 0; i < 32; i += 8) {
            const int dx_local = ti.ly + i;
            const int dx = ti.dx_base + dx_local;
            if (dx < dst_w && ti.dy_in < dst_h) {
                const int ty = ti.flip_ty ? (p.tile_h - 1 - dx) : dx;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int base = (sy * p.src_w + ti.sx_in) * p.src_channels;
                const int idx0 = ti.dy_local_in * 33 + dx_local;
                const float c0 = src_data[base];
                const float c1 = (p.channels > 1) ? src_data[base + 1] : 0.0;
                s_buf[idx0] = packHalf2x16(vec2(c0, c1));
                if (p.channels > 2) {
                    const float c2 = src_data[base + 2];
                    const float c3 = (p.channels > 3) ? src_data[base + 3] : 0.0;
                    s_buf[1056 + idx0] = packHalf2x16(vec2(c2, c3));
                }
            }
        }
        barrier();

        for (int i = 0; i < 32; i += 16) {
            const int dy_local = i + ti.ly * 2 + ti.dy_half;
            const int dy = ti.dy_base + dy_local;
            const int dx0 = ti.dx_base + ti.pair_x * 2;
            if (dy < dst_h && dx0 < dst_w) {
                const int word_base = (dy * dst_w + dx0) >> 1;
                const int idx0 = dy_local * 33 + ti.pair_x * 2;
                const uint p0_01 = s_buf[idx0];
                const uint p1_01 = s_buf[idx0 + 1];
                dst_data[word_base] = (p0_01 & 0xFFFFu) | ((p1_01 & 0xFFFFu) << 16);
                if (p.channels > 1) {
                    dst_data[cstep_words + word_base] = (p0_01 >> 16) | (p1_01 & 0xFFFF0000u);
                }
                if (p.channels > 2) {
                    const uint p0_23 = s_buf[1056 + idx0];
                    const uint p1_23 = s_buf[1056 + idx0 + 1];
                    dst_data[2 * cstep_words + word_base] = (p0_23 & 0xFFFFu) | ((p1_23 & 0xFFFFu) << 16);
                    if (p.channels > 3) {
                        dst_data[3 * cstep_words + word_base] = (p0_23 >> 16) | (p1_23 & 0xFFFF0000u);
                    }
                }
            }
        }
        return;
    }

    if (!swap_wh && (p.src_channels == 3 || p.src_channels == 4) && p.channels >= 1 && p.channels <= p.src_channels &&
        (dst_w & 1) == 0) {
        const int wg_x0 = int(gl_WorkGroupID.x) * 64;
        const int wg_px_count = min(64, dst_w - wg_x0);
        const bool flip_x = (p.transform_id == 2 || p.transform_id == 4);
        const int sx_min = flip_x ? (p.tile_x + dst_w - wg_x0 - wg_px_count) : (p.tile_x + wg_x0);
        const int sx_max = sx_min + wg_px_count - 1;

        if (wg_px_count > 0 && sx_min >= 0 && sx_max < p.src_w) {
            const int lx = int(gl_LocalInvocationID.x);
            const int ly = int(gl_LocalInvocationID.y);
            const int dy = int(gl_GlobalInvocationID.y);
            const bool flip_y = (p.transform_id == 2 || p.transform_id == 6);
            const int row_off = ly * 264;

            if (dy < dst_h) {
                const int ty = flip_y ? (dst_h - 1 - dy) : dy;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int row_float_start = (sy * p.src_w + sx_min) * p.src_channels;
                const int row_floats = wg_px_count * p.src_channels;
                if (p.src_channels == 3) {
                    for (int h_idx = 0; h_idx < 2; ++h_idx) {
                        for (int chunk = 0; chunk < 3; ++chunk) {
                            const int col = chunk * 32 + lx;
                            const int f = h_idx * 96 + col;
                            s_buf[row_off + h_idx * 97 + col] =
                                floatBitsToUint((f < row_floats) ? src_data[row_float_start + f] : 0.0);
                        }
                    }
                } else {
                    for (int chunk = 0; chunk < 8; ++chunk) {
                        const int f = chunk * 32 + lx;
                        s_buf[row_off + chunk * 33 + lx] =
                            floatBitsToUint((f < row_floats) ? src_data[row_float_start + f] : 0.0);
                    }
                }
            }
            barrier();

            const int x0 = wg_x0 + lx * 2;
            if (dy < dst_h && x0 < dst_w) {
                const int rel_px = flip_x ? (wg_px_count - lx * 2 - 2) : (lx * 2);
                const int word_base = (dy * dst_w + x0) >> 1;
                if (p.src_channels == 3) {
                    const int hw = rel_px >> 5;
                    const int s_base = row_off + hw * 97 + (rel_px & 31) * 3;
                    for (int c = 0; c < p.channels; ++c) {
                        const float vA = uintBitsToFloat(s_buf[s_base + c]);
                        const float vB = uintBitsToFloat(s_buf[s_base + 3 + c]);
                        dst_data[c * cstep_words + word_base] =
                            flip_x ? packHalf2x16(vec2(vB, vA)) : packHalf2x16(vec2(vA, vB));
                    }
                } else {
                    const int f0 = rel_px * 4;
                    const int s_base = row_off + f0 + (f0 >> 5);
                    for (int c = 0; c < p.channels; ++c) {
                        const float vA = uintBitsToFloat(s_buf[s_base + c]);
                        const float vB = uintBitsToFloat(s_buf[s_base + 4 + c]);
                        dst_data[c * cstep_words + word_base] =
                            flip_x ? packHalf2x16(vec2(vB, vA)) : packHalf2x16(vec2(vA, vB));
                    }
                }
            }
            return;
        }
    }

    int base0;
    bool has1;
    int base1;
    int word_base;
    if (!lookup_crop_pair(dst_w, dst_h, base0, has1, base1, word_base))
        return;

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
)" UPIX_GLSL_CROP_PUSH_CONSTANTS UPIX_GLSL_MAP_COORD UPIX_GLSL_INV_DIHEDRAL UPIX_GLSL_CROP_INDEX_HELPERS R"(
shared uint crop_u8_tile[32][33];
shared uint s_row[8][65];

void main()
{
    const bool swap_wh = (p.transform_id & 1) != 0;
    const int dst_w = swap_wh ? p.tile_h : p.tile_w;
    const int dst_h = swap_wh ? p.tile_w : p.tile_h;
    const int cstep_words = p.dst_cstep >> 1;
    const float inv255 = 1.0 / 255.0;

    if (swap_wh && (dst_w & 1) == 0 && p.channels <= 4) {
        const CropTransposeIndex ti = make_crop_transpose_index();

        for (int i = 0; i < 32; i += 8) {
            const int dx_local = ti.ly + i;
            const int dx = ti.dx_base + dx_local;
            if (dx < dst_w && ti.dy_in < dst_h) {
                const int ty = ti.flip_ty ? (p.tile_h - 1 - dx) : dx;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int base = (sy * p.src_w + ti.sx_in) * p.src_channels;
                uint packed = 0u;
                if (p.src_channels == 4) {
                    packed = src_data[base >> 2];
                } else {
                    for (int c = 0; c < p.channels; ++c) {
                        const int s = base + c;
                        const uint b = (src_data[s >> 2] >> ((s & 3) * 8)) & 0xFFu;
                        packed |= (b << (c * 8));
                    }
                }
                crop_u8_tile[ti.dy_local_in][dx_local] = packed;
            }
        }
        barrier();

        for (int i = 0; i < 32; i += 16) {
            const int dy_local = i + ti.ly * 2 + ti.dy_half;
            const int dy = ti.dy_base + dy_local;
            const int dx0 = ti.dx_base + ti.pair_x * 2;
            if (dy < dst_h && dx0 < dst_w) {
                const uint p0 = crop_u8_tile[dy_local][ti.pair_x * 2];
                const uint p1 = crop_u8_tile[dy_local][ti.pair_x * 2 + 1];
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

    if (!swap_wh && p.channels == 3 && p.src_channels == 3 && (dst_w & 1) == 0) {
        const int wg_x0 = int(gl_WorkGroupID.x) * 64;
        const int wg_px_count = min(64, dst_w - wg_x0);
        const bool flip_x = (p.transform_id == 2 || p.transform_id == 4);
        const int sx_min = flip_x ? (p.tile_x + dst_w - wg_x0 - wg_px_count) : (p.tile_x + wg_x0);
        const int sx_max = sx_min + wg_px_count - 1;

        if (wg_px_count > 0 && sx_min >= 0 && sx_max < p.src_w) {
            const int lx = int(gl_LocalInvocationID.x);
            const int ly = int(gl_LocalInvocationID.y);
            const int dy = int(gl_GlobalInvocationID.y);
            const bool flip_y = (p.transform_id == 2 || p.transform_id == 6);
            int row_byte_align = 0;

            if (dy < dst_h) {
                const int ty = flip_y ? (dst_h - 1 - dy) : dy;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int row_byte_start = (sy * p.src_w + sx_min) * 3;
                const int w_start = row_byte_start >> 2;
                const int w_end = (row_byte_start + wg_px_count * 3 - 1) >> 2;
                const int num_words = w_end - w_start + 1;
                row_byte_align = row_byte_start & 3;

                s_row[ly][lx] = (lx < num_words) ? src_data[w_start + lx] : 0u;
                if (lx + 32 < 50) {
                    s_row[ly][lx + 32] = (lx + 32 < num_words) ? src_data[w_start + lx + 32] : 0u;
                }
            }
            barrier();

            const int x0 = wg_x0 + lx * 2;
            if (dy < dst_h && x0 < dst_w) {
                const int rel_px = flip_x ? (wg_px_count - lx * 2 - 2) : (lx * 2);
                const int byte_off = row_byte_align + rel_px * 3;
                const int rel_w = byte_off >> 2;
                const uint shift = uint((byte_off & 3) * 8);
                const uint rshift = 31u - shift;

                const uint w0 = s_row[ly][rel_w];
                const uint w1 = s_row[ly][rel_w + 1];
                const uint w2 = s_row[ly][rel_w + 2];

                const uint lo = (w0 >> shift) | ((w1 << rshift) << 1u);
                const uint hi = (w1 >> shift) | ((w2 << rshift) << 1u);

                const float rA = float(lo & 0xFFu) * inv255;
                const float gA = float((lo >> 8) & 0xFFu) * inv255;
                const float bA = float((lo >> 16) & 0xFFu) * inv255;
                const float rB = float((lo >> 24) & 0xFFu) * inv255;
                const float gB = float(hi & 0xFFu) * inv255;
                const float bB = float((hi >> 8) & 0xFFu) * inv255;

                const int word_base = (dy * dst_w + x0) >> 1;
                if (flip_x) {
                    dst_data[word_base] = packHalf2x16(vec2(rB, rA));
                    dst_data[cstep_words + word_base] = packHalf2x16(vec2(gB, gA));
                    dst_data[2 * cstep_words + word_base] = packHalf2x16(vec2(bB, bA));
                } else {
                    dst_data[word_base] = packHalf2x16(vec2(rA, rB));
                    dst_data[cstep_words + word_base] = packHalf2x16(vec2(gA, gB));
                    dst_data[2 * cstep_words + word_base] = packHalf2x16(vec2(bA, bB));
                }
            }
            return;
        }
    }

    if (!swap_wh && (p.channels == 3 || p.channels == 4) && p.src_channels == 4 && (dst_w & 1) == 0) {
        const int wg_x0 = int(gl_WorkGroupID.x) * 64;
        const int wg_px_count = min(64, dst_w - wg_x0);
        const bool flip_x = (p.transform_id == 2 || p.transform_id == 4);
        const int sx_min = flip_x ? (p.tile_x + dst_w - wg_x0 - wg_px_count) : (p.tile_x + wg_x0);
        const int sx_max = sx_min + wg_px_count - 1;

        if (wg_px_count > 0 && sx_min >= 0 && sx_max < p.src_w) {
            const int lx = int(gl_LocalInvocationID.x);
            const int ly = int(gl_LocalInvocationID.y);
            const int dy = int(gl_GlobalInvocationID.y);
            const bool flip_y = (p.transform_id == 2 || p.transform_id == 6);

            if (dy < dst_h) {
                const int ty = flip_y ? (dst_h - 1 - dy) : dy;
                const int sy = map_coord(ty, p.tile_y, p.src_h);
                const int w_start = sy * p.src_w + sx_min;
                s_row[ly][lx] = (lx < wg_px_count) ? src_data[w_start + lx] : 0u;
                s_row[ly][lx + 33] = (lx + 32 < wg_px_count) ? src_data[w_start + lx + 32] : 0u;
            }
            barrier();

            const int x0 = wg_x0 + lx * 2;
            if (dy < dst_h && x0 < dst_w) {
                const int rel_px = flip_x ? (wg_px_count - lx * 2 - 2) : (lx * 2);
                const int s0 = rel_px + (rel_px >> 5);
                const uint wA = s_row[ly][s0];
                const uint wB = s_row[ly][s0 + 1];
                const uint p0 = flip_x ? wB : wA;
                const uint p1 = flip_x ? wA : wB;

                const float r0 = float(p0 & 0xFFu) * inv255;
                const float g0 = float((p0 >> 8) & 0xFFu) * inv255;
                const float b0 = float((p0 >> 16) & 0xFFu) * inv255;
                const float r1 = float(p1 & 0xFFu) * inv255;
                const float g1 = float((p1 >> 8) & 0xFFu) * inv255;
                const float b1 = float((p1 >> 16) & 0xFFu) * inv255;

                const int word_base = (dy * dst_w + x0) >> 1;
                dst_data[word_base] = packHalf2x16(vec2(r0, r1));
                dst_data[cstep_words + word_base] = packHalf2x16(vec2(g0, g1));
                dst_data[2 * cstep_words + word_base] = packHalf2x16(vec2(b0, b1));
                if (p.channels == 4) {
                    const float a0 = float((p0 >> 24) & 0xFFu) * inv255;
                    const float a1 = float((p1 >> 24) & 0xFFu) * inv255;
                    dst_data[3 * cstep_words + word_base] = packHalf2x16(vec2(a0, a1));
                }
            }
            return;
        }
    }

    int base0;
    bool has1;
    int base1;
    int word_base;
    if (!lookup_crop_pair(dst_w, dst_h, base0, has1, base1, word_base))
        return;

    if (has1 && p.channels == 3 && p.src_channels == 3 && base1 == base0 + 3) {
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
    } else if (p.channels == 3 && p.src_channels == 4) {
        const uint w0 = src_data[base0 >> 2];
        const float r0 = float(w0 & 0xFFu) * inv255;
        const float g0 = float((w0 >> 8) & 0xFFu) * inv255;
        const float b0 = float((w0 >> 16) & 0xFFu) * inv255;
        float r1 = 0.0;
        float g1 = 0.0;
        float b1 = 0.0;
        if (has1) {
            const uint w1 = src_data[base1 >> 2];
            r1 = float(w1 & 0xFFu) * inv255;
            g1 = float((w1 >> 8) & 0xFFu) * inv255;
            b1 = float((w1 >> 16) & 0xFFu) * inv255;
        }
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
// For RGB (channels == 3) and RGBA (channels == 4) with even cstep: unpacks
// 1 fp16 pair per channel into 8.25 KiB workgroup shared memory (512 pixels),
// synchronizes, and performs coalesced HWC float stores. Fallback handles
// other channel counts or odd cstep.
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

shared float s_buf[2112];
)" UPIX_GLSL_LOAD_HALF R"(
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
            const int row = (lid >> 4) * 97 + (lid & 15) * 6;
            s_buf[row + 0] = r.x;
            s_buf[row + 1] = g.x;
            s_buf[row + 2] = b.x;
            s_buf[row + 3] = r.y;
            s_buf[row + 4] = g.y;
            s_buf[row + 5] = b.y;
        }

        barrier();

        const int wg_px_base = int(gl_WorkGroupID.x) * 512;
        const int dst_wg_base = wg_px_base * 3;
        const int total_floats = plane * 3;
        for (int i = 0; i < 6; ++i) {
            const int s_idx = i * 256 + lid;
            const int g_idx = dst_wg_base + s_idx;
            if (g_idx < total_floats) {
                const int block32 = s_idx >> 5;
                const int q3 = int(uint(block32) / 3u);
                const int r3 = block32 - q3 * 3;
                dst_data[g_idx] = s_buf[q3 * 97 + r3 * 32 + (lid & 31)];
            }
        }
        return;
    }

    if (p.channels == 4 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        if (e0 < plane) {
            const int cstep_words = p.cstep >> 1;
            const vec2 r = unpackHalf2x16(src_data[q]);
            const vec2 g = unpackHalf2x16(src_data[cstep_words + q]);
            const vec2 b = unpackHalf2x16(src_data[2 * cstep_words + q]);
            const vec2 a = unpackHalf2x16(src_data[3 * cstep_words + q]);
            const int b0 = lid * 8 + (lid >> 2);
            s_buf[b0 + 0] = r.x;
            s_buf[b0 + 1] = g.x;
            s_buf[b0 + 2] = b.x;
            s_buf[b0 + 3] = a.x;
            s_buf[b0 + 4] = r.y;
            s_buf[b0 + 5] = g.y;
            s_buf[b0 + 6] = b.y;
            s_buf[b0 + 7] = a.y;
        }

        barrier();

        const int wg_px_base = int(gl_WorkGroupID.x) * 512;
        const int dst_wg_base = wg_px_base * 4;
        const int total_floats = plane * 4;
        for (int i = 0; i < 8; ++i) {
            const int s_idx = i * 256 + lid;
            const int g_idx = dst_wg_base + s_idx;
            if (g_idx < total_floats) {
                dst_data[g_idx] = s_buf[s_idx + (s_idx >> 5)];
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
// For RGB (channels == 3) with even cstep: stages 512 fp16-pair words per plane
// coalesced through shared memory, quantizes 4 pixels per lane into 3 packed
// uint32 words in shared memory, and issues coalesced uint32 stores.
// For RGBA (channels == 4): stages 128 fp16-pair words per plane coalesced and
// writes one packed RGBA uint32 word per lane without integer division or byte loops.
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

shared uint s_in[3][528];
shared uint s_out[768];

uint qbyte(float val)
{
    const float v = clamp(val * 255.0, 0.0, 255.0);
    return clamp(uint(floor(v + 0.5)), 0u, 255u);
}
)" UPIX_GLSL_LOAD_HALF R"(
void main()
{
    const int plane = p.w * p.h;
    if (plane <= 0) {
        return;
    }

    if (p.channels == 3 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_id = int(gl_WorkGroupID.x);
        const int plane_words = (plane + 1) >> 1;
        const int cstep_words = p.cstep >> 1;
        const int wg_q_base = wg_id * 512;

        for (int i = 0; i < 2; ++i) {
            const int q_local = i * 256 + lid;
            const int q_global = wg_q_base + q_local;
            const int s_idx = q_local + (q_local >> 5);
            const bool valid_q = (q_global < plane_words);
            s_in[0][s_idx] = valid_q ? src_data[q_global] : 0u;
            s_in[1][s_idx] = valid_q ? src_data[cstep_words + q_global] : 0u;
            s_in[2][s_idx] = valid_q ? src_data[2 * cstep_words + q_global] : 0u;
        }
        barrier();

        const int px0 = wg_id * 1024 + lid * 4;
        uint w0 = 0u, w1 = 0u, w2 = 0u;
        if (px0 < plane) {
            const int s0 = lid * 2 + (lid >> 4);
            const vec2 r01 = unpackHalf2x16(s_in[0][s0]);
            const vec2 g01 = unpackHalf2x16(s_in[1][s0]);
            const vec2 b01 = unpackHalf2x16(s_in[2][s0]);

            const bool has1 = (px0 + 1 < plane);
            const bool has2 = (px0 + 2 < plane);
            const bool has3 = (px0 + 3 < plane);

            const uint r0 = qbyte(r01.x);
            const uint g0 = qbyte(g01.x);
            const uint b0 = qbyte(b01.x);
            const uint r1 = has1 ? qbyte(r01.y) : 0u;
            const uint g1 = has1 ? qbyte(g01.y) : 0u;
            const uint b1 = has1 ? qbyte(b01.y) : 0u;

            uint r2 = 0u, g2 = 0u, b2 = 0u;
            uint r3 = 0u, g3 = 0u, b3 = 0u;
            if (has2) {
                const vec2 r23 = unpackHalf2x16(s_in[0][s0 + 1]);
                const vec2 g23 = unpackHalf2x16(s_in[1][s0 + 1]);
                const vec2 b23 = unpackHalf2x16(s_in[2][s0 + 1]);
                r2 = qbyte(r23.x);
                g2 = qbyte(g23.x);
                b2 = qbyte(b23.x);
                if (has3) {
                    r3 = qbyte(r23.y);
                    g3 = qbyte(g23.y);
                    b3 = qbyte(b23.y);
                }
            }

            w0 = r0 | (g0 << 8) | (b0 << 16) | (r1 << 24);
            w1 = g1 | (b1 << 8) | (r2 << 16) | (g2 << 24);
            w2 = b2 | (r3 << 8) | (g3 << 16) | (b3 << 24);
        }

        const int ob = lid * 3;
        s_out[ob + 0] = w0;
        s_out[ob + 1] = w1;
        s_out[ob + 2] = w2;
        barrier();

        const int total_words = (plane * 3 + 3) >> 2;
        const int wg_word_base = wg_id * 768;
        for (int i = 0; i < 3; ++i) {
            const int w_local = i * 256 + lid;
            const int w_global = wg_word_base + w_local;
            if (w_global < total_words) {
                dst_data[w_global] = s_out[w_local];
            }
        }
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

        const uint r0 = qbyte(load_half(px0));
        const uint g0 = qbyte(load_half(p.cstep + px0));
        const uint b0 = qbyte(load_half(2 * p.cstep + px0));
        uint r1 = 0u, g1 = 0u, b1 = 0u;
        uint r2 = 0u, g2 = 0u, b2 = 0u;
        uint r3 = 0u, g3 = 0u, b3 = 0u;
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

        dst_data[wbase + 0] = r0 | (g0 << 8) | (b0 << 16) | (r1 << 24);
        if (wbase + 1 < total_words) {
            dst_data[wbase + 1] = g1 | (b1 << 8) | (r2 << 16) | (g2 << 24);
        }
        if (wbase + 2 < total_words) {
            dst_data[wbase + 2] = b2 | (r3 << 8) | (g3 << 16) | (b3 << 24);
        }
        return;
    }

    if (p.channels == 4 && ((p.cstep & 1) == 0)) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_id = int(gl_WorkGroupID.x);
        const int plane_words = (plane + 1) >> 1;
        const int cstep_words = p.cstep >> 1;

        if (lid < 128) {
            const int q_global = wg_id * 128 + lid;
            const bool valid_q = (q_global < plane_words);
            s_out[0 * 128 + lid] = valid_q ? src_data[q_global] : 0u;
            s_out[1 * 128 + lid] = valid_q ? src_data[cstep_words + q_global] : 0u;
            s_out[2 * 128 + lid] = valid_q ? src_data[2 * cstep_words + q_global] : 0u;
            s_out[3 * 128 + lid] = valid_q ? src_data[3 * cstep_words + q_global] : 0u;
        }
        barrier();

        const int px = wg_id * 256 + lid;
        if (px < plane) {
            const int hw_idx = lid >> 1;
            const vec2 vr = unpackHalf2x16(s_out[0 * 128 + hw_idx]);
            const vec2 vg = unpackHalf2x16(s_out[1 * 128 + hw_idx]);
            const vec2 vb = unpackHalf2x16(s_out[2 * 128 + hw_idx]);
            const vec2 va = unpackHalf2x16(s_out[3 * 128 + hw_idx]);
            const bool hi = (lid & 1) != 0;
            const uint r = qbyte(hi ? vr.y : vr.x);
            const uint g = qbyte(hi ? vg.y : vg.x);
            const uint b = qbyte(hi ? vb.y : vb.x);
            const uint a = qbyte(hi ? va.y : va.x);
            dst_data[px] = r | (g << 8) | (b << 16) | (a << 24);
        }
        return;
    }

    if (p.channels == 4) {
        const int px = int(gl_GlobalInvocationID.x);
        if (px >= plane) {
            return;
        }
        const uint r = qbyte(load_half(px));
        const uint g = qbyte(load_half(p.cstep + px));
        const uint b = qbyte(load_half(2 * p.cstep + px));
        const uint a = qbyte(load_half(3 * p.cstep + px));
        dst_data[px] = r | (g << 8) | (b << 16) | (a << 24);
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

inline constexpr const char* kClearComp = R"(
#version 450

// Fused accumulator + weight zeroing kernel. Uses grid-stride loops so
// adjacent warp lanes store contiguous 4-byte floats in a single dispatch.
layout (binding = 0) writeonly buffer acc_blob { float acc_data[]; };
layout (binding = 1) writeonly buffer weight_blob { float weight_data[]; };

layout (push_constant) uniform parameter
{
    int acc_total;
    int weight_total;
} p;

void main()
{
    const uint gid = gl_GlobalInvocationID.x;
    const uint stride = gl_NumWorkGroups.x * gl_WorkGroupSize.x;

    if (p.acc_total > 0) {
        const uint acc_n = uint(p.acc_total);
        for (uint i = gid; i < acc_n; i += stride) {
            acc_data[i] = 0.0;
        }
    }
    if (p.weight_total > 0) {
        const uint weight_n = uint(p.weight_total);
        for (uint i = gid; i < weight_n; i += stride) {
            weight_data[i] = 0.0;
        }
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
)" UPIX_GLSL_FWD_DIHEDRAL UPIX_GLSL_LOAD_HALF R"(
shared float s_blend[8][264];
shared float s_w[8][65];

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
    const int gy = p.y_start + ly;
    const int out_py = p.out_y + gy;
    const int src_y = p.src_offset_y + gy;

    if (p.channels == 3 || p.channels == 4) {
        const int lx = int(gl_LocalInvocationID.x);
        const int l_y = int(gl_LocalInvocationID.y);
        const bool row_valid = (ly < p.clipped_h && out_py >= 0 && out_py < p.out_h && src_y >= 0 && src_y < p.src_h);

        const int gx1 = gx0 + 1;
        const int out_px0 = p.out_x + gx0;
        const int out_px1 = p.out_x + gx1;
        const int src_x0 = p.src_offset_x + gx0;
        const int src_x1 = p.src_offset_x + gx1;

        const bool valid0 =
            row_valid && (gx0 < p.tile_w && out_px0 >= 0 && out_px0 < p.out_w && src_x0 >= 0 && src_x0 < p.src_w);
        const bool valid1 =
            row_valid && (gx1 < p.tile_w && out_px1 >= 0 && out_px1 < p.out_w && src_x1 >= 0 && src_x1 < p.src_w);

        float r0 = 0.0, g0 = 0.0, b0 = 0.0, a0 = 0.0;
        float r1 = 0.0, g1 = 0.0, b1 = 0.0, a1 = 0.0;
        float w0 = 0.0, w1 = 0.0;

        if (valid0 || valid1) {
            const float wy = blend_weight(gy, p.tile_h, p.overlap, p.out_y, p.out_h) * p.weight_scale;
            w0 = valid0 ? blend_weight(gx0, p.tile_w, p.overlap, p.out_x, p.out_w) * wy : 0.0;
            w1 = valid1 ? blend_weight(gx1, p.tile_w, p.overlap, p.out_x, p.out_w) * wy : 0.0;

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

            if (valid0 && valid1 && (src_xy1 == src_xy0 + 1) && ((src_xy0 & 1) == 0) && ((p.src_cstep & 1) == 0)) {
                const int word_xy = src_xy0 >> 1;
                const int cstep_words = p.src_cstep >> 1;
                const vec2 vr = unpackHalf2x16(src_data[word_xy]);
                const vec2 vg = unpackHalf2x16(src_data[cstep_words + word_xy]);
                const vec2 vb = unpackHalf2x16(src_data[2 * cstep_words + word_xy]);
                r0 = vr.x * w0;
                g0 = vg.x * w0;
                b0 = vb.x * w0;
                r1 = vr.y * w1;
                g1 = vg.y * w1;
                b1 = vb.y * w1;
                if (p.channels == 4) {
                    const vec2 va = unpackHalf2x16(src_data[3 * cstep_words + word_xy]);
                    a0 = va.x * w0;
                    a1 = va.y * w1;
                }
            } else if (valid0 && valid1 && (src_xy1 == src_xy0 - 1) && ((src_xy1 & 1) == 0) &&
                       ((p.src_cstep & 1) == 0)) {
                const int word_xy = src_xy1 >> 1;
                const int cstep_words = p.src_cstep >> 1;
                const vec2 vr = unpackHalf2x16(src_data[word_xy]);
                const vec2 vg = unpackHalf2x16(src_data[cstep_words + word_xy]);
                const vec2 vb = unpackHalf2x16(src_data[2 * cstep_words + word_xy]);
                r0 = vr.y * w0;
                g0 = vg.y * w0;
                b0 = vb.y * w0;
                r1 = vr.x * w1;
                g1 = vg.x * w1;
                b1 = vb.x * w1;
                if (p.channels == 4) {
                    const vec2 va = unpackHalf2x16(src_data[3 * cstep_words + word_xy]);
                    a0 = va.y * w0;
                    a1 = va.x * w1;
                }
            } else {
                if (valid0) {
                    r0 = load_half(src_xy0) * w0;
                    g0 = load_half(p.src_cstep + src_xy0) * w0;
                    b0 = load_half(2 * p.src_cstep + src_xy0) * w0;
                    if (p.channels == 4) {
                        a0 = load_half(3 * p.src_cstep + src_xy0) * w0;
                    }
                }
                if (valid1) {
                    r1 = load_half(src_xy1) * w1;
                    g1 = load_half(p.src_cstep + src_xy1) * w1;
                    b1 = load_half(2 * p.src_cstep + src_xy1) * w1;
                    if (p.channels == 4) {
                        a1 = load_half(3 * p.src_cstep + src_xy1) * w1;
                    }
                }
            }
        }

        if (p.channels == 3) {
            const int hw = lx >> 4;
            const int s_base = hw * 97 + (lx & 15) * 6;
            s_blend[l_y][s_base + 0] = r0;
            s_blend[l_y][s_base + 1] = g0;
            s_blend[l_y][s_base + 2] = b0;
            s_blend[l_y][s_base + 3] = r1;
            s_blend[l_y][s_base + 4] = g1;
            s_blend[l_y][s_base + 5] = b1;
        } else {
            const int s_base = lx * 8 + (lx >> 2);
            s_blend[l_y][s_base + 0] = r0;
            s_blend[l_y][s_base + 1] = g0;
            s_blend[l_y][s_base + 2] = b0;
            s_blend[l_y][s_base + 3] = a0;
            s_blend[l_y][s_base + 4] = r1;
            s_blend[l_y][s_base + 5] = g1;
            s_blend[l_y][s_base + 6] = b1;
            s_blend[l_y][s_base + 7] = a1;
        }
        const int w_base = lx * 2 + (lx >> 4);
        s_w[l_y][w_base] = w0;
        s_w[l_y][w_base + 1] = w1;

        barrier();

        if (row_valid) {
            const int wg_gx0 = int(gl_WorkGroupID.x) * 64;
            const int k_lo = max(0, max(-p.out_x - wg_gx0, -p.src_offset_x - wg_gx0));
            const int k_hi =
                min(64, min(p.tile_w - wg_gx0, min(p.out_w - p.out_x - wg_gx0, p.src_w - p.src_offset_x - wg_gx0)));
            const int f_lo = k_lo * p.channels;
            const int f_hi = k_hi * p.channels;
            const int dst_row_base = (out_py - p.dst_row0) * p.out_w;
            const int dst_wg_px_base = dst_row_base + p.out_x + wg_gx0;
            const int dst_wg_float_base = dst_wg_px_base * p.channels;

            if (p.channels == 3) {
                for (int h_idx = 0; h_idx < 2; ++h_idx) {
                    for (int chunk = 0; chunk < 3; ++chunk) {
                        const int col = chunk * 32 + lx;
                        const int f = h_idx * 96 + col;
                        if (f >= f_lo && f < f_hi) {
                            dst_data[dst_wg_float_base + f] += s_blend[l_y][h_idx * 97 + col];
                        }
                    }
                }
            } else {
                for (int chunk = 0; chunk < 8; ++chunk) {
                    const int f = chunk * 32 + lx;
                    if (f >= f_lo && f < f_hi) {
                        dst_data[dst_wg_float_base + f] += s_blend[l_y][chunk * 33 + lx];
                    }
                }
            }

            if (lx >= k_lo && lx < k_hi) {
                weight_data[dst_wg_px_base + lx] += s_w[l_y][lx];
            }
            const int lx32 = lx + 32;
            if (lx32 >= k_lo && lx32 < k_hi) {
                weight_data[dst_wg_px_base + lx32] += s_w[l_y][lx32 + 1];
            }
        }
        return;
    }

    if (gx0 >= p.tile_w || ly >= p.clipped_h)
        return;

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
                const float v0 = load_half(c * p.src_cstep + src_xy0);
                dst_data[dst_base0 + c] += v0 * w0;
            }
            if (valid1) {
                const float v1 = load_half(c * p.src_cstep + src_xy1);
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
)" UPIX_GLSL_FWD_DIHEDRAL UPIX_GLSL_LOAD_HALF R"(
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
            if (c + 1 < p.channels) {
                barrier();
            }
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

#undef UPIX_GLSL_LOAD_HALF
#undef UPIX_GLSL_FWD_DIHEDRAL
#undef UPIX_GLSL_CROP_INDEX_HELPERS
#undef UPIX_GLSL_INV_DIHEDRAL
#undef UPIX_GLSL_MAP_COORD
#undef UPIX_GLSL_CROP_PUSH_CONSTANTS

inline constexpr const char* kNormalizeByWeightComp = R"(
#version 450

// Per-pixel weight normalization over HWC fp32. Dispatch: 1D over
// (total_pixels, 1, 1), local_size = (256, 1, 1); for RGB (channels == 3) and
// RGBA (channels == 4), stages 256 inverse weights in shared memory and
// executes 3 or 4 coalesced 256-float passes over dst_data.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) buffer dst_blob { float dst_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
} p;

shared float s_inv_w[256];

void main()
{
    if (p.channels == 3 || p.channels == 4) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_px_base = int(gl_WorkGroupID.x) * 256;
        const int px = wg_px_base + lid;
        float inv_w = 0.0;
        if (px < p.total_pixels) {
            const float w = weight_data[px];
            if (w > 1e-6) {
                inv_w = 1.0 / w;
            }
        }
        s_inv_w[lid] = inv_w;

        barrier();

        if (p.channels == 3) {
            const int total_floats = p.total_pixels * 3;
            const int wg_float_base = wg_px_base * 3;
            for (int i = 0; i < 3; ++i) {
                const int f_local = i * 256 + lid;
                const int g_idx = wg_float_base + f_local;
                if (g_idx < total_floats) {
                    const float scale = s_inv_w[int((uint(f_local) * 21846u) >> 16)];
                    dst_data[g_idx] = (scale > 0.0) ? (dst_data[g_idx] * scale) : 0.0;
                }
            }
        } else {
            const int total_floats = p.total_pixels * 4;
            const int wg_float_base = wg_px_base * 4;
            for (int i = 0; i < 4; ++i) {
                const int f_local = i * 256 + lid;
                const int g_idx = wg_float_base + f_local;
                if (g_idx < total_floats) {
                    const float scale = s_inv_w[f_local >> 2];
                    dst_data[g_idx] = (scale > 0.0) ? (dst_data[g_idx] * scale) : 0.0;
                }
            }
        }
        return;
    }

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

inline constexpr const char* kNormalizeByWeightToDstComp = R"(
#version 450

// Per-pixel weight normalization over HWC fp32 writing directly into a
// separate output buffer (e.g. host-visible staging VkMat). Dispatch: 1D over
// (total_pixels, 1, 1), local_size = (256, 1, 1); for RGB (channels == 3),
// stages 256 inverse weights in shared memory and executes three coalesced
// 256-float passes from src_data into dst_data.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };
layout (binding = 2) writeonly buffer dst_blob { float dst_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
} p;

shared float s_inv_w[256];

void main()
{
    if (p.channels == 3) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_px_base = int(gl_WorkGroupID.x) * 256;
        const int px = wg_px_base + lid;
        float inv_w = 0.0;
        if (px < p.total_pixels) {
            const float w = weight_data[px];
            if (w > 1e-6) {
                inv_w = 1.0 / w;
            }
        }
        s_inv_w[lid] = inv_w;

        barrier();

        const int total_floats = p.total_pixels * 3;
        const int wg_float_base = wg_px_base * 3;
        for (int i = 0; i < 3; ++i) {
            const int f_local = i * 256 + lid;
            const int g_idx = wg_float_base + f_local;
            if (g_idx < total_floats) {
                const float scale = s_inv_w[int(uint(f_local) / 3u)];
                dst_data[g_idx] = (scale > 0.0) ? (src_data[g_idx] * scale) : 0.0;
            }
        }
        return;
    }

    const int gx = int(gl_GlobalInvocationID.x);
    if (gx >= p.total_pixels)
        return;

    const float w = weight_data[gx];
    const int base = gx * p.channels;
    if (w <= 1e-6) {
        for (int c = 0; c < p.channels; ++c) {
            dst_data[base + c] = 0.0;
        }
        return;
    }

    const float inv_w = 1.0 / w;
    for (int c = 0; c < p.channels; ++c) {
        dst_data[base + c] = src_data[base + c] * inv_w;
    }
}
)";

inline constexpr const char* kNormalizeQuantizeByWeightComp = R"(
#version 450

// HWC fp32 accumulation + per-pixel weight -> HWC u8-as-u32-words.
// For channels == 3 (dominant RGB path): each workgroup (256 threads) covers
// 1024 RGB pixels in four 256-pixel quarters with coalesced weight/float loads,
// bank-conflict-free shared-memory byte packing, and coalesced uint32 stores.
// For channels == 4 && out_ch == 4 (RGBA path): each workgroup covers 256 RGBA
// pixels, stages 256 scales, quantizes 4 coalesced 256-float passes into
// shared memory, and packs one coalesced uint32 word per pixel.
// Dispatch: (total_pixels + 3) / 4 for channels == 3 && out_ch in {3, 4};
// total_pixels for channels == 4 && out_ch == 4; otherwise
// (total_pixels * out_ch + 3) / 4.
//
// The sources stay readonly: adjacent invocations read the same weight, so
// clearing them here would race (a byte whose neighbour ran first quantizes
// against a zeroed weight). Slot reuse instead relies on dedicated clear
// submits/commands in the queue pipeline — never an in-command clear of these
// SSBOs after quantize.
layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout (binding = 0) readonly buffer src_blob { float src_data[]; };
layout (binding = 1) readonly buffer weight_blob { float weight_data[]; };
layout (binding = 2) writeonly buffer dst_blob { uint dst_data[]; };

layout (push_constant) uniform parameter
{
    int total_pixels;
    int channels;
    int out_channels;
} p;

shared float s_scale[256];
shared uint s_q[1056];

uint qbyte_scaled(float val, float scale)
{
    const float v = clamp(val * scale, 0.0, 255.0);
    return clamp(uint(floor(v + 0.5)), 0u, 255u);
}

void main()
{
    const int out_ch = (p.out_channels > 0) ? p.out_channels : p.channels;

    if (p.channels == 3 && (out_ch == 3 || out_ch == 4)) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_id = int(gl_WorkGroupID.x);
        const int wg_px_base = wg_id * 1024;
        const int total_floats = p.total_pixels * 3;
        const int total_words = (total_floats + 3) >> 2;

        for (int qtr = 0; qtr < 4; ++qtr) {
            const int qtr_px_base = wg_px_base + qtr * 256;
            if (qtr_px_base >= p.total_pixels) {
                break;
            }

            const int px = qtr_px_base + lid;
            float sc = 0.0;
            if (px < p.total_pixels) {
                const float w = weight_data[px];
                if (w > 1e-6) {
                    sc = 255.0 / w;
                }
            }
            s_scale[lid] = sc;

            barrier();

            const int qtr_float_base = qtr_px_base * 3;
            for (int i = 0; i < 3; ++i) {
                const int f_local = i * 256 + lid;
                const int g_idx = qtr_float_base + f_local;
                uint qv = 0u;
                if (g_idx < total_floats) {
                    const float scale = s_scale[int((uint(f_local) * 21846u) >> 16)];
                    if (scale > 0.0) {
                        qv = qbyte_scaled(src_data[g_idx], scale);
                    }
                }
                const int s_idx = (out_ch == 3) ? (f_local + (f_local >> 5)) : f_local;
                s_q[s_idx] = qv;
            }

            barrier();

            if (out_ch == 4) {
                if (px < p.total_pixels) {
                    const int b0 = lid * 3;
                    const uint r = s_q[b0 + 0];
                    const uint g_ch = s_q[b0 + 1];
                    const uint b = s_q[b0 + 2];
                    dst_data[px] = r | (g_ch << 8) | (b << 16);
                }
            } else if (lid < 192) {
                const int w_idx = wg_id * 768 + qtr * 192 + lid;
                if (w_idx < total_words) {
                    const int b0 = lid * 4;
                    const int b1 = b0 + 1;
                    const int b2 = b0 + 2;
                    const int b3 = b0 + 3;
                    const uint v0 = s_q[b0 + (b0 >> 5)];
                    const uint v1 = s_q[b1 + (b1 >> 5)];
                    const uint v2 = s_q[b2 + (b2 >> 5)];
                    const uint v3 = s_q[b3 + (b3 >> 5)];
                    dst_data[w_idx] = v0 | (v1 << 8) | (v2 << 16) | (v3 << 24);
                }
            }

            if (qtr < 3) {
                barrier();
            }
        }
        return;
    }

    if (p.channels == 4 && out_ch == 4) {
        const int lid = int(gl_LocalInvocationID.x);
        const int wg_px_base = int(gl_WorkGroupID.x) * 256;
        const int px = wg_px_base + lid;
        float sc = 0.0;
        if (px < p.total_pixels) {
            const float w = weight_data[px];
            if (w > 1e-6) {
                sc = 255.0 / w;
            }
        }
        s_scale[lid] = sc;

        barrier();

        const int total_floats = p.total_pixels * 4;
        const int wg_float_base = wg_px_base * 4;
        for (int i = 0; i < 4; ++i) {
            const int f_local = i * 256 + lid;
            const int g_idx = wg_float_base + f_local;
            uint qv = 0u;
            if (g_idx < total_floats) {
                const float scale = s_scale[f_local >> 2];
                if (scale > 0.0) {
                    qv = qbyte_scaled(src_data[g_idx], scale);
                }
            }
            s_q[f_local + (f_local >> 5)] = qv;
        }

        barrier();

        if (px < p.total_pixels) {
            const int b0 = lid * 4 + (lid >> 3);
            const uint r = s_q[b0 + 0];
            const uint g_ch = s_q[b0 + 1];
            const uint b = s_q[b0 + 2];
            const uint a = s_q[b0 + 3];
            dst_data[px] = r | (g_ch << 8) | (b << 16) | (a << 24);
        }
        return;
    }

    const int q = int(gl_GlobalInvocationID.x);
    const int total_bytes = p.total_pixels * out_ch;
    if (total_bytes <= 0 || uint(q) * 4u >= uint(total_bytes)) {
        return;
    }

    uint word = 0u;
    for (int j = 3; j >= 0; --j) {
        const int e = q * 4 + j;
        if (e >= total_bytes) {
            continue;
        }
        const int px = e / out_ch;
        const int c = e - px * out_ch;
        uint b = 0u;
        if (c < p.channels) {
            const float w = weight_data[px];
            if (w > 1e-6) {
                b = qbyte_scaled(src_data[px * p.channels + c], 255.0 / w);
            }
        }
        word |= b << (j * 8);
    }
    dst_data[q] = word;
}
)";

// Shared compile-time GLSL fragments composed by kGroupNormComp,
// kGroupNormPack4Comp, and kGroupNormPack8Comp. Scoped to this section and
// #undef'd immediately after kGroupNormPack8Comp.
#define UPIX_GROUPNORM_GLSL_PREAMBLE                                                                                   \
    R"(
#version 450

#if NCNN_subgroup_ops
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_arithmetic : enable
#endif

layout (local_size_x = 256, local_size_y = 1, local_size_z = 1) in;
)"

#define UPIX_GROUPNORM_GLSL_COMMON_DECLS                                                                               \
    R"(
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
)"

#define UPIX_GROUPNORM_GLSL_LOAD_WEIGHT4                                                                               \
    R"(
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
)"

#define UPIX_GROUPNORM_GLSL_REDUCE_SHARED                                                                              \
    R"(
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
)"

#define UPIX_GROUPNORM_GLSL_MAIN_SETUP                                                                                 \
    R"(
void main()
{
    const uint tid      = gl_LocalInvocationID.x;
    const uint block_id = gl_GlobalInvocationID.y;
    const uint g        = gl_GlobalInvocationID.z;

    const uint total_slices = p.channels_g * p.h;
    const uint base_slices  = total_slices / p.n_blocks;
    const uint rem_slices   = total_slices % p.n_blocks;
    const uint slice_start  = block_id * base_slices + min(block_id, rem_slices);
    const uint slice_stop   = slice_start + base_slices + (block_id < rem_slices ? 1u : 0u);
    const uint q_start      = slice_start / p.h;
    const uint q_end        = (slice_stop > slice_start) ? ((slice_stop + p.h - 1u) / p.h) : q_start;
)"

#define UPIX_GROUPNORM_GLSL_REDUCE_EPILOGUE                                                                            \
    R"(
        reduceShared(s, sq);
        if (p.mode == 0u)
        {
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
        if (gl_SubgroupID == 0u && subgroupElect())
#else
        if (tid == 0u)
#endif
        {
            const float m = s_sum[0] * p.inv_count;
            const float v = max(s_sq[0] * p.inv_count - m * m, 0.0);
            s_sum[0] = m;
            s_sq[0]  = inversesqrt(v + p.eps);
        }
        barrier();
    }
    else
    {
)"

#define UPIX_GROUPNORM_GLSL_REDUCE_STATS                                                                               \
    R"(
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
            float ps = 0.0;
            float psq = 0.0;
            for (uint i = tid; i < p.n_blocks; i += 256u)
            {
                const uint off = (g * p.n_blocks + i) * 2u;
                ps  += stats_data[off + 0u];
                psq += stats_data[off + 1u];
            }
            reduceShared(ps, psq);
            if (tid == 0u)
            {
                const float m = s_sum[0] * p.inv_count;
                const float v = max(s_sq[0] * p.inv_count - m * m, 0.0);
                s_sum[0] = m;
                s_sq[0]  = inversesqrt(v + p.eps);
            }
            barrier();
        }
#endif
    }

    const float mean = s_sum[0];
    const float rstd = s_sq[0];
)"

// GroupNorm over a CHW blob in elempack-1 storage: fp16-as-u32-words when the
// pack variant has NCNN_fp16_storage, plain fp32 words otherwise. Upstream
// ncnn ships no Vulkan GroupNorm (CPU-only layer), so every GroupNorm inside a
// GPU graph forces a device round-trip plus a full queue drain per call —
// RealPLKSR carries 28 per tile. The engine registers a Layer that runs this
// shader in-place instead.
//
// Dispatch modes share one pipeline, selected by p.mode:
//   0 = chunked reduce: n_blocks 256-wide WGs per group partition [0, channels_g * h),
//                       sum (sum, sqsum) over their channel-row slices, and write
//                       partials to stats_data[(g * n_blocks + b) * 2].
//   1 = fused single:   n_blocks == 1 WG per group reduces in shared memory, computes
//                       [mean, rstd], and normalizes in place without stats_data.
//   2 = normalize:      same n_blocks WGs per group load the n_blocks partials for
//                       their group, reduce them in shared memory to [mean, rstd],
//                       and normalize their channel-row slices in place.
// Whole-word write ownership is kept over absolute buffer elements, so words
// that straddle a row or channel boundary (odd w / 1D / 2D) are still written
// exactly once with exact per-element group stats and channel weights.
inline constexpr const char* kGroupNormComp = UPIX_GROUPNORM_GLSL_PREAMBLE R"(
layout (binding = 0) readonly buffer bottom_blob { uint bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uint top_data[]; };)" UPIX_GROUPNORM_GLSL_COMMON_DECLS R"(
#if !NCNN_fp16_storage
float load_elem(uint e)
{
    return uintBitsToFloat(bottom_data[e]);
}
#endif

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
)" UPIX_GROUPNORM_GLSL_REDUCE_SHARED UPIX_GROUPNORM_GLSL_MAIN_SETUP R"(
    const uint plane = p.w * p.h;
    const uint block_begin = g * p.channels_g * p.cstep;

    if (p.mode != 2u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = q_start; q < q_end; q++)
        {
            const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
            const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
            const uint seg_begin = block_begin + q * p.cstep + row_start * p.w;
            const uint seg_end   = block_begin + q * p.cstep + row_stop * p.w;
#if NCNN_fp16_storage
            if ((seg_begin & 1u) != 0u && seg_begin < seg_end && tid == 0u)
            {
                const float v = unpackHalf2x16(bottom_data[seg_begin >> 1]).y;
                s  += v;
                sq += v * v;
            }
            const uint e_pair_begin = seg_begin + (seg_begin & 1u);
            const uint e_pair_end   = seg_end & ~1u;
            for (uint e0 = e_pair_begin + 2u * tid; e0 < e_pair_end; e0 += 512u)
            {
                const vec2 v = unpackHalf2x16(bottom_data[e0 >> 1]);
                s  += v.x + v.y;
                sq += dot(v, v);
            }
            if ((seg_end & 1u) != 0u && e_pair_end >= e_pair_begin && tid == 0u)
            {
                const float v = unpackHalf2x16(bottom_data[e_pair_end >> 1]).x;
                s  += v;
                sq += v * v;
            }
#else
            for (uint e = seg_begin + tid; e < seg_end; e += 256u)
            {
                const float v = load_elem(e);
                s  += v;
                sq += v * v;
            }
#endif
        })" UPIX_GROUPNORM_GLSL_REDUCE_EPILOGUE UPIX_GROUPNORM_GLSL_REDUCE_STATS R"(
    for (uint q = q_start; q < q_end; q++)
    {
        const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
        const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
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
            const vec2 v = unpackHalf2x16(bottom_data[e0 >> 1]);
            const float n0 = fma(v.x, scale_c, bias_c);
            float n1 = 0.0;
            const uint e1 = e0 + 1u;
            const uint off1 = e1 - c * p.cstep;
            if (e1 < chan_end && off1 < plane)
            {
                n1 = fma(v.y, scale_c, bias_c);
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
                n1 = fma(v.y, scale1, bias1);
            }
            top_data[e0 >> 1] = packHalf2x16(vec2(n0, n1));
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
inline constexpr const char* kGroupNormPack4Comp = UPIX_GROUPNORM_GLSL_PREAMBLE R"(
#if NCNN_fp16_storage
layout (binding = 0) readonly buffer bottom_blob { uvec2 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uvec2 top_data[]; };
#else
layout (binding = 0) readonly buffer bottom_blob { vec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { vec4 top_data[]; };
#endif)" UPIX_GROUPNORM_GLSL_COMMON_DECLS R"(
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
)" UPIX_GROUPNORM_GLSL_LOAD_WEIGHT4 UPIX_GROUPNORM_GLSL_REDUCE_SHARED UPIX_GROUPNORM_GLSL_MAIN_SETUP R"(
    if (p.mode != 2u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = q_start; q < q_end; q++)
        {
            const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
            const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
            const uint seg_begin = (g * p.channels_g + q) * p.cstep + row_start * p.w;
            const uint seg_end   = (g * p.channels_g + q) * p.cstep + row_stop * p.w;
            for (uint e = seg_begin + tid; e < seg_end; e += 256u)
            {
                const vec4 v = load_elem4(e);
                s  += v.x + v.y + v.z + v.w;
                sq += dot(v, v);
            }
        })" UPIX_GROUPNORM_GLSL_REDUCE_EPILOGUE UPIX_GROUPNORM_GLSL_REDUCE_STATS R"(
    for (uint q = q_start; q < q_end; q++)
    {
        const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
        const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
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
inline constexpr const char* kGroupNormPack8Comp = UPIX_GROUPNORM_GLSL_PREAMBLE R"(
#if NCNN_fp16_storage
layout (binding = 0) readonly buffer bottom_blob { uvec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { uvec4 top_data[]; };
#else
layout (binding = 0) readonly buffer bottom_blob { vec4 bottom_data[]; };
layout (binding = 1) writeonly buffer top_blob { vec4 top_data[]; };
#endif)" UPIX_GROUPNORM_GLSL_COMMON_DECLS R"(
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
)" UPIX_GROUPNORM_GLSL_LOAD_WEIGHT4 UPIX_GROUPNORM_GLSL_REDUCE_SHARED UPIX_GROUPNORM_GLSL_MAIN_SETUP R"(
    if (p.mode != 2u)
    {
        float s = 0.0;
        float sq = 0.0;
        for (uint q = q_start; q < q_end; q++)
        {
            const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
            const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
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
        })" UPIX_GROUPNORM_GLSL_REDUCE_EPILOGUE UPIX_GROUPNORM_GLSL_REDUCE_STATS R"(
    for (uint q = q_start; q < q_end; q++)
    {
        const uint row_start = (q == q_start) ? (slice_start - q_start * p.h) : 0u;
        const uint row_stop  = (q + 1u == q_end) ? (slice_stop - q * p.h) : p.h;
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

#undef UPIX_GROUPNORM_GLSL_PREAMBLE
#undef UPIX_GROUPNORM_GLSL_COMMON_DECLS
#undef UPIX_GROUPNORM_GLSL_LOAD_WEIGHT4
#undef UPIX_GROUPNORM_GLSL_REDUCE_SHARED
#undef UPIX_GROUPNORM_GLSL_MAIN_SETUP
#undef UPIX_GROUPNORM_GLSL_REDUCE_EPILOGUE
#undef UPIX_GROUPNORM_GLSL_REDUCE_STATS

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
    Clear = 8,
    BlendTile = 9,
    NormalizeByWeight = 10,
    NormalizeQuantizeByWeight = 11,
    GroupNorm = 12,
    GroupNormPack4 = 13,
    GroupNormPack8 = 14,
    GroupNormUnpack8To4 = 15,
    AccumulateTtaTile = 16,
    NormalizeByWeightToDst = 17,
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
    {CustomShader::Clear, "clear", kClearComp},
    {CustomShader::BlendTile, "blend_tile", kBlendTileComp},
    {CustomShader::NormalizeByWeight, "normalize_by_weight", kNormalizeByWeightComp},
    {CustomShader::NormalizeQuantizeByWeight, "normalize_quantize_by_weight", kNormalizeQuantizeByWeightComp},
    {CustomShader::GroupNorm, "group_norm", kGroupNormComp},
    {CustomShader::GroupNormPack4, "group_norm_pack4", kGroupNormPack4Comp},
    {CustomShader::GroupNormPack8, "group_norm_pack8", kGroupNormPack8Comp},
    {CustomShader::GroupNormUnpack8To4, "group_norm_unpack8to4", kGroupNormUnpack8To4Comp},
    {CustomShader::AccumulateTtaTile, "accumulate_tta_tile", kAccumulateTtaTileComp},
    {CustomShader::NormalizeByWeightToDst, "normalize_by_weight_to_dst", kNormalizeByWeightToDstComp},
};

#endif // NCNN_VULKAN

} // namespace upix::detail
