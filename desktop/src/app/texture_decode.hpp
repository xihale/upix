#pragma once

#include "app/image_scale.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace upix::app {

// Convert a decoded Image into a bounded RGBA8 buffer suitable for Vulkan
// preview/thumbnail upload. 16-bit inputs are downconverted to 8-bit in place;
// 4-channel 8-bit images that already fit within `maxDim` (or when `maxDim <= 0`)
// transfer pixel ownership directly via Image::take_u8_pixels() without copying.
inline RgbaImage finalizeDecodedRgba(upix::Image& loaded, int maxDim) {
    if (!loaded.valid()) return {};
    loaded.ensure_8bit();
    const int w = loaded.width();
    const int h = loaded.height();
    const bool fits = maxDim <= 0 || (w <= maxDim && h <= maxDim);
    if (!loaded.is_16bit() && loaded.channels() == 4 && fits) {
        RgbaImage out;
        out.width = w;
        out.height = h;
        out.pixels = loaded.take_u8_pixels();
        return out;
    }
    const int effectiveMaxDim = maxDim > 0 ? maxDim : std::max(w, h);
    return toRgbaCapped(loaded.data(), w, h, loaded.channels(), effectiveMaxDim);
}

// Decode an in-memory encoded image capped at `maxDim` and convert it to a
// bounded RGBA8 buffer suitable for Vulkan preview/thumbnail upload.
inline RgbaImage decodeCappedRgbaFromMemory(const std::string& format,
                                            const std::vector<uint8_t>& data,
                                            int maxDim) {
    auto loaded = maxDim > 0
                      ? upix::Image::load_from_memory_scaled(format, data, maxDim)
                      : upix::Image::load_from_memory(format, data);
    if (!loaded || !loaded->valid()) return {};
    return finalizeDecodedRgba(*loaded, maxDim);
}

// Decode an image file capped at `maxDim` and convert it to a bounded RGBA8
// buffer suitable for Vulkan preview/thumbnail upload. 16-bit inputs are
// downconverted to 8-bit in place after scaled decode; 8-bit 4-channel inputs
// that already fit within `maxDim` incur no extra copy.
inline RgbaImage decodeCappedRgba(const std::string& path, int maxDim) {
    auto loaded = maxDim > 0 ? upix::Image::load_scaled(path, maxDim) : upix::Image::load(path);
    if (!loaded || !loaded->valid()) return {};
    return finalizeDecodedRgba(*loaded, maxDim);
}

} // namespace upix::app
