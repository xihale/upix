#include "core/animated_upscale.hpp"

#include "utils/logger.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace upix {

namespace {

constexpr size_t kMaxDecodedQueueFrames = 3;
constexpr size_t kMaxEncodedQueueFrames = 3;
constexpr size_t kMaxDecodedQueueBytes = 64ull * 1024ull * 1024ull;
constexpr size_t kMaxEncodedQueueBytes = 128ull * 1024ull * 1024ull;
constexpr auto kCancelPollInterval = std::chrono::milliseconds(50);

struct DecodedFrameItem {
    AnimationFrame frame;
    int frame_idx = 0;
    size_t bytes = 0;
};

struct UpscaledFrameItem {
    Image image;
    int delay_ms = 0;
    int frame_idx = 0;
    size_t bytes = 0;
};

auto default_resize(const Image& source, int dst_width, int dst_height, ResizeFilter filter)
    -> std::expected<Image, ImageError> {
    return resize_image(source, dst_width, dst_height, filter);
}

auto run_synchronous_animated_upscale(
    AnimatedDecoder& dec, AnimatedEncoder* encoder, bool target_is_animated, int frames_to_process, int native_width,
    int native_height, const ResolvedOutputSize& resolved_size, int effective_marker_scale,
    std::string_view input_label, Engine& engine, const ProcessingConfig& config, const TileConfig& tile_config,
    int model_input_channels, const std::function<void(const ProcessingProgress&)>& progress_callback,
    const std::atomic<bool>& cancel_flag, const detail::AnimatedResizeFn& resize_fn,
    const std::stop_token& stop_token) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError> {
    auto is_cancelled = [&]() -> bool {
        return cancel_flag.load(std::memory_order_acquire) || stop_token.stop_requested();
    };
    const ResizeFilter resize_filter = parse_resize_filter(config.resize_filter);
    TileProcessor processor;
    Image native_buf;
    int last_channels = dec.has_alpha() ? 4 : 3;
    int processed_frames = 0;

    while (processed_frames < frames_to_process && dec.has_more_frames()) {
        if (is_cancelled()) {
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
            auto resized = resize_fn(
                native_buf,
                resolved_size.width,
                resolved_size.height,
                resize_filter);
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

auto run_pipelined_animated_upscale(
    AnimatedDecoder& dec, AnimatedEncoder& encoder, int frames_to_process, int native_width, int native_height,
    const ResolvedOutputSize& resolved_size, int effective_marker_scale, std::string_view input_label, Engine& engine,
    const ProcessingConfig& config, const TileConfig& tile_config, int model_input_channels,
    const std::function<void(const ProcessingProgress&)>& progress_callback, const std::atomic<bool>& cancel_flag,
    const detail::AnimatedResizeFn& resize_fn,
    const std::stop_token& stop_token) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError> {
    auto is_cancelled = [&]() -> bool {
        return cancel_flag.load(std::memory_order_acquire) || stop_token.stop_requested();
    };
    if (is_cancelled()) {
        return std::unexpected(AnimatedUpscaleError{1, "Processing cancelled"});
    }

    const ResizeFilter resize_filter = parse_resize_filter(config.resize_filter);

    struct PipelineState {
        std::mutex mu;
        std::condition_variable_any decoded_cv;
        std::condition_variable_any encoded_cv;

        std::deque<DecodedFrameItem> decoded_queue;
        size_t decoded_bytes = 0;
        bool decode_done = false;

        std::deque<UpscaledFrameItem> encoded_queue;
        size_t encoded_bytes = 0;
        bool infer_done = false;

        std::vector<Image> free_buffers;
        size_t free_buffer_bytes = 0;

        bool aborted = false;
        std::optional<AnimatedUpscaleError> first_error;

        std::vector<uint8_t> final_encoded_bytes;
        int encoded_frames = 0;

        void notify_all() {
            decoded_cv.notify_all();
            encoded_cv.notify_all();
        }

        void fail(AnimatedUpscaleError err) {
            {
                std::lock_guard<std::mutex> lock(mu);
                if (!first_error.has_value()) {
                    first_error = std::move(err);
                }
                aborted = true;
            }
            notify_all();
        }

        auto acquire_native_buffer(int width, int height, int channels) -> Image {
            {
                std::lock_guard<std::mutex> lock(mu);
                for (auto it = free_buffers.begin(); it != free_buffers.end(); ++it) {
                    if (it->valid() && it->width() == width && it->height() == height &&
                        it->channels() == channels) {
                        Image reused = std::move(*it);
                        const size_t sz = reused.size();
                        free_buffers.erase(it);
                        free_buffer_bytes = (free_buffer_bytes >= sz) ? (free_buffer_bytes - sz) : 0;
                        return reused;
                    }
                }
            }
            return Image(width, height, channels);
        }

        void recycle_native_buffer(Image&& buf) {
            if (!buf.valid()) {
                return;
            }
            const size_t sz = buf.size();
            std::lock_guard<std::mutex> lock(mu);
            if (aborted || free_buffers.size() >= kMaxEncodedQueueFrames ||
                free_buffer_bytes + sz > kMaxEncodedQueueBytes) {
                return;
            }
            free_buffer_bytes += sz;
            free_buffers.push_back(std::move(buf));
        }
    };

    // Declared before stop_cb and both std::jthread workers so threads stop and
    // join, and stop_cb unregisters, before PipelineState, dec, or encoder can
    // be destroyed.
    PipelineState state;

    struct CancelCallback {
        PipelineState* state = nullptr;
        void operator()() const { state->fail(AnimatedUpscaleError{1, "Processing cancelled"}); }
    };
    const bool use_stop_token = stop_token.stop_possible();
    std::optional<std::stop_callback<CancelCallback>> stop_cb;
    if (use_stop_token) {
        stop_cb.emplace(stop_token, CancelCallback{&state});
    }

    auto wait_cancelable = [&](std::condition_variable_any& cv, std::unique_lock<std::mutex>& lock,
                               const std::stop_token& wait_stop_tok, auto&& pred) {
        if (use_stop_token) {
            cv.wait(lock, wait_stop_tok, pred);
        } else if (wait_stop_tok.stop_possible()) {
            cv.wait_for(lock, wait_stop_tok, kCancelPollInterval, pred);
        } else {
            cv.wait_for(lock, kCancelPollInterval, pred);
        }
    };

    // Stage 1: Decode + channel normalization (exclusive owner of `dec` while running).
    std::jthread decode_thread([&](std::stop_token stop_tok) {
        try {
            int decoded_frames = 0;
            while (decoded_frames < frames_to_process && dec.has_more_frames()) {
                if (stop_tok.stop_requested()) {
                    return;
                }
                if (is_cancelled()) {
                    state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(state.mu);
                    if (state.aborted) {
                        return;
                    }
                }

                auto frame_res = dec.next_frame();
                if (!frame_res.has_value()) {
                    state.fail(AnimatedUpscaleError{
                        frame_res.error().code, frame_res.error().message});
                    return;
                }
                AnimationFrame frame = std::move(frame_res.value());

                if (!normalize_image_channels(frame.image, model_input_channels, input_label)) {
                    state.fail(AnimatedUpscaleError{
                        1, "Incompatible animation frame channels"});
                    return;
                }

                const size_t frame_bytes = frame.image.size();
                DecodedFrameItem item{std::move(frame), decoded_frames, frame_bytes};

                {
                    std::unique_lock<std::mutex> lock(state.mu);
                    while (!state.aborted && !stop_tok.stop_requested()) {
                        if (is_cancelled()) {
                            lock.unlock();
                            state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                            return;
                        }
                        const bool has_space =
                            state.decoded_queue.empty() ||
                            (state.decoded_queue.size() < kMaxDecodedQueueFrames &&
                             state.decoded_bytes + frame_bytes <= kMaxDecodedQueueBytes);
                        if (has_space) {
                            break;
                        }
                        wait_cancelable(state.decoded_cv, lock, stop_tok, [&] {
                            return state.aborted || is_cancelled() || state.decoded_queue.empty() ||
                                   (state.decoded_queue.size() < kMaxDecodedQueueFrames &&
                                    state.decoded_bytes + frame_bytes <= kMaxDecodedQueueBytes);
                        });
                    }
                    if (state.aborted || stop_tok.stop_requested()) {
                        return;
                    }
                    state.decoded_bytes += item.bytes;
                    state.decoded_queue.push_back(std::move(item));
                }
                state.decoded_cv.notify_all();
                ++decoded_frames;
            }

            {
                std::lock_guard<std::mutex> lock(state.mu);
                state.decode_done = true;
            }
            state.decoded_cv.notify_all();
        } catch (const std::exception& e) {
            state.fail(AnimatedUpscaleError{1, e.what()});
        } catch (...) {
            state.fail(AnimatedUpscaleError{1, "Unknown error in animation decode stage"});
        }
    });

    // Stage 3: Optional resize + encode + finish (exclusive owner of `encoder` while running).
    std::jthread encode_thread([&](std::stop_token stop_tok) {
        try {
            while (true) {
                UpscaledFrameItem item;
                {
                    std::unique_lock<std::mutex> lock(state.mu);
                    while (!state.aborted && !stop_tok.stop_requested() &&
                           state.encoded_queue.empty() && !state.infer_done) {
                        if (is_cancelled()) {
                            lock.unlock();
                            state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                            return;
                        }
                        wait_cancelable(state.encoded_cv, lock, stop_tok, [&] {
                            return state.aborted || is_cancelled() || !state.encoded_queue.empty() || state.infer_done;
                        });
                    }
                    if (state.aborted || stop_tok.stop_requested()) {
                        return;
                    }
                    if (is_cancelled()) {
                        lock.unlock();
                        state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                        return;
                    }
                    if (state.encoded_queue.empty()) {
                        // infer_done == true and queue drained.
                        break;
                    }
                    item = std::move(state.encoded_queue.front());
                    state.encoded_queue.pop_front();
                    state.encoded_bytes =
                        (state.encoded_bytes >= item.bytes) ? (state.encoded_bytes - item.bytes) : 0;
                }
                state.encoded_cv.notify_all();

                if (is_cancelled()) {
                    state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                    return;
                }

                const Image* frame_out = &item.image;
                Image resized_buf;
                if (resolved_size.needs_resize) {
                    auto resized = resize_fn(
                        item.image,
                        resolved_size.width,
                        resolved_size.height,
                        resize_filter);
                    if (!resized.has_value()) {
                        state.fail(AnimatedUpscaleError{
                            resized.error().code, resized.error().message});
                        return;
                    }
                    resized_buf = std::move(resized.value());
                    frame_out = &resized_buf;
                }

                auto add_res = encoder.add_frame(*frame_out, item.delay_ms);
                if (!add_res.has_value()) {
                    state.fail(AnimatedUpscaleError{
                        add_res.error().code, add_res.error().message});
                    return;
                }
                ++state.encoded_frames;
                state.recycle_native_buffer(std::move(item.image));
            }

            if (is_cancelled()) {
                state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                return;
            }
            if (state.encoded_frames > 0) {
                auto finish_res = encoder.finish();
                if (!finish_res.has_value()) {
                    state.fail(AnimatedUpscaleError{
                        finish_res.error().code, finish_res.error().message});
                    return;
                }
                state.final_encoded_bytes = std::move(finish_res.value());
            }
        } catch (const std::exception& e) {
            state.fail(AnimatedUpscaleError{1, e.what()});
        } catch (...) {
            state.fail(AnimatedUpscaleError{1, "Unknown error in animation encode stage"});
        }
    });

    // Stage 2: GPU / neural inference on the calling thread.
    TileProcessor processor;
    int last_channels = dec.has_alpha() ? 4 : 3;
    int processed_frames = 0;

    try {
        while (true) {
            DecodedFrameItem item;
            {
                std::unique_lock<std::mutex> lock(state.mu);
                while (!state.aborted && state.decoded_queue.empty() && !state.decode_done) {
                    if (is_cancelled()) {
                        lock.unlock();
                        state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                        break;
                    }
                    wait_cancelable(state.decoded_cv, lock, stop_token, [&] {
                        return state.aborted || is_cancelled() || !state.decoded_queue.empty() || state.decode_done;
                    });
                }
                if (state.aborted) {
                    break;
                }
                if (is_cancelled()) {
                    lock.unlock();
                    state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                    break;
                }
                if (state.decoded_queue.empty()) {
                    // decode_done == true and queue drained.
                    break;
                }
                item = std::move(state.decoded_queue.front());
                state.decoded_queue.pop_front();
                state.decoded_bytes =
                    (state.decoded_bytes >= item.bytes) ? (state.decoded_bytes - item.bytes) : 0;
            }
            state.decoded_cv.notify_all();

            if (is_cancelled()) {
                state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                break;
            }

            const int ch = item.frame.image.channels();
            last_channels = ch;
            Image native_buf = state.acquire_native_buffer(native_width, native_height, ch);

            const int frame_idx = item.frame_idx;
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
                item.frame.image.data(),
                native_buf.data(),
                item.frame.image.width(),
                item.frame.image.height(),
                ch,
                engine,
                tile_config,
                config.double_upscale,
                frame_progress,
                cancel_flag,
                /*enable_alpha_bicubic=*/true);
            if (!tile_res.has_value()) {
                state.fail(AnimatedUpscaleError{
                    tile_res.error().code,
                    tile_res.error().message,
                    tile_res.error().transient_gpu,
                    tile_res.error().submit_stalled});
                break;
            }

            const size_t out_bytes = native_buf.size();
            UpscaledFrameItem out_item{std::move(native_buf), item.frame.delay_ms, frame_idx, out_bytes};

            {
                std::unique_lock<std::mutex> lock(state.mu);
                while (!state.aborted) {
                    if (is_cancelled()) {
                        lock.unlock();
                        state.fail(AnimatedUpscaleError{1, "Processing cancelled"});
                        break;
                    }
                    const bool has_space =
                        state.encoded_queue.empty() ||
                        (state.encoded_queue.size() < kMaxEncodedQueueFrames &&
                         state.encoded_bytes + out_bytes <= kMaxEncodedQueueBytes);
                    if (has_space) {
                        break;
                    }
                    wait_cancelable(state.encoded_cv, lock, stop_token, [&] {
                        return state.aborted || is_cancelled() || state.encoded_queue.empty() ||
                               (state.encoded_queue.size() < kMaxEncodedQueueFrames &&
                                state.encoded_bytes + out_bytes <= kMaxEncodedQueueBytes);
                    });
                }
                if (state.aborted) {
                    break;
                }
                state.encoded_bytes += out_item.bytes;
                state.encoded_queue.push_back(std::move(out_item));
            }
            state.encoded_cv.notify_all();
            ++processed_frames;
        }
    } catch (const std::exception& e) {
        state.fail(AnimatedUpscaleError{1, e.what()});
    } catch (...) {
        state.fail(AnimatedUpscaleError{1, "Unknown error in animation inference stage"});
    }

    {
        std::lock_guard<std::mutex> lock(state.mu);
        state.infer_done = true;
    }
    state.notify_all();

    decode_thread.join();
    encode_thread.join();
    stop_cb.reset();

    if (state.first_error.has_value()) {
        return std::unexpected(std::move(*state.first_error));
    }

    if (processed_frames <= 0) {
        return std::unexpected(AnimatedUpscaleError{
            7, "Animated input produced no frames"});
    }

    AnimatedUpscaleResult out;
    out.encoded_bytes = std::move(state.final_encoded_bytes);
    out.wrote_static_fallback = false;
    out.out_width = resolved_size.width;
    out.out_height = resolved_size.height;
    out.channels = last_channels;
    out.frame_count = processed_frames;
    out.effective_marker_scale = effective_marker_scale;
    out.metadata = dec.metadata();
    return out;
}

} // namespace

namespace detail {

auto run_animated_upscale_pipeline(
    AnimatedDecoder& dec, AnimatedEncoder* encoder, bool target_is_animated, std::string_view input_label,
    Engine& engine, const ProcessingConfig& config, const TileConfig& tile_config, int model_input_channels,
    std::function<void(const ProcessingProgress&)> progress_callback, const std::atomic<bool>& cancel_flag,
    AnimatedResizeFn resize_fn,
    std::stop_token stop_token) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError> {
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

    if (target_is_animated && encoder == nullptr) {
        return std::unexpected(AnimatedUpscaleError{
            19, "Animated encoder is null"});
    }

    const AnimatedResizeFn effective_resize = resize_fn ? std::move(resize_fn) : AnimatedResizeFn{default_resize};
    const int frames_to_process = target_is_animated ? total_frames : 1;

    if (!target_is_animated || frames_to_process <= 1) {
        return run_synchronous_animated_upscale(dec, encoder, target_is_animated, frames_to_process, native_width,
                                                native_height, resolved_size, effective_marker_scale, input_label,
                                                engine, config, tile_config, model_input_channels, progress_callback,
                                                cancel_flag, effective_resize, stop_token);
    }

    return run_pipelined_animated_upscale(dec, *encoder, frames_to_process, native_width, native_height, resolved_size,
                                          effective_marker_scale, input_label, engine, config, tile_config,
                                          model_input_channels, progress_callback, cancel_flag, effective_resize,
                                          stop_token);
}

} // namespace detail

auto upscale_animated_from_memory(
    std::string_view input_format, std::span<const uint8_t> raw_bytes, std::string_view output_format,
    std::string_view input_label, Engine& engine, const ProcessingConfig& config, const TileConfig& tile_config,
    int model_input_channels, const std::string& sr_xmp,
    std::function<void(const ProcessingProgress&)> progress_callback, const std::atomic<bool>& cancel_flag,
    uint64_t max_total_pixels,
    std::stop_token stop_token) -> std::expected<AnimatedUpscaleResult, AnimatedUpscaleError> {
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

    return detail::run_animated_upscale_pipeline(dec, encoder.get(), target_is_animated, input_label, engine, config,
                                                 tile_config, model_input_channels, std::move(progress_callback),
                                                 cancel_flag, {}, std::move(stop_token));
}

} // namespace upix
