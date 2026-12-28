#pragma once

#include "app/image_scale.hpp"
#include "utils/image.hpp"

#include <string>

namespace upix::app {

// Decode an image file capped at `maxDim` and convert it to a bounded RGBA8
// buffer suitable for Vulkan preview/thumbnail upload. 16-bit inputs are
// downconverted to 8-bit in place after scaled decode; 8-bit inputs incur no
// extra copy.
inline RgbaImage decodeCappedRgba(const std::string& path, int maxDim) {
    auto loaded = maxDim > 0 ? upix::Image::load_scaled(path, maxDim) : upix::Image::load(path);
    if (!loaded || !loaded->valid()) return {};
    loaded->ensure_8bit();
    const upix::Image& srcImg = *loaded;
    return toRgbaCapped(srcImg.data(), srcImg.width(), srcImg.height(), srcImg.channels(), maxDim);
}

} // namespace upix::app
