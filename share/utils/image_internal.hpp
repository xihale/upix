#pragma once

#include "image.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace upix::detail {

// The libdeflate fast path materializes the AVG-filtered frame plus a
// worst-case compress_bound output — ~2x raw bytes on top of the image
// itself (measured: a 14000x14400 output peaks ~1.1GB extra RSS). Past
// this raw-size threshold, stream through libpng instead: identical
// pixels, same fixed AVG filter, O(rows) extra memory, at the cost of the
// ~2.6x slower encode (639ms vs 245ms at 4500^2) — negligible next to
// multi-second inference at these dimensions.
inline constexpr size_t kPngStreamingThresholdBytes = 128u << 20;

auto normalize_image_format(std::string_view format) -> std::string;

auto read_file(const std::filesystem::path& path)
    -> expected<std::vector<uint8_t>, ImageError>;

// Unique same-directory staging path; the directory placement keeps the
// publishing rename same-filesystem (atomic). PID + thread id keep two
// writers — even two threads of one daemon process — off each other's
// staging file.
auto staging_path_for(const std::filesystem::path& path)
    -> std::filesystem::path;

auto publish_staged_file(const std::filesystem::path& tmp,
                         const std::filesystem::path& path)
    -> expected<void, ImageError>;

auto write_file(const std::filesystem::path& path, std::span<const uint8_t> data)
    -> expected<void, ImageError>;

auto png_libdeflate_level(int quality, const EncoderOptions& opts) -> int;

auto save_png_to_memory(const Image& image, int quality, const std::string& xmp,
                        const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError>;

auto save_png_streaming(const Image& image, const std::filesystem::path& path,
                        int level, const std::string& xmp)
    -> expected<void, ImageError>;

// Multi-threaded striped streaming PNG writer shared by StreamingImageEncoder
// and save_png_streaming: fixed-row-count stripes compressed in parallel with
// SIMD AVG filtering + zlib raw DEFLATE (Z_SYNC_FLUSH) + libdeflate CRC32/Adler32.
class StripedPngWriter {
public:
    static auto open(const std::filesystem::path& final_path,
                     int width, int height, int channels,
                     int level, const std::string& xmp)
        -> expected<std::unique_ptr<StripedPngWriter>, ImageError>;

    ~StripedPngWriter();

    StripedPngWriter(const StripedPngWriter&) = delete;
    StripedPngWriter& operator=(const StripedPngWriter&) = delete;

    void write_rows(int y0, int rows, const uint8_t* data) noexcept;
    auto finish() -> expected<void, ImageError>;

private:
    StripedPngWriter() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

auto load_png(std::span<const uint8_t> buffer)
    -> expected<Image, ImageError>;

auto save_jpeg_to_memory(const Image& image, int quality, const std::string& xmp,
                         const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError>;

auto load_jpeg(std::span<const uint8_t> buffer, int max_dim = 0)
    -> expected<Image, ImageError>;

auto save_webp_to_memory(const Image& image, int quality, const std::string& xmp,
                         const EncoderOptions& opts)
    -> expected<std::vector<uint8_t>, ImageError>;

auto load_webp(std::span<const uint8_t> buffer)
    -> expected<Image, ImageError>;

} // namespace upix::detail
