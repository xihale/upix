#pragma once

#include "image.hpp"
#include "animated_image.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <expected>

struct jpeg_compress_struct;

namespace upix::detail {

// Caps on extracted metadata payloads so hostile or truncated containers
// degrade gracefully without unbounded allocations.
inline constexpr size_t kMaxExifBytes = 4u << 20;          // 4 MiB
inline constexpr size_t kMaxIccBytes = 16u << 20;          // 16 MiB
inline constexpr size_t kMaxPngTextChunkBytes = 4u << 20;  // 4 MiB
inline constexpr size_t kMaxTotalPngTextBytes = 16u << 20; // 16 MiB
inline constexpr size_t kMaxPngTextChunks = 128u;
inline constexpr int kMaxImageDimension = 65536;
inline constexpr size_t kMaxDecodedImageBytes = 512u << 20; // 512 MiB

// The libdeflate fast path materializes the AVG-filtered frame plus a
// worst-case compress_bound output — ~2x raw bytes on top of the image
// itself (measured: a 14000x14400 output peaks ~1.1GB extra RSS). Past
// this raw-size threshold, stream through libpng instead: identical
// pixels, same fixed AVG filter, O(rows) extra memory, at the cost of the
// ~2.6x slower encode (639ms vs 245ms at 4500^2) — negligible next to
// multi-second inference at these dimensions.
inline constexpr size_t kPngStreamingThresholdBytes = 128u << 20;

// In-memory PNG encodes at or above this raw byte size route through the
// parallel StripedPngWriter (memory sink) instead of single-threaded
// save_png_libdeflate, avoiding full-frame filtered + compressed allocations
// while compressing stripes across PngWorkerPool.
inline constexpr size_t kPngParallelMemoryThresholdBytes = 16u << 20;

auto normalize_image_format(std::string_view format) -> std::string;

auto read_file(const std::filesystem::path& path) -> std::expected<std::vector<uint8_t>, ImageError>;

// Unique same-directory staging path; the directory placement keeps the
// publishing rename same-filesystem (atomic). PID + thread id keep two
// writers — even two threads of one daemon process — off each other's
// staging file.
auto staging_path_for(const std::filesystem::path& path)
    -> std::filesystem::path;

auto publish_staged_file(const std::filesystem::path& tmp,
                         const std::filesystem::path& path) -> std::expected<void, ImageError>;

inline void record_first_error(bool& poisoned, ImageError& error,
                               int code, const std::string& message) {
    if (!poisoned) {
        poisoned = true;
        error = ImageError{code, message};
    }
}

inline bool close_file_checked(std::FILE*& file) noexcept {
    if (file == nullptr) {
        return true;
    }
    bool ok = !std::ferror(file);
    if (std::fclose(file) != 0) {
        ok = false;
    }
    file = nullptr;
    return ok;
}

inline void discard_staged_file(const std::filesystem::path& tmp_path) noexcept {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
}

inline auto validate_streaming_row_band(int y0, int rows, const void* data,
                                        int next_y, int height)
    -> std::optional<ImageError> {
    if (data == nullptr) {
        return ImageError{3, "streaming encoder fed a null band"};
    }
    if (y0 != next_y) {
        return ImageError{3, std::string("streaming encoder fed out of order: expected y0=") +
                                 std::to_string(next_y) + ", got " + std::to_string(y0)};
    }
    if (y0 + rows > height) {
        return ImageError{3, "streaming encoder fed rows beyond the image height"};
    }
    return std::nullopt;
}

auto write_file(const std::filesystem::path& path, std::span<const uint8_t> data) -> std::expected<void, ImageError>;

auto png_libdeflate_level(int quality, const EncoderOptions& opts) -> int;

auto save_png_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                        const ImageMetadata& metadata = {}) -> std::expected<std::vector<uint8_t>, ImageError>;

auto save_png_streaming(const Image& image, const std::filesystem::path& path, int level, const std::string& xmp,
                        const ImageMetadata& metadata = {},
                        const EncoderOptions& opts = {}) -> std::expected<void, ImageError>;

// Multi-threaded striped streaming PNG writer shared by StreamingImageEncoder
// and save_png_streaming: fixed-row-count stripes compressed in parallel with
// SIMD AVG filtering + zlib raw DEFLATE (Z_SYNC_FLUSH) + libdeflate CRC32/Adler32.
class StripedPngWriter {
public:
    static auto open(const std::filesystem::path& final_path, int width, int height, int channels, int level,
                     const std::string& xmp, const ImageMetadata& metadata = {},
                     int bit_depth = 8) -> std::expected<std::unique_ptr<StripedPngWriter>, ImageError>;

    static auto open_memory(std::vector<uint8_t>& out, int width, int height, int channels, int level,
                            const std::string& xmp, const ImageMetadata& metadata = {},
                            int bit_depth = 8) -> std::expected<std::unique_ptr<StripedPngWriter>, ImageError>;

    ~StripedPngWriter();

    StripedPngWriter(const StripedPngWriter&) = delete;
    StripedPngWriter& operator=(const StripedPngWriter&) = delete;

    void write_rows(int y0, int rows, const uint8_t* data) noexcept;
    void write_rows_u16(int y0, int rows, const uint16_t* data) noexcept;
    auto finish() -> std::expected<void, ImageError>;

private:
    StripedPngWriter() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Diagnostics & idle-eviction controls for PngWorkerPool (defined in
// image_codecs.cpp). release_png_worker_pool_idle_resources() is invoked by
// trim_process_memory() right before allocator trimming.
struct PngWorkerPoolStats {
    size_t max_workers = 0;
    size_t live_workers = 0;
    size_t running_threads = 0;
    bool inline_slot_initialized = false;
    size_t inline_slot_scratch_capacity = 0;
};

void release_png_worker_pool_idle_resources() noexcept;
void set_png_worker_pool_idle_timeout(std::chrono::milliseconds timeout) noexcept;
auto png_worker_pool_idle_timeout() noexcept -> std::chrono::milliseconds;
auto png_worker_pool_stats() noexcept -> PngWorkerPoolStats;
void png_worker_pool_touch_inline_slot_for_test(size_t scratch_bytes) noexcept;

auto load_png(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError>;

// Shared by save_jpeg_to_memory and StreamingImageEncoder: writes EXIF APP1,
// XMP APP1, and chunked ICC_PROFILE APP2 markers right after jpeg_start_compress.
void write_jpeg_metadata_markers(jpeg_compress_struct* cinfo,
                                 const std::string& xmp,
                                 const ImageMetadata& metadata);

auto save_jpeg_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                         const ImageMetadata& metadata = {}) -> std::expected<std::vector<uint8_t>, ImageError>;

// Straight-alpha row compositing over an RGB matte color for JPEG export.
inline void composite_rgba_to_rgb_row(const uint8_t* src, uint8_t* dst, int width,
                                      std::array<uint8_t, 3> matte) noexcept {
    const unsigned int bg_r = matte[0];
    const unsigned int bg_g = matte[1];
    const unsigned int bg_b = matte[2];
    for (int x = 0; x < width; ++x) {
        const size_t s = static_cast<size_t>(x) * 4;
        const size_t d = static_cast<size_t>(x) * 3;
        const unsigned int a = src[s + 3];
        if (a == 255u) {
            dst[d + 0] = src[s + 0];
            dst[d + 1] = src[s + 1];
            dst[d + 2] = src[s + 2];
        } else if (a == 0u) {
            dst[d + 0] = matte[0];
            dst[d + 1] = matte[1];
            dst[d + 2] = matte[2];
        } else {
            const unsigned int inv_a = 255u - a;
            dst[d + 0] = static_cast<uint8_t>((src[s + 0] * a + bg_r * inv_a + 127u) / 255u);
            dst[d + 1] = static_cast<uint8_t>((src[s + 1] * a + bg_g * inv_a + 127u) / 255u);
            dst[d + 2] = static_cast<uint8_t>((src[s + 2] * a + bg_b * inv_a + 127u) / 255u);
        }
    }
}

inline void composite_ga_to_gray_row(const uint8_t* src, uint8_t* dst, int width,
                                     std::array<uint8_t, 3> matte) noexcept {
    const unsigned int bg =
        (77u * matte[0] + 150u * matte[1] + 29u * matte[2] + 128u) >> 8;
    const uint8_t bg_u8 = static_cast<uint8_t>(bg);
    for (int x = 0; x < width; ++x) {
        const size_t s = static_cast<size_t>(x) * 2;
        const unsigned int a = src[s + 1];
        if (a == 255u) {
            dst[static_cast<size_t>(x)] = src[s + 0];
        } else if (a == 0u) {
            dst[static_cast<size_t>(x)] = bg_u8;
        } else {
            const unsigned int inv_a = 255u - a;
            dst[static_cast<size_t>(x)] =
                static_cast<uint8_t>((src[s + 0] * a + bg * inv_a + 127u) / 255u);
        }
    }
}

auto load_jpeg(std::span<const uint8_t> buffer, int max_dim = 0) -> std::expected<Image, ImageError>;

auto save_webp_to_memory(const Image& image, int quality, const std::string& xmp, const EncoderOptions& opts,
                         const ImageMetadata& metadata = {}) -> std::expected<std::vector<uint8_t>, ImageError>;

auto load_webp(std::span<const uint8_t> buffer, int max_dim = 0) -> std::expected<Image, ImageError>;

auto save_bmp_to_memory(const Image& image) -> std::expected<std::vector<uint8_t>, ImageError>;

auto save_bmp_streaming(const Image& image, const std::filesystem::path& path) -> std::expected<void, ImageError>;

class StreamingBmpWriter {
public:
    static auto open(const std::filesystem::path& final_path, int width, int height, int channels)
        -> std::expected<std::unique_ptr<StreamingBmpWriter>, ImageError>;

    ~StreamingBmpWriter();

    StreamingBmpWriter(const StreamingBmpWriter&) = delete;
    StreamingBmpWriter& operator=(const StreamingBmpWriter&) = delete;

    void write_rows(int y0, int rows, const uint8_t* data) noexcept;
    void fail(int code, const std::string& message) noexcept;
    auto finish() -> std::expected<void, ImageError>;

private:
    StreamingBmpWriter() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

auto load_bmp(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError>;

auto save_tiff_to_memory(const Image& image, const std::string& xmp, const ImageMetadata& metadata = {},
                         const EncoderOptions& opts = {}) -> std::expected<std::vector<uint8_t>, ImageError>;

auto save_tiff_streaming(const Image& image, const std::filesystem::path& path, const std::string& xmp,
                         const ImageMetadata& metadata = {},
                         const EncoderOptions& opts = {}) -> std::expected<void, ImageError>;

class StreamingTiffWriter {
public:
    static auto open(const std::filesystem::path& final_path, int width, int height, int channels,
                     const std::string& xmp, const ImageMetadata& metadata = {},
                     int bit_depth = 8) -> std::expected<std::unique_ptr<StreamingTiffWriter>, ImageError>;

    ~StreamingTiffWriter();

    StreamingTiffWriter(const StreamingTiffWriter&) = delete;
    StreamingTiffWriter& operator=(const StreamingTiffWriter&) = delete;

    void write_rows(int y0, int rows, const uint8_t* data) noexcept;
    void write_rows_u16(int y0, int rows, const uint16_t* data) noexcept;
    auto finish() -> std::expected<void, ImageError>;

private:
    StreamingTiffWriter() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

auto load_tiff(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError>;

auto save_gif_to_memory(const Image& image,
                        const std::string& xmp = {}) -> std::expected<std::vector<uint8_t>, ImageError>;

auto load_gif(std::span<const uint8_t> buffer) -> std::expected<Image, ImageError>;

// WebP metadata helpers shared with animated WebP decode/encode.
auto extract_webp_metadata_chunks(std::span<const uint8_t> buffer) -> ImageMetadata;
auto webp_attach_metadata_to_anim(std::vector<uint8_t>& encoded,
                                  const std::string& xmp,
                                  const ImageMetadata& metadata) -> bool;

// Internal GIF animation factories (implemented in image_gif.cpp, dispatched by animated_image.cpp).
auto probe_gif_animation(std::span<const uint8_t> data) -> AnimationInfo;
auto open_gif_decoder(std::span<const uint8_t> data,
                      uint64_t max_total_pixels) -> std::expected<std::unique_ptr<AnimatedDecoder>, ImageError>;
auto open_gif_encoder(int width, int height, int loop_count, const std::string& xmp,
                      bool write_netscape_loop) -> std::expected<std::unique_ptr<AnimatedEncoder>, ImageError>;

// 3D k-d tree over weighted RGB coordinates (dr^2*2 + dg^2*4 + db^2) for exact
// nearest-palette-index lookup on RGB555 LUT misses.
struct GifPaletteKdNode {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t pal_idx = 0;
    uint8_t axis = 0;  // 0 = R, 1 = G, 2 = B
    int16_t left = -1;
    int16_t right = -1;
};

class GifPaletteKdTree {
public:
    void build(const uint8_t* palette_rgb, int palette_size) noexcept;
    auto nearest(uint8_t r, uint8_t g, uint8_t b) const noexcept -> uint8_t;

private:
    auto build_range(std::array<uint8_t, 256>& order, int begin, int end,
                     const uint8_t* palette_rgb) noexcept -> int16_t;

    std::array<GifPaletteKdNode, 256> nodes_{};
    int16_t node_count_ = 0;
    int16_t root_ = -1;
};

} // namespace upix::detail
