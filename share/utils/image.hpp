#pragma once

#include <array>
#include <string>
#include <vector>
#include <filesystem>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <expected>
#include "encoder_options.hpp"

namespace upix {

struct ImageError {
    int code;
    std::string message;
};

struct PngPhys {
    uint32_t pixels_per_unit_x = 0;
    uint32_t pixels_per_unit_y = 0;
    uint8_t unit_specifier = 0;  // 0 = unknown, 1 = meters
};

struct PngTextChunk {
    std::array<char, 4> type{};  // "tEXt", "zTXt", or "iTXt"
    std::vector<uint8_t> data;   // raw chunk payload
};

// Lightweight container for raw image metadata carried across decode → upscale
// → encode without external metadata libraries.
struct ImageMetadata {
    std::vector<uint8_t> exif;  // raw EXIF TIFF bytes (no "Exif\0\0" prefix)
    std::vector<uint8_t> icc;   // raw uncompressed ICC profile bytes
    std::optional<PngPhys> png_phys;
    std::vector<PngTextChunk> png_text_chunks;  // non-Upix tEXt/zTXt/iTXt

    bool empty() const noexcept {
        return exif.empty() && icc.empty() && !png_phys.has_value() &&
               png_text_chunks.empty();
    }
};

// Lightweight container metadata extraction from encoded PNG, JPEG, or WebP
// bytes (no pixel decode). Enforces strict size caps and degrades gracefully
// to an empty ImageMetadata on unsupported or corrupt containers. When
// `normalize_orientation` is true, resets IFD0 Orientation to 1 in place.
auto extract_image_metadata(std::span<const uint8_t> data,
                            bool normalize_orientation = true) -> ImageMetadata;

// Compact versioned binary serialization for carrying ImageMetadata across
// FFI/JNI boundaries. Returns an empty vector when `metadata.empty()`.
auto serialize_image_metadata(const ImageMetadata& metadata)
    -> std::vector<uint8_t>;

// Bounds-checked decoder for `serialize_image_metadata`. Returns nullopt on
// malformed, truncated, or over-cap input.
auto deserialize_image_metadata(std::span<const uint8_t> data)
    -> std::optional<ImageMetadata>;

class Image {
public:
    Image() = default;
    Image(int width, int height, int channels, int bit_depth = 8);

    // Move operations
    Image(Image&& other) noexcept;
    Image& operator=(Image&& other) noexcept;

    // No copy (expensive)
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    ~Image() = default;

    // Load from file (PNG, JPEG, WebP; AVIF via system libavif if present)
    static auto load(const std::filesystem::path& path) -> std::expected<Image, ImageError>;

    // Raw encoded file bytes, no decode. For callers that sniff metadata
    // (sr_marker::probe) and decode later from the same buffer.
    static auto load_raw(const std::filesystem::path& path) -> std::expected<std::vector<uint8_t>, ImageError>;

    // Decode an in-memory encoded file (same formats as load()). The phone
    // path uses this to decode on the PC so the phone ships compressed bytes
    // instead of raw pixels.
    static auto load_from_memory(const std::string& format,
                                 std::span<const uint8_t> data) -> std::expected<Image, ImageError>;
    static auto load_from_memory(const std::string& format,
                                 const std::vector<uint8_t>& data) -> std::expected<Image, ImageError>;

    // Decode with the longest edge capped at `max_dim` (`<= 0` = no cap, i.e.
    // identical to load()/load_from_memory()). Never upscales: a source that
    // already fits decodes at full size. JPEG honours the cap in the decoder
    // itself (libjpeg DCT scale factors 1/2, 1/4, 1/8) so the full-resolution
    // buffer never materializes — a 50 MP photo decodes into 1/8 the area for
    // a thumbnail instead of being decoded whole and then thrown away. The
    // other formats decode normally and are box-downsampled afterwards
    // (downscale_image). For thumbnail/preview paths this is the cheap entry
    // point; full-resolution processing keeps using load().
    static auto load_scaled(const std::filesystem::path& path, int max_dim) -> std::expected<Image, ImageError>;
    static auto load_from_memory_scaled(const std::string& format, const std::vector<uint8_t>& data,
                                        int max_dim) -> std::expected<Image, ImageError>;

    // Header-only dimension sniff from memory (PNG IHDR, WebP VP8/VP8L/VP8X,
    // JPEG SOF). Safe against hostile/truncated JPEG marker chains.
    static auto probe_header_dimensions(const uint8_t* data, size_t size)
        -> std::optional<std::pair<int, int>>;

    // Probe image dimensions from file headers (first 64 KiB for PNG/JPEG/WebP,
    // seeking past oversized JPEG APPn segments, and up to 256 KiB for AVIF
    // `ispe`), falling back to Image::load() only when `allow_full_decode` is
    // true and header probing cannot answer.
    static auto probe_dimensions(const std::filesystem::path& path,
                                 bool allow_full_decode = true)
        -> std::optional<std::pair<int, int>>;

    // `xmp`: optional XMP payload embedded as a metadata marker (PNG iTXt,
    // JPEG APP1, WebP "XMP " chunk, AVIF XMP item). Empty = no marker.
    // `opts`: per-format advanced encoder knobs; default = historical behavior.
    // `metadata`: optional raw EXIF/ICC/PNG metadata pass-through; when empty,
    // falls back to this image's own `metadata()`.
    auto save(const std::filesystem::path& path, int quality = 90, const std::string& xmp = {},
              const EncoderOptions& opts = {},
              const ImageMetadata& metadata = {}) const -> std::expected<void, ImageError>;

    auto save_to_memory(const std::string& format = "png", int quality = 90, const std::string& xmp = {},
                        const EncoderOptions& opts = {},
                        const ImageMetadata& metadata = {}) const -> std::expected<std::vector<uint8_t>, ImageError>;

    // Get pixel data (8-bit buffer when bit_depth() == 8; 16-bit buffer when bit_depth() == 16)
    uint8_t* data() { return data_.data(); }
    const uint8_t* data() const { return data_.data(); }
    uint16_t* data16() noexcept { return data16_.data(); }
    const uint16_t* data16() const noexcept { return data16_.data(); }

    // Dimensions & sample format
    int width() const { return width_; }
    int height() const { return height_; }
    int channels() const { return channels_; }
    int bit_depth() const noexcept { return bit_depth_; }
    bool is_16bit() const noexcept { return bit_depth_ == 16; }
    size_t bytes_per_sample() const noexcept { return bit_depth_ == 16 ? 2u : 1u; }
    size_t sample_count() const noexcept {
        return static_cast<size_t>(width_) * static_cast<size_t>(height_) *
               static_cast<size_t>(channels_);
    }
    // Pixel bytes (w*h*c*bytes_per_sample) — NOT data_.size(), which carries +16 upload slack.
    size_t size() const {
        return sample_count() * bytes_per_sample();
    }

    // Check if valid
    bool valid() const {
        return width_ > 0 && height_ > 0 &&
               (bit_depth_ == 16 ? !data16_.empty() : !data_.empty());
    }

    // Rounded sample-depth conversions:
    //   u16 -> u8: (sample * 255 + 32767) / 65535
    //   u8  -> u16: sample * 257 (exact [0..255] -> [0..65535] mapping)
    static constexpr auto downconvert_u16_to_u8(uint16_t v) noexcept -> uint8_t {
        return static_cast<uint8_t>((static_cast<uint32_t>(v) * 255u + 32767u) / 65535u);
    }
    static constexpr auto upconvert_u8_to_u16(uint8_t v) noexcept -> uint16_t {
        return static_cast<uint16_t>(static_cast<uint16_t>(v) * 257u);
    }

    auto to_8bit() const -> Image;

    // Convert this image in place to 8-bit when is_16bit() is true; zero-copy
    // no-op when already 8-bit.
    auto ensure_8bit() -> Image&;

    // Return a guaranteed 8-bit view without copying when already 8-bit.
    // Materializes the rounded 8-bit image into `scratch` when is_16bit().
    auto as_8bit(Image& scratch) const -> const Image&;

    // Move out the underlying 8-bit pixel buffer trimmed to `size()` (dropping
    // the +16 Vulkan upload slack) and reset this Image to empty. Converts
    // 16-bit images to 8-bit before returning.
    auto take_u8_pixels() -> std::vector<uint8_t>;

    // Extracted or attached raw container metadata (EXIF, ICC, PNG pHYs/text).
    const ImageMetadata& metadata() const noexcept { return metadata_; }
    ImageMetadata& metadata() noexcept { return metadata_; }
    void set_metadata(ImageMetadata meta) noexcept { metadata_ = std::move(meta); }

private:
    std::vector<uint8_t> data_;
    std::vector<uint16_t> data16_;
    int width_ = 0;
    int height_ = 0;
    int channels_ = 3;  // Default RGB
    int bit_depth_ = 8; // 8 or 16 bits per channel
    ImageMetadata metadata_;
};

// Largest-edge fit: `max_dim` cap preserving the aspect ratio, integer,
// never upscaling. {0, 0} for degenerate input or `max_dim <= 0`.
auto fit_within(int width, int height, int max_dim) -> std::pair<int, int>;

// Box-average `image` down so its longest edge is at most `max_dim` (no
// upscale, no crop). Each destination pixel is the mean of its source box, so
// no sample is skipped and solid areas keep their exact color. Returns true
// when the image changed; a `max_dim` that already contains the image (or a
// degenerate one) leaves it untouched.
auto downscale_image(Image& image, int max_dim) -> bool;

enum class ResizeFilter {
    Lanczos3,
    Bicubic,
};

// Parse a resize filter name ("lanczos", "lanczos3", "bicubic"); defaults to
// ResizeFilter::Lanczos3 for empty or unrecognized values.
auto parse_resize_filter(std::string_view name) -> ResizeFilter;

// Separable high-quality resampler (Lanczos-3 or Catmull-Rom bicubic)
// supporting 1 to 4 channels and arbitrary target dimensions. Uses anti-aliased
// kernel support scaling when downscaling and premultiplied alpha for 2- and
// 4-channel images to prevent fringe halos along transparent edges.
// `max_threads == 0` auto-selects up to min(hardware_concurrency, 8) workers
// when the destination exceeds 256K pixels and 16 rows.
auto resize_image(const Image& source, int dst_width, int dst_height, ResizeFilter filter = ResizeFilter::Lanczos3,
                  size_t max_threads = 0) -> std::expected<Image, ImageError>;

// Channel-planar conversion: gray(±alpha) ↔ RGB(±alpha), alpha composited
// onto black only when actually dropping it. Returns nullopt for unsupported
// channel counts (outside 1..4 on either side).
auto convert_image_channels(const Image& source, int target_channels) -> std::expected<Image, ImageError>;

// Normalize model input channels in place, retaining RGBA for RGB models:
// the tile processor sends RGB through inference and scales alpha separately.
// Failures keep [image] intact and log the reason with [what].
auto normalize_image_channels(Image& image, int expected_channels,
                              std::string_view what) -> bool;

} // namespace upix
