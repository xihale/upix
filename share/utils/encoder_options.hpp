#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace upix {

// Output sample bit depth selection for formats that support 16-bit samples
// (PNG, TIFF). `Auto` preserves the decoded input bit depth (8 or 16).
enum class BitDepth : int {
    Auto = 0,
    Bit8 = 8,
    Bit16 = 16,
};

inline auto bit_depth_to_string(BitDepth depth) noexcept -> std::string_view {
    switch (depth) {
        case BitDepth::Auto: return "auto";
        case BitDepth::Bit8: return "8";
        case BitDepth::Bit16: return "16";
    }
    return "auto";
}

inline auto parse_bit_depth(std::string_view value) -> std::optional<BitDepth> {
    auto is_space = [](unsigned char ch) {
        return ch == ' ' || (ch >= '\t' && ch <= '\r');
    };
    size_t start = 0;
    while (start < value.size() && is_space(static_cast<unsigned char>(value[start]))) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && is_space(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    std::string norm;
    norm.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        norm += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a')
                                         : static_cast<char>(ch);
    }
    if (norm == "auto") return BitDepth::Auto;
    if (norm == "8") return BitDepth::Bit8;
    if (norm == "16") return BitDepth::Bit16;
    return std::nullopt;
}

inline auto format_supports_16bit(std::string_view format) noexcept -> bool {
    std::string norm;
    norm.reserve(format.size());
    for (char raw : format) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        if (raw == '.' || raw == ' ' || (ch >= '\t' && ch <= '\r')) {
            continue;
        }
        norm += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a')
                                         : static_cast<char>(ch);
    }
    return norm.empty() || norm == "png" || norm == "tif" || norm == "tiff";
}

// Resolve effective output bit depth (8 or 16) from source depth, user setting,
// and normalized output format ("png", "tiff", "jpg", "webp", "bmp", "avif").
inline auto resolve_output_bit_depth(int source_bit_depth, BitDepth requested,
                                     std::string_view normalized_format) noexcept -> int {
    if (!format_supports_16bit(normalized_format)) {
        return 8;
    }
    switch (requested) {
        case BitDepth::Bit8:
            return 8;
        case BitDepth::Bit16:
            return 16;
        case BitDepth::Auto:
        default:
            return source_bit_depth == 16 ? 16 : 8;
    }
}

// Per-format advanced encoder parameters. A default-constructed struct
// reproduces the historical behavior exactly: the -1 sentinels derive from
// output_quality (PNG) or fall back to the library default, and the explicit
// values match what the encoders hard-coded before this struct existed.
struct EncoderOptions {
    int png_level = -1;           // zlib-style 0-9; -1 = derive from output_quality
    int jpeg_subsampling = 420;   // 420 / 422 / 444
    int webp_method = -1;         // 0-6; -1 = libwebp default (4)
    bool webp_lossless = false;
    int avif_speed = 6;           // 0-10; 6 = still-image sweet spot
    int avif_subsampling = 420;   // 420 / 444
    int avif_threads = 0;         // 0 = hardware concurrency
    std::array<uint8_t, 3> jpeg_matte_rgb = {255, 255, 255};  // RGBA->JPEG matte background
    BitDepth bit_depth = BitDepth::Auto;                      // auto / 8 / 16 (PNG, TIFF)
};

} // namespace upix
