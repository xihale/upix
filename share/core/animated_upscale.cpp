#include "core/animated_upscale.hpp"

#include "utils/logger.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

namespace upix {

auto upscale_animated_from_memory(
    std::string_view input_format,
    std::span<const uint8_t> raw_bytes,
    std::string_view output_format,
    std::string_view input_label,
    Engine& engine,
    const ProcessingConfig& config,
    const TileConfig& tile_config,
    int model_input_channels,
    const std::string& sr_xmp,
    std::function<void(const ProcessingProgress&)> progress_callback,
    const std::atomic<bool>& cancel_flag,
    uint64_t max_total_pixels)
    -> expected<AnimatedUpscaleResult, AnimatedUpscaleError> {
    auto dec_res = AnimatedDecoder::open(input_format, raw_bytes, max_total_pixels);
    if (!dec_res.has_value()) {
        return std::unexpected(AnimatedUpscaleError{
            dec_res.error().code, dec_res.error().message});
    }
    auto& dec = *dec_res.value();

    const int in_w = dec.width();
    const int in_h = dec.height();
    const int total_frames = dec.frame_count();
    const int scale_factor = std::max(1, engine.get_scale_factor());

    const auto resolved_res =
        resolve_output_dimensions(in_w, in_h, scale_factor, config);
    if (!resolved_res.has_value()) {
        return std::unexpected(AnimatedUpscaleError{1, resolved_res.error()});
    }
    const ResolvedOutputSize resolved_size = resolved_res.value();

    const int64_t neural_scale = config.double_upscale
        ? static_cast<int64_t>(scale_factor) * scale_factor
        : static_cast<int64_t>(scale_factor);
    const int64_t native_w64 = static_cast<int64_t>(in_w) * neural_scale;
    const int64_t native_h64 = static_cast<int64_t>(in_h) * neural_scale;
    constexpr uint64_t kMaxChannels = 4u;
    const bool size_overflow =
        native_w64 > 0 && native_h64 > 0 &&
        static_cast<uint64_t>(native_w64) >
            std::numeric_limits<size_t>::max() /
                (static_cast<uint64_t>(native_h64) * kMaxChannels);
    if (native_w64 <= 0 || native_h64 <= 0 ||
        native_w64 > std::numeric_limits<int>::max() ||
        native_h64 > std::numeric_limits<int>::max() || size_overflow) {
        return std::unexpected(AnimatedUpscaleError{
            1, "Upscaled animation frame dimensions out of range"});
    }
    const int native_width = static_cast<int>(native_w64);
    const int native_height = static_cast<int>(native_h64);
    const int effective_marker_scale = std::max(
        1, static_cast<int>(std::lround(resolved_size.effective_scale)));

    const bool target_is_animated = is_animated_output_format(output_format);
    if (!target_is_animated) {
        LOG_WARNING(
            "Task",
            "Animated input ({} frames) targets static-only output format '{}'; "
            "writing only the first upscaled frame: {}",
            total_frames,
            output_format.empty() ? "png" : output_format,
            input_label);
    }

    std::unique_ptr<AnimatedEncoder> encoder;
    if (target_is_animated) {
        auto enc_res = AnimatedEncoder::open(
            output_format,
            resolved_size.width,
            resolved_size.height,
            dec.loop_count(),
            config.output_quality,
            sr_xmp,
            config.encoder,
            dec.metadata());
        if (!enc_res.has_value()) {
            return std::unexpected(AnimatedUpscaleError{
                enc_res.error().code, enc_res.error().message});
        }
        encoder = std::move(enc_res.value());
    }

    const int frames_to_process = target_is_animated ? total_frames : 1;
    TileProcessor processor;
    Image native_buf;
    int last_channels = dec.has_alpha() ? 4 : 3;
    int processed_frames = 0;

    while (processed_frames < frames_to_process && dec.has_more_frames()) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return std::unexpected(AnimatedUpscaleError{1, "Processing cancelled"});
        }

        auto frame_res = dec.next_frame();
        if (!frame_res.has_value()) {
            return std::unexpected(AnimatedUpscaleError{
                frame_res.error().code, frame_res.error().message});
        }
        AnimationFrame frame = std::move(frame_res.value());

        if (!normalize_image_channels(frame.image, model_input_channels, input_label)) {
            return std::unexpected(AnimatedUpscaleError{
                1, "Incompatible animation frame channels"});
        }

        const int ch = frame.image.channels();
        last_channels = ch;
        if (!native_buf.valid() ||
            native_buf.width() != native_width ||
            native_buf.height() != native_height ||
            native_buf.channels() != ch) {
            native_buf = Image(native_width, native_height, ch);
        }

        const int frame_idx = processed_frames;
        auto frame_progress = [&](const ProcessingProgress& prog) {
            if (!progress_callback) {
                return;
            }
            ProcessingProgress agg;
            const int per_frame_tiles = std::max(1, prog.total_tiles);
            agg.total_tiles = per_frame_tiles * frames_to_process;
            agg.completed_tiles =
                frame_idx * per_frame_tiles +
                std::clamp(prog.completed_tiles, 0, per_frame_tiles);
            agg.current_tile_x = prog.current_tile_x;
            agg.current_tile_y = prog.current_tile_y;
            progress_callback(agg);
        };

        auto tile_res = processor.process_image_u8_multipass(
            frame.image.data(),
            native_buf.data(),
            frame.image.width(),
            frame.image.height(),
            ch,
            engine,
            tile_config,
            config.double_upscale,
            frame_progress,
            cancel_flag,
            /*enable_alpha_bicubic=*/true);
        if (!tile_res.has_value()) {
            return std::unexpected(AnimatedUpscaleError{
                tile_res.error().code,
                tile_res.error().message,
                tile_res.error().transient_gpu,
                tile_res.error().submit_stalled});
        }

        const Image* frame_out = &native_buf;
        Image resized_buf;
        if (resolved_size.needs_resize) {
            auto resized = resize_image(
                native_buf,
                resolved_size.width,
                resolved_size.height,
                parse_resize_filter(config.resize_filter));
            if (!resized.has_value()) {
                return std::unexpected(AnimatedUpscaleError{
                    resized.error().code, resized.error().message});
            }
            resized_buf = std::move(resized.value());
            frame_out = &resized_buf;
        }

        if (!target_is_animated) {
            AnimatedUpscaleResult out;
            out.wrote_static_fallback = true;
            out.out_width = resolved_size.width;
            out.out_height = resolved_size.height;
            out.channels = frame_out->channels();
            out.frame_count = 1;
            out.effective_marker_scale = effective_marker_scale;
            out.metadata = dec.metadata();
            out.static_first_frame = resolved_size.needs_resize
                ? std::move(resized_buf)
                : std::move(native_buf);
            return out;
        }

        auto add_res = encoder->add_frame(*frame_out, frame.delay_ms);
        if (!add_res.has_value()) {
            return std::unexpected(AnimatedUpscaleError{
                add_res.error().code, add_res.error().message});
        }
        ++processed_frames;
    }

    if (processed_frames <= 0) {
        return std::unexpected(AnimatedUpscaleError{
            7, "Animated input produced no frames"});
    }

    auto finish_res = encoder->finish();
    if (!finish_res.has_value()) {
        return std::unexpected(AnimatedUpscaleError{
            finish_res.error().code, finish_res.error().message});
    }

    AnimatedUpscaleResult out;
    out.encoded_bytes = std::move(finish_res.value());
    out.wrote_static_fallback = false;
    out.out_width = resolved_size.width;
    out.out_height = resolved_size.height;
    out.channels = last_channels;
    out.frame_count = processed_frames;
    out.effective_marker_scale = effective_marker_scale;
    out.metadata = dec.metadata();
    return out;
}

} // namespace upix
