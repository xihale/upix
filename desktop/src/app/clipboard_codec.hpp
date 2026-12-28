#pragma once

#include "utils/image.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace upix::app {

inline bool hasPngSignature(std::span<const uint8_t> bytes) noexcept {
    static constexpr std::array<uint8_t, 8> kPngSig = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
    };
    if (bytes.size() < kPngSig.size()) return false;
    for (size_t i = 0; i < kPngSig.size(); ++i) {
        if (bytes[i] != kPngSig[i]) return false;
    }
    return true;
}

// Convert a decoded upix::Image (1, 2, 3, or 4 channels; 8-bit or 16-bit) to tightly packed RGBA32.
inline std::vector<uint8_t> imageToRgba(const upix::Image& img) {
    if (!img.valid()) return {};
    const int w = img.width();
    const int h = img.height();
    const int ch = img.channels();
    if (ch < 1 || ch > 4) return {};
    const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    std::vector<uint8_t> rgba(pixelCount * 4, 255);
    if (img.is_16bit()) {
        const uint16_t* src = img.data16();
        for (size_t i = 0; i < pixelCount; ++i) {
            const size_t dstIdx = i * 4;
            if (ch >= 3) {
                const size_t srcIdx = i * static_cast<size_t>(ch);
                rgba[dstIdx + 0] = upix::Image::downconvert_u16_to_u8(src[srcIdx + 0]);
                rgba[dstIdx + 1] = upix::Image::downconvert_u16_to_u8(src[srcIdx + 1]);
                rgba[dstIdx + 2] = upix::Image::downconvert_u16_to_u8(src[srcIdx + 2]);
                rgba[dstIdx + 3] = (ch == 4) ? upix::Image::downconvert_u16_to_u8(src[srcIdx + 3]) : 255;
            } else if (ch == 2) {
                const size_t srcIdx = i * 2;
                rgba[dstIdx + 0] = rgba[dstIdx + 1] = rgba[dstIdx + 2] =
                    upix::Image::downconvert_u16_to_u8(src[srcIdx + 0]);
                rgba[dstIdx + 3] = upix::Image::downconvert_u16_to_u8(src[srcIdx + 1]);
            } else {
                rgba[dstIdx + 0] = rgba[dstIdx + 1] = rgba[dstIdx + 2] = upix::Image::downconvert_u16_to_u8(src[i]);
            }
        }
        return rgba;
    }
    const uint8_t* src = img.data();
    for (size_t i = 0; i < pixelCount; ++i) {
        const size_t dstIdx = i * 4;
        if (ch >= 3) {
            const size_t srcIdx = i * static_cast<size_t>(ch);
            rgba[dstIdx + 0] = src[srcIdx + 0];
            rgba[dstIdx + 1] = src[srcIdx + 1];
            rgba[dstIdx + 2] = src[srcIdx + 2];
            rgba[dstIdx + 3] = (ch == 4) ? src[srcIdx + 3] : 255;
        } else if (ch == 2) {
            const size_t srcIdx = i * 2;
            rgba[dstIdx + 0] = rgba[dstIdx + 1] = rgba[dstIdx + 2] = src[srcIdx + 0];
            rgba[dstIdx + 3] = src[srcIdx + 1];
        } else {
            rgba[dstIdx + 0] = rgba[dstIdx + 1] = rgba[dstIdx + 2] = src[i];
        }
    }
    return rgba;
}

// Read an image file as PNG bytes for clipboard publishing.
// Reuses raw file bytes directly when the file is already a PNG; otherwise
// decodes via upix::Image::load and encodes to PNG in memory.
inline std::optional<std::vector<uint8_t>> encodeFileAsPngBytes(const std::filesystem::path& path) {
    if (path.empty()) return std::nullopt;
    if (auto raw = upix::Image::load_raw(path); raw && hasPngSignature(*raw)) {
        return std::move(*raw);
    }
    auto img = upix::Image::load(path);
    if (!img || !img->valid()) return std::nullopt;
    auto encoded = img->save_to_memory("png");
    if (!encoded || encoded->empty()) return std::nullopt;
    return std::move(*encoded);
}

} // namespace upix::app
