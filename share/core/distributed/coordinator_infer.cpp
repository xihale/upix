#include "coordinator.hpp"
#include "coordinator_internal.hpp"
#include "core/animated_upscale.hpp"
#include "core/tile_types.hpp"
#include "core/engine_setup.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/image.hpp"
#include "utils/logger.hpp"
#include "utils/sr_marker.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <expected>

namespace upix {

void Coordinator::set_engine_idle_timeout(std::chrono::seconds idle_timeout) {
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        engine_slot_.set_policy(EngineIdlePolicy(idle_timeout));
    }
    engine_reaper_cv_.notify_one();
    if (idle_timeout.count() > 0) {
        LOG_INFO("Coordinator", "Engine idle release enabled ({}s of inactivity)",
                 idle_timeout.count());
    } else {
        LOG_INFO("Coordinator",
                 "Engine idle release disabled: the local engine stays warm for "
                 "the process lifetime");
    }
}

auto Coordinator::engine_idle_timeout() const -> std::chrono::seconds {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    return engine_slot_.policy().idle_timeout();
}

void Coordinator::set_engine_factory(IdleEngineSlot::Factory factory) {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    engine_slot_.set_factory(std::move(factory));
}

bool Coordinator::has_engine() const {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    return engine_slot_.has_engine();
}

void Coordinator::set_local_task_handler(LocalTaskHandler handler) {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    local_task_handler_ = std::move(handler);
}

// Lazily create + initialize the local engine (GPU → CPU fallback) and ensure
// `model_name` is loaded. Idempotent. Mirrors share/core/serve/daemon.cpp.
// Caller holds engine_mutex_ (see the header): creation is serialized with
// inference so the idle reaper can never destroy a live engine.
bool Coordinator::ensure_engine_ready_locked(const std::string& model_name) {
    const bool had_engine = engine_slot_.has_engine();
    // Phone submissions keep the deep-idle clock fresh too (same GPU stack).
    note_gpu_activity();
    auto acquired = engine_slot_.acquire(std::chrono::steady_clock::now());
    if (!acquired) {
        LOG_ERROR("Coordinator", acquired.error());
        return false;
    }
    Engine& engine = **acquired;
    if (!tile_processor_) {
        tile_processor_ = std::make_unique<TileProcessor>();
    }
    if (!had_engine) {
        // Fresh creation (first submit, or a re-create after an idle release).
        // The model has to be loaded again — loaded_model_name_ was cleared
        // when the previous engine was destroyed.
        engine_reaper_cv_.notify_one();
        LOG_INFO("Coordinator", "Local engine ready on " +
                 std::string(engine.current_device() == DeviceType::GPU_VULKAN ? "GPU" : "CPU"));
    }

    return switch_model(engine, model_manager_, loaded_model_name_, model_name, "Coordinator");
}

// Idle-release: destroy the local engine (and its model weights) once the
// policy's window has elapsed without a submission. The next submission
// re-creates it through the slot's factory, so remote service availability is
// unchanged — only the warm-engine shortcut is given up while nothing is
// running. Mirrors the desktop GUI's real problem: the Coordinator's engine and
// the local batch pipeline's EnginePool each held a full copy of the weights.
bool Coordinator::release_engine_if_idle() {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    if (!engine_slot_.release_if_idle(std::chrono::steady_clock::now())) {
        return false;
    }
    // The destroyed engine took the model with it: the recreated engine must
    // load it again, otherwise inference would run on an empty net.
    const std::string previous_model = loaded_model_name_;
    loaded_model_name_.clear();
    tile_processor_.reset();
    trim_process_memory();
    LOG_INFO("Coordinator",
             "Released idle local engine: model '{}' unloaded after {}s without a "
             "submission ({} instantiation(s) so far); the next submission "
             "re-creates it",
             previous_model.empty() ? "(none)" : previous_model,
             engine_slot_.policy().idle_timeout().count(), engine_slot_.created());
    return true;
}

void Coordinator::engine_reaper_loop(std::stop_token st) {
    std::unique_lock<std::mutex> lk(engine_mutex_);
    if (!engine_slot_.policy().enabled()) {
        return;  // policy disabled after the reaper was armed
    }
    LOG_INFO("Coordinator",
             "Engine idle reaper started (release after {}s idle)",
             engine_slot_.policy().idle_timeout().count());

    while (!st.stop_requested()) {
        // Park indefinitely with zero periodic wakeups while no engine is
        // loaded; ensure_engine_ready_locked() notifies engine_reaper_cv_ when
        // an engine becomes active, and stop_token wakes us immediately on stop().
        if (!engine_slot_.has_engine()) {
            engine_reaper_cv_.wait(lk, st, [this] {
                return engine_slot_.has_engine() || !engine_slot_.policy().enabled();
            });
            if (st.stop_requested()) {
                break;
            }
            if (!engine_slot_.policy().enabled()) {
                break;
            }
        }
        const auto wait = engine_slot_.policy().remaining(std::chrono::steady_clock::now());
        if (!wait) {
            if (!engine_slot_.policy().enabled()) {
                break;
            }
            engine_reaper_cv_.wait(lk, st, [this] {
                return !engine_slot_.has_engine() || !engine_slot_.policy().enabled() ||
                       engine_slot_.policy().remaining(std::chrono::steady_clock::now()).has_value();
            });
            continue;
        }
        if (wait->count() > 0) {
            // Sleep directly until the exact expiration deadline (or until
            // stop_requested()) while engine_mutex_ is released so inference
            // is never blocked. If activity extends the deadline, the next
            // iteration recomputes remaining(now) without releasing early.
            engine_reaper_cv_.wait_for(lk, st, *wait, [this] {
                return !engine_slot_.has_engine() || !engine_slot_.policy().enabled();
            });
            continue;
        }
        lk.unlock();
        release_engine_if_idle();
        lk.lock();
    }
    lk.unlock();
    LOG_INFO("Coordinator", "Engine idle reaper stopped");
}

// Upscale a submitted image on the PC's own engine. image_data is raw u8 pixels.
// Replaces the old multi-worker distribute_task — no tile dispatch, no workers.
auto Coordinator::process_locally(
    const std::vector<uint8_t>& image_data, int width, int height, int channels, const std::string& model_name,
    const ProcessingConfig& config, const std::string& output_format, int output_quality,
    const EncoderOptions& encoder_opts, std::function<void(float)> progress_sink, const std::atomic<bool>* cancel_flag,
    const ImageMetadata& metadata) -> std::expected<std::vector<uint8_t>, CoordinatorError> {

    const auto canceled = [cancel_flag] {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed);
    };

    if (canceled()) {
        return std::unexpected(CoordinatorError{7, "canceled"});
    }

    LocalTaskHandler override_handler;
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        override_handler = local_task_handler_;
    }
    if (override_handler) {
        return override_handler(model_name, width, height, channels,
                                std::move(progress_sink), cancel_flag);
    }

    // Inference is serialized under engine_mutex_ (Vulkan is not concurrency-safe).
    // The post-inference encode deliberately runs OUTSIDE the lock: it is pure
    // CPU over local buffers and can take seconds on large outputs — holding
    // the lock through it would stall other sessions' ensure_engine_ready().
    int scale = 1;
    int out_w = 0;
    int out_h = 0;
    Image out_image;
    double inf_s = 0.0;
    std::string inference_error;
    // Effective model name, snapshotted under engine_mutex_: loaded_model_name_
    // may be reassigned by another session's switch_model() (it is only
    // serialized by that mutex), and it is read again below for the SR marker.
    std::string effective_model;
    ResolvedOutputSize resolved_size{};
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        // Re-check after the (possibly long) engine lock wait: another
        // connection's task may have run while this one queued behind it,
        // and the cancel may have landed during that wait.
        if (canceled()) {
            return std::unexpected(CoordinatorError{7, "canceled"});
        }
        // Engine (re)creation happens under the same lock: the idle reaper
        // destroys the engine only while holding engine_mutex_, so an engine it
        // released between the submit and this point is simply re-created here
        // (with the model reloaded) instead of being dereferenced.
        if (!ensure_engine_ready_locked(model_name)) {
            return std::unexpected(CoordinatorError{2, "Engine/model not ready: " + model_name});
        }
        Engine& engine = *engine_slot_.engine();
        scale = engine.get_scale_factor();
        auto resolved = resolve_output_dimensions(width, height, scale, config);
        if (!resolved.has_value()) {
            return std::unexpected(CoordinatorError{3, resolved.error()});
        }
        resolved_size = resolved.value();
        out_w = width * scale;
        out_h = height * scale;
        const size_t out_bytes_n =
            static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * static_cast<size_t>(channels);
        if (out_w <= 0 || out_h <= 0 || out_bytes_n > detail::MAX_RAW_OUTPUT_BYTES) {
            return std::unexpected(CoordinatorError{3, "Invalid output dimensions"});
        }

        // tile_size 0 = remote auto: the phone did not pin a size, so the PC
        // picks one with the same TileSizeOptimizer probe the CLI's
        // --auto-tile uses. The per-size benchmarks are cached per
        // (hardware, model, device, tile size) — in memory and persisted to
        // disk (~/.cache/upix/auto_tile_cache.json) — so the one-time
        // measurement cost (~8 sizes x (2 warmup + 10 timed) single-tile
        // forwards) is paid once per hardware+model, not per task or
        // process; the engine recommendation is the fallback if the probe
        // cannot produce a usable size.
        int tile_size = config.tile_size;
        if (tile_size == 0) {
            TileSizeOptimizer optimizer;
            ModelConstraints mc;
            mc.model_name = model_name.empty() ? loaded_model_name_ : model_name;
            mc.min_tile_size = config.min_tile_size;
            mc.max_tile_size = config.max_tile_size;
            tile_size = optimizer.find_optimal_tile_size(
                engine, mc, config, width, height);
            if (tile_size <= 0) {
                tile_size = engine.get_recommended_tile_size();
            }
            LOG_INFO("Coordinator",
                     "Auto-selected tile size {} for remote task (tile_size=0)",
                     tile_size);
        }

        effective_model = model_name.empty() ? loaded_model_name_ : model_name;
        LOG_INFO("Coordinator", "Processing locally: {}x{} model={} tile={}", width, height,
                 effective_model, tile_size);

        out_image = Image(out_w, out_h, channels);

        TileConfig tc;
        tc.tile_size = tile_size;
        tc.overlap = config.tile_overlap;
        tc.batch_size = 1;

        // Cancellation is wired to the per-task atomic owned by the
        // connection handler (MSG_TASK_CANCEL / dead peer / stop()).
        // TileProcessor checks it between tiles, so a cancel costs at most
        // one tile of wasted inference instead of a whole image.
        std::atomic<bool> local_cancel{false};
        const std::atomic<bool>& cancel = cancel_flag != nullptr ? *cancel_flag : local_cancel;
        const auto t_inf_start = std::chrono::steady_clock::now();
        auto res = tile_processor_->process_image_u8(
            image_data.data(), out_image.data(),
            width, height, channels,
            engine, tc,
            [this, &progress_sink](const ProcessingProgress& p) {
                const float frac = p.percentage() / 100.0f;
                if (on_task_progress_) {
                    on_task_progress_(frac);
                }
                if (progress_sink) {
                    progress_sink(frac);
                }
            },
            cancel,
            /*enable_alpha_bicubic=*/true);
        inf_s = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t_inf_start).count();
        // Idle clock starts when the engine's last work item ends, not when it
        // started: a 10-minute upscale must not look idle one tick after it
        // finishes. (Still under the lock, so the engine cannot be released
        // between here and the encode below.)
        engine_slot_.touch(std::chrono::steady_clock::now());
        note_gpu_activity();
        if (!res) {
            inference_error = res.error().message;
        }
    }
    if (!inference_error.empty()) {
        return std::unexpected(CoordinatorError{4, inference_error});
    }
    // Canceled between the last tile and the encode: skip the (multi-second,
    // un-interruptible) output encode — nobody is waiting for the bytes.
    if (canceled()) {
        return std::unexpected(CoordinatorError{7, "canceled"});
    }

    if (resolved_size.needs_resize) {
        LOG_INFO("Coordinator", "Resizing output from {}x{} to {}x{} ({})",
                 out_w, out_h, resolved_size.width, resolved_size.height,
                 config.resize_filter.empty() ? "lanczos" : config.resize_filter);
        auto resized = resize_image(
            out_image, resolved_size.width, resolved_size.height,
            parse_resize_filter(config.resize_filter));
        if (!resized.has_value()) {
            return std::unexpected(CoordinatorError{
                5, std::format("output resize failed: {}", resized.error().message)});
        }
        out_image = std::move(resized.value());
        out_w = resolved_size.width;
        out_h = resolved_size.height;
    }

    // Encode before transport: a camera photo at x2 is hundreds of MB raw but
    // only a few MB as jpg/webp. The phone forwards these bytes to Kotlin as-is.
    //   jpg/webp — lossy; output_quality (default 90) is real compression.
    //   png      — lossless; the zlib level only trades encode CPU for transport
    //              SIZE, never pixel quality. Level 9 (the old default, quality=1)
    //              is a pure pessimization: on a 7000x7200 photo it spent ~111 s of
    //              CPU to save ~9 MB vs level 1 (2.4 s). Level 4 sits at the size/
    //              time knee measured on real photos (good ratio, just before the
    //              level 8-9 explosion) — identical decoded pixels, ~24x faster
    //              than level 9. (quality 61 -> zlib level 4 via png_compression_level_from_quality.)
    int transport_quality = output_quality;
    EncoderOptions transport_opts = encoder_opts;
    if (output_format == "png") {
        transport_quality = 61;  // -> zlib level 4 via png_compression_level_from_quality
        // The transport encode is a bandwidth knob, not the user's output
        // setting: force the derived level so an explicit --png-level cannot
        // re-inflate the transport stream.
        transport_opts.png_level = -1;
    }
    const auto t_enc_start = std::chrono::steady_clock::now();
    // The SR marker rides with the remote output: the phone writes these
    // bytes verbatim, so remote results are recognized on re-input the same
    // way local ones are.
    const int effective_marker_scale = std::max(
        1, static_cast<int>(std::lround(resolved_size.effective_scale)));
    const auto sr_xmp = sr_marker::build_xmp(
        effective_model, effective_marker_scale, static_cast<int64_t>(std::time(nullptr)));
    auto encoded = out_image.save_to_memory(
        output_format, transport_quality, sr_xmp, transport_opts, metadata);
    const auto t_enc_end = std::chrono::steady_clock::now();
    if (!encoded) {
        return std::unexpected(CoordinatorError{5, std::format("output encode failed: {}", encoded.error().message)});
    }
    // The result streams back in MSG_CLIENT_DATA chunks, so the only hard
    // ceiling is what fits a uint32 total length. (Historically anything over
    // 100 MB was rejected with "use jpg or webp"; chunking removed that.)
    if (encoded->size() > 0xFFFFFFFFull) {
        return std::unexpected(CoordinatorError{
            6, std::format("Encoded output too large for transport ({})",
                           detail::format_bytes(encoded->size()))});
    }

    const double enc_s = std::chrono::duration<double>(t_enc_end - t_enc_start).count();
    LOG_INFO("Coordinator", "Local upscale done: inference {} + encode {} ({}x{} {} -> {})",
             detail::format_seconds(inf_s), detail::format_seconds(enc_s), out_w, out_h,
             output_format, detail::format_bytes(encoded->size()));

    return std::move(*encoded);
}

auto Coordinator::process_locally_animated(
    std::string_view input_format, const std::vector<uint8_t>& compressed_input, const std::string& model_name,
    const ProcessingConfig& config, const std::string& output_format, int output_quality,
    const EncoderOptions& encoder_opts, std::function<void(float)> progress_sink,
    const std::atomic<bool>* cancel_flag) -> std::expected<std::vector<uint8_t>, CoordinatorError> {

    const auto canceled = [cancel_flag] {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed);
    };
    if (canceled()) {
        return std::unexpected(CoordinatorError{7, "canceled"});
    }

    const AnimationInfo anim_info = probe_animation(input_format, compressed_input);
    if (!anim_info.is_animated) {
        return std::unexpected(CoordinatorError{3, "Animated input probe failed"});
    }

    LocalTaskHandler override_handler;
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        override_handler = local_task_handler_;
    }
    if (override_handler) {
        return override_handler(model_name, anim_info.width, anim_info.height, anim_info.has_alpha ? 4 : 3,
                                std::move(progress_sink), cancel_flag);
    }

    int expected_channels = 0;
    {
        std::lock_guard<std::mutex> lk(models_mutex_);
        if (auto task_model = model_manager_.get_model(model_name)) {
            expected_channels = task_model->input_channels;
        }
    }

    ProcessingConfig anim_config = config;
    anim_config.output_quality = output_quality;
    anim_config.encoder = encoder_opts;

    std::expected<AnimatedUpscaleResult, AnimatedUpscaleError> anim_res =
        std::unexpected(AnimatedUpscaleError{1, "not started"});
    std::string effective_model;
    double inf_s = 0.0;
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        if (canceled()) {
            return std::unexpected(CoordinatorError{7, "canceled"});
        }
        if (!ensure_engine_ready_locked(model_name)) {
            return std::unexpected(CoordinatorError{2, "Engine/model not ready: " + model_name});
        }
        Engine& engine = *engine_slot_.engine();
        effective_model = model_name.empty() ? loaded_model_name_ : model_name;
        const int scale = std::max(1, engine.get_scale_factor());
        auto resolved = resolve_output_dimensions(anim_info.width, anim_info.height, scale, anim_config);
        if (!resolved.has_value()) {
            return std::unexpected(CoordinatorError{3, resolved.error()});
        }

        int tile_size = anim_config.tile_size;
        if (tile_size == 0) {
            TileSizeOptimizer optimizer;
            ModelConstraints mc;
            mc.model_name = effective_model;
            mc.min_tile_size = anim_config.min_tile_size;
            mc.max_tile_size = anim_config.max_tile_size;
            tile_size = optimizer.find_optimal_tile_size(engine, mc, anim_config, anim_info.width, anim_info.height);
            if (tile_size <= 0) {
                tile_size = engine.get_recommended_tile_size();
            }
        }

        TileConfig tc;
        tc.tile_size = tile_size;
        tc.overlap = anim_config.tile_overlap;
        tc.batch_size = 1;

        const int effective_marker_scale = std::max(1, static_cast<int>(std::lround(resolved->effective_scale)));
        const auto sr_xmp =
            sr_marker::build_xmp(effective_model, effective_marker_scale, static_cast<int64_t>(std::time(nullptr)));

        std::atomic<bool> local_cancel{false};
        const std::atomic<bool>& cancel = cancel_flag != nullptr ? *cancel_flag : local_cancel;
        const auto t_inf_start = std::chrono::steady_clock::now();
        anim_res = upscale_animated_from_memory(
            input_format, compressed_input, output_format, "remote animated task", engine, anim_config, tc,
            expected_channels, sr_xmp,
            [this, &progress_sink](const ProcessingProgress& p) {
                const float frac = p.percentage() / 100.0f;
                if (on_task_progress_) {
                    on_task_progress_(frac);
                }
                if (progress_sink) {
                    progress_sink(frac);
                }
            },
            cancel);
        inf_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_inf_start).count();
        engine_slot_.touch(std::chrono::steady_clock::now());
        note_gpu_activity();
    }

    if (!anim_res.has_value()) {
        if (canceled()) {
            return std::unexpected(CoordinatorError{7, "canceled"});
        }
        return std::unexpected(CoordinatorError{4, anim_res.error().message});
    }
    if (canceled()) {
        return std::unexpected(CoordinatorError{7, "canceled"});
    }

    std::vector<uint8_t> encoded_out;
    if (anim_res->wrote_static_fallback) {
        int transport_quality = output_quality;
        EncoderOptions transport_opts = encoder_opts;
        if (output_format == "png") {
            transport_quality = 61;
            transport_opts.png_level = -1;
        }
        const auto sr_xmp = sr_marker::build_xmp(effective_model, anim_res->effective_marker_scale,
                                                 static_cast<int64_t>(std::time(nullptr)));
        auto encoded = anim_res->static_first_frame.save_to_memory(output_format, transport_quality, sr_xmp,
                                                                   transport_opts, anim_res->metadata);
        if (!encoded) {
            return std::unexpected(
                CoordinatorError{5, std::format("output encode failed: {}", encoded.error().message)});
        }
        encoded_out = std::move(*encoded);
    } else {
        encoded_out = std::move(anim_res->encoded_bytes);
    }

    if (encoded_out.size() > 0xFFFFFFFFull) {
        return std::unexpected(CoordinatorError{
            6, std::format("Encoded output too large for transport ({})", detail::format_bytes(encoded_out.size()))});
    }

    LOG_INFO("Coordinator", "Local animated upscale done: {} ({}x{}, {} frames, {} -> {})",
             detail::format_seconds(inf_s), anim_res->out_width, anim_res->out_height, anim_res->frame_count,
             output_format, detail::format_bytes(encoded_out.size()));

    return encoded_out;
}

} // namespace upix
