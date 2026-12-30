#pragma once

#include "utils/image.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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

struct ClipboardEncodedBuffers {
    std::vector<uint8_t> png;
    std::vector<uint8_t> bmp;
};

// Prepare both PNG and BMP clipboard buffers for an output image file on a
// worker thread so SDL's clipboardDataCallback can serve either format in O(1)
// without decoding or encoding on the SDL event thread.
inline std::optional<ClipboardEncodedBuffers> encodeFileForClipboard(const std::filesystem::path& path) {
    if (path.empty()) return std::nullopt;

    ClipboardEncodedBuffers out;
    if (auto raw = upix::Image::load_raw(path); raw && hasPngSignature(*raw)) {
        out.png = std::move(*raw);
        if (auto img = upix::Image::load_from_memory("png", out.png); img && img->valid()) {
            if (auto bmp = img->save_to_memory("bmp"); bmp && !bmp->empty()) {
                out.bmp = std::move(*bmp);
            }
        }
        return out;
    }

    auto img = upix::Image::load(path);
    if (!img || !img->valid()) return std::nullopt;
    auto png = img->save_to_memory("png");
    if (!png || png->empty()) return std::nullopt;
    out.png = std::move(*png);
    if (auto bmp = img->save_to_memory("bmp"); bmp && !bmp->empty()) {
        out.bmp = std::move(*bmp);
    }
    return out;
}

inline std::string_view clipboardExtensionForFormat(std::string_view format) noexcept {
    if (format == "png") return ".png";
    if (format == "webp") return ".webp";
    if (format == "jpeg" || format == "jpg") return ".jpg";
    if (format == "avif") return ".avif";
    if (format == "bmp") return ".bmp";
    return {};
}

// Build a collision-resistant temp filename combining a millisecond timestamp
// with an atomic monotonic sequence counter.
inline std::filesystem::path makeUniqueClipboardFilePath(const std::filesystem::path& dir, std::string_view ext) {
    static std::atomic<std::uint64_t> seq{0};
    const auto ts =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    const std::uint64_t id = seq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::string filename = "clip-" + std::to_string(ts) + "-" + std::to_string(id);
    filename.append(ext);
    return dir / filename;
}

// Validate encoded clipboard image bytes via upix::Image::load_from_memory and
// write the raw bytes directly to disk without RGBA conversion or PNG re-encoding.
inline std::optional<std::filesystem::path>
writeRawClipboardImage(const std::filesystem::path& dir, std::string_view format, std::span<const uint8_t> bytes) {
    if (bytes.empty()) return std::nullopt;
    const std::string_view ext = clipboardExtensionForFormat(format);
    if (ext.empty()) return std::nullopt;

    auto decoded = upix::Image::load_from_memory(std::string(format), bytes);
    if (!decoded || !decoded->valid()) return std::nullopt;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::nullopt;

    const std::filesystem::path out = makeUniqueClipboardFilePath(dir, ext);
    std::ofstream ofs(out, std::ios::binary | std::ios::trunc);
    if (!ofs) return std::nullopt;
    ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ofs.close();
    if (!ofs) {
        std::filesystem::remove(out, ec);
        return std::nullopt;
    }
    return out;
}

} // namespace upix::app
