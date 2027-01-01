#pragma once

#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "utils/animated_image.hpp"
#include <expected>
#include "utils/image.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace upix {

struct AnimatedUpscaleResult {
    std::vector<uint8_t> encoded_bytes;
    Image static_first_frame;
    bool wrote_static_fallback = false;
    int out_width = 0;
    int out_height = 0;
    int channels = 0;
    int frame_count = 0;
    int effective_marker_scale = 1;
    ImageMetadata metadata;
};

struct AnimatedUpscaleError {
    int code = 1;
    std::string message;
    bool transient_gpu = false;
    bool submit_stalled = false;
};

// Frame-sequence upscale pipeline for animated GIF and WebP inputs.
// For multi-frame animated outputs, overlaps decode + channel normalization,
// TileProcessor::process_image_u8_multipass (calling thread), and optional
// post-upscale resize + AnimatedEncoder::add_frame/finish across bounded
// frame/byte queues in strict frame order.
//
// When `output_format` is a static-only format (not "gif" or "webp"), emits a
// clear warning, upscales only the first frame synchronously (no worker
// threads), and returns it in `static_first_frame` with
// `wrote_static_fallback = true`.
auto upscale_animated_from_memory(
    std::string_view input_format, std::span<const uint8_t> raw_bytes, std::string_view output_format,
    std::string_view input_label, Engine& engine, const ProcessingConfig& config, const TileConfig& tile_config,
    int model_input_channels, const std::string& sr_xmp,
    std::function<void(const ProcessingProgress&)> progress_callback = {}, const std::atomic<bool>& cancel_flag = {},
    uint64_t max_total_pixels = 0,
    std::stop_token stop_token = {}) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError>;

namespace detail {

using AnimatedResizeFn = std::function<std::expected<Image, ImageError>(
    const Image& source, int dst_width, int dst_height, ResizeFilter filter)>;

// Internal pipeline entry point used by upscale_animated_from_memory and
// unit tests to inject mock decoders, encoders, or resize callbacks.
auto run_animated_upscale_pipeline(
    AnimatedDecoder& dec, AnimatedEncoder* encoder, bool target_is_animated, std::string_view input_label,
    Engine& engine, const ProcessingConfig& config, const TileConfig& tile_config, int model_input_channels,
    std::function<void(const ProcessingProgress&)> progress_callback, const std::atomic<bool>& cancel_flag,
    AnimatedResizeFn resize_fn = {},
    std::stop_token stop_token = {}) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError>;

} // namespace detail

} // namespace upix
