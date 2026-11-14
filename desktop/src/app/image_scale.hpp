// app/image_scale.hpp — bounded CPU-side resampling for GUI textures.
//
// The workbench stage shows a 4x SR output that can be ~192 MP. Uploading it
// whole costs 768 MB of VRAM for an RGB(A) image and forces a full-resolution
// RGBA copy on the CPU first; neither is needed for a viewport a few hundred
// pixels wide. Everything that turns pixels into a Vulkan upload goes through
// these helpers so the buffers stay bounded by the texture budget.
#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace upix::app {

// Stage textures: the compare curtain is fit to the viewport, so 2048 on the
// longest edge already covers a 2x zoom on a 1080p window. 12 MP @4x
// (8192x6144) becomes 2048x1536 = 12.6 MB RGBA instead of 768 MB full-size.
inline constexpr int kStageTextureMaxDim = 2048;
// Filmstrip thumbnails render at ~96 px; 128 keeps them crisp on HiDPI.
inline constexpr int kThumbTextureMaxDim = 128;
// Hard ceiling for any VkImage we create (Vulkan min maxImageDimension2D is
// 4096, so this is portable).
inline constexpr int kMaxTextureDim = 4096;

struct RgbaImage {
    std::vector<std::uint8_t> pixels;
    int width = 0;
    int height = 0;

    bool valid() const { return width > 0 && height > 0 && !pixels.empty(); }
};

// Output size for a `width` x `height` source capped to `maxDim` on the longest
// edge, preserving aspect ratio and never upscaling. Degenerate input (or
// maxDim <= 0) yields {0, 0}.
std::pair<int, int> fitWithin(int width, int height, int maxDim);

// Convert decoded pixels (channels 1..4) straight to a capped RGBA buffer.
// Bilinear resampling reads the source in place, so no full-resolution RGBA
// intermediate is ever allocated. Returns an empty image for invalid input.
RgbaImage toRgbaCapped(const std::uint8_t* src, int width, int height,
                       int channels, int maxDim);

// Downscale an existing RGBA buffer in place when it exceeds `maxDim`.
// Already-within-budget buffers are left untouched.
void downscaleRgba(std::vector<std::uint8_t>& rgba, int& width, int& height,
                   int maxDim);

// Load scheduling: a decode/upload that failed (corrupt file, OOM, no memory
// type) must not be retried on every frame — a 192 MP source would re-decode
// hundreds of MB at frame rate. These are the pure bookkeeping helpers the
// stage/filmstrip paths use to remember failures.
bool texturePathPending(const std::unordered_set<std::string>& failed,
                        std::string_view path);
void noteTextureFailure(std::unordered_set<std::string>& failed, std::string path,
                        std::size_t cap = 64);

} // namespace upix::app
