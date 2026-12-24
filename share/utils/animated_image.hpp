#pragma once

#include "utils/encoder_options.hpp"
#include "utils/expected.hpp"
#include "utils/image.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace upix {

// Default total-pixel budget across all frames of an animation (256M pixels,
// e.g. ~1000 frames at 512x512 or ~64 frames at 2048x2048). Overrideable via
// UPIX_MAX_ANIMATED_PIXELS so pathological animations fail cleanly instead of
// exhausting RAM.
inline constexpr uint64_t kDefaultMaxAnimatedPixels = 256ull * 1024ull * 1024ull;

auto max_animated_pixels_from_env() -> uint64_t;

// Returns true when the normalized output format supports multi-frame animation
// ("gif" or "webp").
auto is_animated_output_format(std::string_view format) -> bool;

struct AnimationInfo {
    bool is_animated = false;  // true iff frame_count > 1
    int width = 0;
    int height = 0;
    int frame_count = 0;
    int loop_count = 0;        // 0 = infinite
    bool has_alpha = false;
};

struct AnimationFrame {
    Image image;               // composited full-canvas frame (RGB or RGBA)
    int delay_ms = 100;        // display duration in milliseconds
};

struct AnimatedImage {
    int width = 0;
    int height = 0;
    int loop_count = 0;        // 0 = infinite
    std::vector<AnimationFrame> frames;
    ImageMetadata metadata;
};

// Fast header/container probe to determine whether an encoded buffer contains
// multiple frames (animated GIF or animated WebP). Returns is_animated=false
// immediately in O(1) for all static-only formats (PNG, JPEG, BMP, TIFF, AVIF).
auto probe_animation(std::string_view format, std::span<const uint8_t> data)
    -> AnimationInfo;

// Incremental frame-by-frame decoder for animated GIF and animated WebP.
// Keeps memory bounded to a single active canvas rather than holding all
// decoded frames simultaneously.
class AnimatedDecoder {
public:
    virtual ~AnimatedDecoder() = default;

    AnimatedDecoder(const AnimatedDecoder&) = delete;
    AnimatedDecoder& operator=(const AnimatedDecoder&) = delete;

    // `max_total_pixels == 0` uses max_animated_pixels_from_env().
    static auto open(std::string_view format,
                     std::span<const uint8_t> data,
                     uint64_t max_total_pixels = 0)
        -> expected<std::unique_ptr<AnimatedDecoder>, ImageError>;

    virtual auto width() const -> int = 0;
    virtual auto height() const -> int = 0;
    virtual auto frame_count() const -> int = 0;
    virtual auto loop_count() const -> int = 0;
    virtual auto has_alpha() const -> bool = 0;
    virtual auto metadata() const -> const ImageMetadata& = 0;

    virtual auto has_more_frames() const -> bool = 0;
    virtual auto next_frame() -> expected<AnimationFrame, ImageError> = 0;

protected:
    AnimatedDecoder() = default;
};

// Incremental frame-by-frame encoder for animated GIF and animated WebP.
// Encodes each upscaled frame as it arrives so the caller never needs to retain
// all upscaled RGBA frames in RAM.
class AnimatedEncoder {
public:
    virtual ~AnimatedEncoder() = default;

    AnimatedEncoder(const AnimatedEncoder&) = delete;
    AnimatedEncoder& operator=(const AnimatedEncoder&) = delete;

    static auto open(std::string_view format,
                     int width,
                     int height,
                     int loop_count,
                     int quality = 90,
                     const std::string& xmp = {},
                     const EncoderOptions& opts = {},
                     const ImageMetadata& metadata = {})
        -> expected<std::unique_ptr<AnimatedEncoder>, ImageError>;

    virtual auto add_frame(const Image& frame, int delay_ms)
        -> expected<void, ImageError> = 0;

    virtual auto finish() -> expected<std::vector<uint8_t>, ImageError> = 0;

protected:
    AnimatedEncoder() = default;
};

// Convenience whole-sequence decode/encode helpers (built on AnimatedDecoder /
// AnimatedEncoder).
auto load_animated_from_memory(std::string_view format,
                               std::span<const uint8_t> data,
                               uint64_t max_total_pixels = 0)
    -> expected<AnimatedImage, ImageError>;

auto load_animated(const std::filesystem::path& path,
                   uint64_t max_total_pixels = 0)
    -> expected<AnimatedImage, ImageError>;

auto save_animated_to_memory(const AnimatedImage& anim,
                             std::string_view format,
                             int quality = 90,
                             const std::string& xmp = {},
                             const EncoderOptions& opts = {},
                             const ImageMetadata& metadata = {})
    -> expected<std::vector<uint8_t>, ImageError>;

auto save_animated(const AnimatedImage& anim,
                   const std::filesystem::path& path,
                   int quality = 90,
                   const std::string& xmp = {},
                   const EncoderOptions& opts = {},
                   const ImageMetadata& metadata = {})
    -> expected<void, ImageError>;

} // namespace upix
