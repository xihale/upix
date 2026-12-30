// `upix <image>` — the main upscale path (the old explicit `process`
// subcommand is gone; the same options live on the root verb).
//
// Single file: try to delegate to a warm daemon first (skips the ~490ms
// init+load), spawning one if none is running, else init an inline engine and
// process. Directory: batch over all images, with optional GPU submit-queue
// pipeline or CPU EnginePool.
//
// Migrated verbatim from the legacy monolithic main.cpp; only the argv parsing
// (now done by CLI11 in cli_app.cpp) was removed. Business logic is unchanged.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <vector>
#include <expected>

#include "args.hpp"
#include "cli_app.hpp"
#include "common.hpp"
#include "utils/animated_image.hpp"
#include "utils/streaming_encoder.hpp"
#include "utils/image.hpp"
#include "utils/image_internal.hpp"
#include "utils/exif.hpp"
#include "utils/logger.hpp"
#include "utils/sr_marker.hpp"
#include "core/animated_upscale.hpp"
#include "core/config.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/gpu_retry.hpp"
#include "core/serve/daemon.hpp"  // default_serve_socket_path
#include "core/serve/daemon_control.hpp"
#include "core/engine.hpp"
#include "core/engine_setup.hpp"
#include "core/model_manager.hpp"
#include "core/tile_processor.hpp"
#include "process_batch.hpp"  // run_batch (directory path, Layer 2 Task 4)

namespace fs = std::filesystem;

namespace {

// Model used to tag a derived default output when the user named none: the
// first model the manager finds in models_dir — the same "first available"
// rule setup_engine and run_batch use.
auto first_model_name(const std::string& models_dir) -> std::string {
    upix::ModelManager manager(models_dir);
    auto scan = manager.scan_models();
    if (scan && !scan->empty() && !manager.available_models().empty()) {
        return manager.available_models().front().name;
    }
    return "model";
}

void log_missing_model_hint() {
    LOG_ERROR("Engine",
              "Install a model with `upix model download <name>` "
              "(see `upix model list-remote` or `upix model list`)");
}

auto validate_processing_config(const upix::ProcessingConfig& config) -> bool {
    const auto errors = config.validate();
    if (!errors.empty()) {
        LOG_ERROR("Config", "Configuration errors:");
        for (const auto& err : errors) {
            LOG_ERROR("Config", "  - {}", err);
        }
        return false;
    }
    return true;
}

auto make_tile_config(const upix::ProcessingConfig& config) -> upix::TileConfig {
    upix::TileConfig tile_config;
    tile_config.tile_size = config.tile_size;
    tile_config.overlap = config.tile_overlap;
    tile_config.batch_size = config.batch_size;
    tile_config.tta_mode = config.tta_mode;
    return tile_config;
}

auto resolve_output_size_or_log(int width, int height, int scale,
                                const upix::ProcessingConfig& config)
    -> std::optional<upix::ResolvedOutputSize> {
    const auto resolved_res = upix::resolve_output_dimensions(width, height, scale, config);
    if (!resolved_res.has_value()) {
        LOG_ERROR("Engine", "Invalid output dimensions: {}", resolved_res.error());
        return std::nullopt;
    }
    return resolved_res.value();
}

struct PreparedOutputTarget {
    fs::path final_output_path;
    std::string sr_xmp;
    std::string out_format;
    bool skipped = false;
};

auto prepare_output_target(const std::string& input_path,
                           const std::string& output_path,
                           const std::string& model_name_resolved,
                           const upix::ProcessingConfig& config,
                           const upix::ResolvedOutputSize& resolved_size,
                           std::string eff_output) -> PreparedOutputTarget {
    PreparedOutputTarget target;

    // Finalize templated output path with resolved output dimensions ({w}/{h}/{scale}).
    if (output_path.empty() && !config.filename_template.empty()) {
        eff_output = derive_default_output(
            input_path, model_name_resolved, false, config.filename_template,
            resolved_size.effective_scale, resolved_size.width, resolved_size.height);
    }

    auto final_output_path = upix::resolve_output_path(eff_output, config);
    if (config.overwrite_policy == upix::OverwritePolicy::Skip) {
        std::error_code ex_ec;
        if (fs::exists(final_output_path, ex_ec) && !ex_ec) {
            LOG_INFO("Engine", "Skipped (output already exists): {} -> {}",
                     input_path, final_output_path.string());
            if (machine_output_enabled()) {
                emit_json_line(format_skipped_event(input_path, "output_exists"));
            }
            target.final_output_path = std::move(final_output_path);
            target.skipped = true;
            return target;
        }
    } else if (config.overwrite_policy == upix::OverwritePolicy::Rename) {
        final_output_path = upix::resolve_unique_output_path(final_output_path);
    }

    // Match the daemon path: an explicit -o into a not-yet-existing directory
    // creates it instead of failing at open() time.
    if (!final_output_path.parent_path().empty()) {
        std::error_code mk_ec;
        fs::create_directories(final_output_path.parent_path(), mk_ec);
    }

    const int effective_marker_scale = std::max(
        1, static_cast<int>(std::lround(resolved_size.effective_scale)));
    target.sr_xmp = upix::sr_marker::build_xmp(
        model_name_resolved, effective_marker_scale,
        static_cast<int64_t>(std::time(nullptr)));
    target.out_format = infer_format_from_extension(final_output_path.string());
    target.final_output_path = std::move(final_output_path);
    return target;
}

struct SingleImageEngineSetup {
    upix::EngineSetupResult engine_setup;
    std::string model_name_resolved;
    int model_input_channels = 3;
    int scale = 1;
    std::string eff_output;
};

auto setup_single_image_engine(const args::Process& a, EffectiveProcessingConfig& effective, bool force_cpu, int gpu_id,
                               bool log_model_ready) -> std::optional<SingleImageEngineSetup> {
    auto& config = effective.config;
    auto setup = upix::setup_engine(
        force_cpu ? upix::SetupDevice::CPU
                  : (a.use_gpu ? upix::SetupDevice::GPU_THEN_CPU : upix::SetupDevice::ENGINE_DEFAULT),
        a.models_dir, a.model_name, gpu_id);
    if (!setup) {
        LOG_ERROR("Engine", "{}", setup.error());
        log_missing_model_hint();
        return std::nullopt;
    }

    SingleImageEngineSetup result;
    result.engine_setup = std::move(*setup);
    const auto* selected_model = result.engine_setup.selected;
    auto& engine = result.engine_setup.engine;

    if (a.model_name.empty()) {
        LOG_INFO("Engine", "No model specified, using first available: {}", selected_model->name);
    }
    result.model_name_resolved = selected_model->name;
    result.model_input_channels = std::max(1, selected_model->input_channels);
    LOG_INFO("Engine", "Using model: {} ({}x)", result.model_name_resolved, selected_model->scale_factor);
    if (!engine->scale_factor_detected()) {
        engine->set_scale_factor(selected_model->scale_factor);
    }

    result.scale = engine->get_scale_factor();
    if (log_model_ready) {
        LOG_INFO("Engine", "Model loaded successfully");
        LOG_INFO("Engine", "Scale factor: {}x", result.scale);
    }

    if (effective.recommend_tile_size) {
        config.tile_size = std::clamp(engine->get_recommended_tile_size(), config.min_tile_size, config.max_tile_size);
        LOG_INFO("Engine", "Auto-selected tile size: {}", config.tile_size);
    }

    result.eff_output =
        a.output_path.empty()
            ? derive_default_output(a.input_path, result.model_name_resolved, false, config.filename_template,
                                    config.output_scale > 0.0 ? config.output_scale : static_cast<double>(result.scale))
            : a.output_path;
    return result;
}

void infer_output_format_if_empty(upix::ProcessingConfig& config, const std::string& eff_output) {
    if (config.output_format.empty()) {
        std::string inferred = infer_format_from_extension(eff_output);
        if (!inferred.empty()) {
            config.output_format = upix::normalize_output_format(inferred);
            LOG_INFO("Config", "Auto-detected output format: {}", inferred);
        }
    }
}

struct ResolvedSingleImageSetup {
    upix::ResolvedOutputSize resolved_size;
    upix::TileConfig tile_config;
};

auto validate_and_resolve_single_image_setup(const upix::ProcessingConfig& config, int width, int height,
                                             int scale) -> std::optional<ResolvedSingleImageSetup> {
    if (!validate_processing_config(config)) {
        return std::nullopt;
    }

    const auto resolved_size_opt = resolve_output_size_or_log(width, height, scale, config);
    if (!resolved_size_opt.has_value()) {
        return std::nullopt;
    }

    return ResolvedSingleImageSetup{
        .resolved_size = resolved_size_opt.value(),
        .tile_config = make_tile_config(config),
    };
}

}  // namespace

int cmd_process(const args::Process& a) {
    install_cli_signal_handlers();

    // Machine event mode (UPIX_PROGRESS=json): must be on before the first
    // LOG_* so stdout stays a clean event stream. `=1` keeps the human path.
    if (const char* progress_env = std::getenv("UPIX_PROGRESS");
        progress_env && std::string_view(progress_env) == "json") {
        enable_machine_output();
    }

    if (a.input_path.empty()) {
        std::println(stderr, "upix: no input given — try `upix <image>` "
                             "or `upix -i <image>`");
        return 1;
    }

    const std::string& input_path = a.input_path;
    const std::string& output_path = a.output_path;
    const std::string& model_name = a.model_name;
    const std::string& models_dir = a.models_dir;
    auto effective_res = resolve_processing_config(a);
    if (!effective_res) {
        LOG_ERROR("Config", "Failed to load config '{}': {}",
                  a.config_file, effective_res.error());
        return 1;
    }
    auto effective = std::move(*effective_res);
    auto& config = effective.config;
    // Reject invalid fixed settings before delegating: the daemon must receive
    // the same valid settings that inline processing would use.
    if (!effective.recommend_tile_size && !config.auto_tile_size) {
        const auto errors = config.validate();
        if (!errors.empty()) {
            for (const auto& err : errors) LOG_ERROR("Config", "{}", err);
            return 1;
        }
    }

    // ── Device selection ────────────────────────────────────────────────────
    // Explicit CLI wins over the config file: --cpu (mutually exclusive with
    // --gpu) forces a CPU-only engine, --gpu prefers GPU, and a config file's
    // `use_gpu: false` is honored when neither flag was given — it used to be
    // parsed and then silently ignored on the single-image path. CPU-only also
    // skips daemon delegation below: the daemon is a warm GPU engine and
    // ServeRequest carries no device field, so delegating would run the work
    // on the GPU anyway.
    const bool force_cpu =
        a.use_cpu ||
        (!a.use_gpu && !a.gpu_id_explicit && !config.has_explicit_gpu_selection() &&
         !config.auto_multi_gpu && !config.use_gpu);

    // Check if input is a directory for batch processing
    bool is_dir = fs::is_directory(input_path);

    // Validate explicit GPU selection up front so out-of-range device indices
    // fail with a clear error before loading images or starting batch workers.
    int selected_single_gpu_id = config.primary_gpu_id();
    if (!force_cpu && config.has_explicit_gpu_selection()) {
        auto probe = upix::create_ncnn_engine();
        const auto devices = probe->list_devices();
        auto targets = upix::resolve_batch_gpu_targets(config, devices);
        if (!targets.has_value()) {
            LOG_ERROR("Config", "{}", targets.error());
            return 1;
        }
        selected_single_gpu_id = targets->front();
        if (!is_dir && targets->size() > 1) {
            LOG_INFO("Engine",
                     "Multiple GPUs ({} devices) requested for single-file processing; "
                     "using first valid GPU #{}",
                     targets->size(), selected_single_gpu_id);
        }
    }

    // Animated GIF / WebP inputs use the inline frame-sequence pipeline so
    // frame progress, static-format warnings, and incremental encoding run
    // directly without daemon protocol changes. Static files keep daemon
    // delegation untouched (zero I/O for PNG/JPEG/BMP/TIFF/AVIF).
    bool is_animated_single_input = false;
    if (!is_dir) {
        const std::string ext_norm = upix::normalize_output_format(
            fs::path(input_path).extension().string());
        if (ext_norm == "gif" || ext_norm == "webp") {
            if (auto probe_raw = upix::Image::load_raw(input_path); probe_raw.has_value()) {
                is_animated_single_input =
                    upix::probe_animation(ext_norm, probe_raw.value()).is_animated;
            }
        }
    }

    // ── Daemon delegation (single-file only) ────────────────────────────────
    // Try the warm daemon BEFORE reading input_bytes into CLI memory: the
    // daemon reads the file, checks the SR marker (`force`), runs inference,
    // and writes the output itself, keeping the CLI's memory near zero.
    bool daemon_running = false;
    int daemon_gpu_id = -1;
    if (!is_dir && !a.no_daemon && !force_cpu) {
        const auto st = upix::serve_daemon_status(upix::default_serve_socket_path());
        daemon_running = st.running && !st.socket_missing;
        daemon_gpu_id = st.gpu_id;
    }
    const bool daemon_supports_config = upix::serve_daemon_supports_config(
        config, is_animated_single_input, effective.recommend_tile_size,
        daemon_running, daemon_gpu_id);
    if (!is_dir && !a.no_daemon && !force_cpu && daemon_supports_config) {
        std::error_code ex_ec;
        if (fs::exists(input_path, ex_ec)) {
            const std::string out_fmt = !config.output_format.empty()
                ? config.output_format
                : (!output_path.empty() ? infer_format_from_extension(output_path)
                                        : std::string());

            upix::ServeRequestArgs req_args;
            req_args.input_path = input_path;
            req_args.output_path = output_path;
            req_args.model_name = model_name;
            req_args.output_format = out_fmt;
            req_args.quality = config.output_quality;
            req_args.png_level = config.encoder.png_level;
            req_args.webp_method = config.encoder.webp_method;
            req_args.avif_speed = config.encoder.avif_speed;
            req_args.chroma = config.encoder.jpeg_subsampling;
            req_args.avif_subsampling = config.encoder.avif_subsampling;
            req_args.avif_threads = config.encoder.avif_threads;
            req_args.webp_lossless = config.encoder.webp_lossless;
            req_args.bit_depth = (config.encoder.bit_depth != upix::BitDepth::Auto)
                ? config.encoder.bit_depth
                : config.bit_depth;
            req_args.use_gpu = !force_cpu;
            req_args.force = a.force;
            req_args.tile_size = effective.recommend_tile_size
                ? 0u
                : static_cast<uint32_t>(config.tile_size);
            req_args.tile_overlap = config.tile_overlap;

            const auto try_delegate = [&]() -> std::optional<int> {
                const auto delegate_start = std::chrono::steady_clock::now();
                auto progress_cb = [&](uint32_t completed, uint32_t total,
                                       uint32_t stage) {
                    if (stage == 0) {
                        upix::ProcessingProgress prog;
                        prog.total_tiles = static_cast<int>(total);
                        prog.completed_tiles = static_cast<int>(completed);
                        report_progress(prog, delegate_start);
                    } else if (!machine_output_enabled()) {
                        std::print(stderr, "\n");
                        std::fflush(stderr);
                        LOG_INFO("Engine", "Inference done, encoding output...");
                    }
                };
                auto outcome = upix::serve_request(
                    req_args, {}, &g_cancel_requested, progress_cb,
                    cli_cancel_stop_token());
                if (outcome.transport_fallback) {
                    return std::nullopt;
                }
                if (outcome.cancelled) {
                    LOG_WARNING("Engine", "Processing cancelled");
                    return 1;
                }
                if (!outcome.ok) {
                    LOG_ERROR("Engine", "daemon error: {}", outcome.message);
                    if (outcome.message.contains("model")) {
                        log_missing_model_hint();
                    }
                    return 1;
                }
                if (outcome.skipped) {
                    if (machine_output_enabled()) {
                        emit_json_line(format_skipped_event(input_path, "already_upscaled"));
                    }
                    LOG_INFO("Engine",
                             "Skipped (already upscaled by Upix): {}; "
                             "re-run with --reupscale to process anyway",
                             input_path);
                    return 0;
                }
                if (machine_output_enabled()) {
                    emit_json_line(format_saved_event(outcome.out_path));
                    emit_json_line(format_note_event(
                        std::format("{}x{}", outcome.width, outcome.height)));
                }
                LOG_INFO("Engine", "Output saved (via warm daemon): {}",
                         outcome.out_path);
                LOG_INFO("Engine", "Processing complete: {}x{}",
                         outcome.width, outcome.height);
                return 0;
            };

            if (upix::daemon_endpoint_present()) {
                LOG_INFO("Engine", "delegating to warm engine daemon...");
                if (auto rc = try_delegate()) {
                    return *rc;
                }
            }
            std::string spawn_err;
            LOG_INFO("Engine", "starting warm engine daemon...");
            if (upix::ensure_serve_daemon_running(
                    models_dir, args::Daemon{}.idle_timeout_s, spawn_err, {},
                    model_name, false, &g_cancel_requested)) {
                LOG_INFO("Engine", "delegating to warm engine daemon...");
                if (auto rc = try_delegate()) {
                    return *rc;
                }
            } else {
                if (g_cancel_requested.load(std::memory_order_acquire)) {
                    LOG_WARNING("Engine", "Processing cancelled");
                    return 1;
                }
                const bool missing_model = spawn_err.contains("no models found") ||
                                           spawn_err.contains("model not found") ||
                                           spawn_err.contains("model scan failed");
                if (missing_model) {
                    LOG_ERROR("Engine", "{}", spawn_err);
                    log_missing_model_hint();
                    return 1;
                }
                if (!spawn_err.empty()) {
                    LOG_WARNING("Engine",
                                "warm engine daemon failed to start ({}); "
                                "falling back to inline processing",
                                spawn_err);
                }
            }
        }
    }

    if (is_dir) {
        // No explicit output → derive a sibling `dir_<model>/`. Copy the args
        // so the const contract holds; the tag model mirrors what run_batch
        // will load (-m when given, else first available).
        args::Process batch = a;
        if (batch.output_path.empty()) {
            const std::string model = model_name.empty()
                ? first_model_name(models_dir)
                : model_name;
            batch.output_path = derive_default_output(input_path, model, true);
            LOG_INFO("Engine", "Output directory: {}", batch.output_path);
        }
        return run_batch(batch, std::move(effective));
    }

    // ── Inline single-file fallback: read bytes + SR-marker check ───────────
    std::vector<uint8_t> input_bytes;
    {
        auto raw = upix::Image::load_raw(input_path);
        if (!raw.has_value()) {
            LOG_ERROR("Engine", "Failed to load image {}: {}",
                      input_path, raw.error().message);
            return 1;
        }
        input_bytes = std::move(raw.value());
        if (!a.force) {
            const std::string target_model = !model_name.empty()
                ? model_name
                : first_model_name(models_dir);
            if (auto marker = upix::sr_marker::probe(input_bytes.data(),
                                                     input_bytes.size())) {
                if (upix::sr_marker::matches_model(*marker, target_model)) {
                    if (machine_output_enabled()) {
                        emit_json_line(format_skipped_event(input_path, "already_upscaled"));
                    }
                    LOG_INFO("Engine",
                             "Skipped (already upscaled by Upix): {} "
                             "[model={} scale={}x ts={}]; re-run with --reupscale to process anyway",
                             input_path, marker->model, marker->scale, marker->ts);
                    return 0;
                }
                LOG_INFO("Engine",
                         "Re-processing with {} (previously super-resolved with {}): {}",
                         target_model, marker->model, input_path);
            }
        }
    }

    // Single file processing continues...
    LOG_INFO("Engine", "Loading image: {}", input_path);

    const std::string input_ext = fs::path(input_path).extension().string();
    const upix::AnimationInfo anim_info = upix::probe_animation(input_ext, input_bytes);
    if (anim_info.is_animated) {
        LOG_INFO("Engine", "Animated image detected: {}x{} ({} frames, loop={})",
                 anim_info.width, anim_info.height, anim_info.frame_count, anim_info.loop_count);

        auto engine_state_opt =
            setup_single_image_engine(a, effective, force_cpu, selected_single_gpu_id, /*log_model_ready=*/false);
        if (!engine_state_opt.has_value()) {
            return 1;
        }
        auto& engine_state = *engine_state_opt;
        infer_output_format_if_empty(config, engine_state.eff_output);

        const auto resolved_setup_opt =
            validate_and_resolve_single_image_setup(config, anim_info.width, anim_info.height, engine_state.scale);
        if (!resolved_setup_opt.has_value()) {
            return 1;
        }
        const auto output_target =
            prepare_output_target(input_path, output_path, engine_state.model_name_resolved, config,
                                  resolved_setup_opt->resolved_size, std::move(engine_state.eff_output));
        if (output_target.skipped) {
            return 0;
        }
        const auto& final_output_path = output_target.final_output_path;
        const auto& sr_xmp = output_target.sr_xmp;
        const auto& out_format = output_target.out_format;
        auto& engine = engine_state.engine_setup.engine;
        const auto& tile_config = resolved_setup_opt->tile_config;
        const int model_input_channels = engine_state.model_input_channels;

        const auto process_start_time = std::chrono::steady_clock::now();
        auto anim_res = upix::upscale_animated_from_memory(
            input_ext,
            input_bytes,
            out_format,
            input_path,
            *engine,
            config,
            tile_config,
            model_input_channels,
            sr_xmp,
            [&](const upix::ProcessingProgress& progress) {
                report_progress(progress, process_start_time);
            },
            g_cancel_requested);
        if (!anim_res.has_value()) {
            LOG_ERROR("Engine", "Animated processing failed: {}", anim_res.error().message);
            return 1;
        }

        if (anim_res->wrote_static_fallback) {
            auto save_result = anim_res->static_first_frame.save(
                final_output_path, config.output_quality, sr_xmp,
                config.encoder, anim_res->metadata);
            if (!save_result.has_value()) {
                LOG_ERROR("Engine", "Failed to save output {}: {}",
                          final_output_path.string(), save_result.error().message);
                return 1;
            }
        } else {
            auto write_result = upix::detail::write_file(
                final_output_path, anim_res->encoded_bytes);
            if (!write_result.has_value()) {
                LOG_ERROR("Engine", "Failed to save output {}: {}",
                          final_output_path.string(), write_result.error().message);
                return 1;
            }
        }

        if (machine_output_enabled()) {
            emit_json_line(format_saved_event(
                final_output_path.string(), anim_res->wrote_static_fallback, anim_res->frame_count));
            emit_json_line(format_note_event(
                std::format("{}x{}", anim_res->out_width, anim_res->out_height)));
        }
        LOG_INFO("Engine", "Output saved: {}", final_output_path.string());
        LOG_INFO("Engine", "Processing complete: {}x{} ({} frames)",
                 anim_res->out_width, anim_res->out_height, anim_res->frame_count);
        return 0;
    }

    // Bytes were already read for the marker check above; decode from them
    // (same extension-based dispatch as Image::load).
    auto image_result = upix::Image::load_from_memory(input_ext, input_bytes);
    if (!image_result.has_value()) {
        LOG_ERROR("Engine", "Failed to load image: {}", image_result.error().message);
        return 1;
    }

    auto& image = image_result.value();

    // Portrait JPEGs: bake the EXIF orientation transform into the decoded
    // pixels so the upscale runs on the upright frame (mirrors the remote
    // path and the batch path). Non-JPEG / no-EXIF inputs are untouched.
    const int exif_orientation = upix::exif::parse_jpeg_exif_orientation(
        input_bytes.data(), input_bytes.size());
    if (exif_orientation != 1 &&
        upix::exif::autorotate_image(image, exif_orientation)) {
        LOG_INFO("Engine", "applied EXIF orientation {}", exif_orientation);
    }

    LOG_INFO("Engine", "Image loaded: {}x{} ({} channels)",
             image.width(), image.height(), image.channels());

    // Keep `engine_state_opt` alive for the full still branch because its
    // ModelManager owns the vector `selected_model` points into (used again by
    // GPU device-loss recovery below).
    auto engine_state_opt =
        setup_single_image_engine(a, effective, force_cpu, selected_single_gpu_id, /*log_model_ready=*/true);
    if (!engine_state_opt.has_value()) {
        return 1;
    }
    auto& engine_state = *engine_state_opt;
    const auto* selected_model = engine_state.engine_setup.selected;
    auto& engine = engine_state.engine_setup.engine;
    const std::string& model_name_resolved = engine_state.model_name_resolved;
    const int scale = engine_state.scale;
    std::string& eff_output = engine_state.eff_output;

    int input_channels_before = image.channels();
    if (!normalize_channels_for_model(image, engine_state.model_input_channels, input_path)) {
        return 1;
    }
    if (image.channels() != input_channels_before) {
        LOG_INFO("Engine", "Adjusted input channels: {} -> {}", input_channels_before, image.channels());
    }

    infer_output_format_if_empty(config, eff_output);

    // 如果启用自动调优，运行基准测试选择最优 tile size
    if (config.auto_tile_size) {
        LOG_INFO("Config", "Auto-tile enabled, benchmarking...");

        upix::TileSizeOptimizer optimizer;
        upix::ModelConstraints model_constraints;
        model_constraints.model_name = model_name_resolved;
        model_constraints.model_size_mb = selected_model->total_size / (1024 * 1024);
        model_constraints.min_tile_size = config.min_tile_size;
        model_constraints.max_tile_size = config.max_tile_size;

        config.tile_size = optimizer.find_optimal_tile_size(
            *engine, model_constraints, config,
            image.width(), image.height()
        );
        config.auto_tile_size = true;

        LOG_INFO("Config", "Optimal tile size determined: {}", config.tile_size);
    }

    const auto resolved_setup_opt =
        validate_and_resolve_single_image_setup(config, image.width(), image.height(), scale);
    if (!resolved_setup_opt.has_value()) {
        return 1;
    }
    const auto& tile_config = resolved_setup_opt->tile_config;
    const auto& resolved_size = resolved_setup_opt->resolved_size;

    // 64-bit math, then range-check BEFORE the narrowing cast (same rule as the
    // batch path): an overflowed int would size the output Image from a bogus
    // value instead of failing loudly.
    const int64_t neural_scale = config.double_upscale
        ? static_cast<int64_t>(scale) * scale
        : static_cast<int64_t>(scale);
    const int64_t out_w64 = static_cast<int64_t>(image.width()) * neural_scale;
    const int64_t out_h64 = static_cast<int64_t>(image.height()) * neural_scale;
    const uint64_t bytes_per_pixel =
        static_cast<uint64_t>(std::max(1, image.channels())) *
        static_cast<uint64_t>(
            (image.is_16bit() || config.encoder.bit_depth == upix::BitDepth::Bit16) ? 2 : 1);
    const bool size_overflow =
        out_w64 > 0 && out_h64 > 0 &&
        static_cast<uint64_t>(out_w64) >
            std::numeric_limits<size_t>::max() /
                (static_cast<uint64_t>(out_h64) * bytes_per_pixel);
    if (out_w64 <= 0 || out_h64 <= 0 ||
        out_w64 > std::numeric_limits<int>::max() ||
        out_h64 > std::numeric_limits<int>::max() || size_overflow) {
        LOG_ERROR("Engine", "Upscaled output out of range: {}x{} at {}x",
                  image.width(), image.height(), scale);
        return 1;
    }
    const int native_width = static_cast<int>(out_w64);
    const int native_height = static_cast<int>(out_h64);
    const int out_width = resolved_size.width;
    const int out_height = resolved_size.height;

    // Output path + SR marker are needed before processing now: streaming
    // formats embed the marker while the bands arrive.
    const auto output_target = prepare_output_target(
        input_path, output_path, model_name_resolved, config, resolved_size,
        std::move(eff_output));
    if (output_target.skipped) {
        return 0;
    }
    const auto& final_output_path = output_target.final_output_path;
    const auto& sr_xmp = output_target.sr_xmp;
    const auto& resolved_out_format = output_target.out_format;
    const bool use_u16_pipeline =
        image.is_16bit() ||
        (config.encoder.bit_depth == upix::BitDepth::Bit16 &&
         upix::format_supports_16bit(resolved_out_format));

    // Line-encodable formats stream when output stays at native model scale:
    // 8-bit fast path streams PNG/JPEG; 16-bit pipeline streams PNG (bit_depth=16)
    // unless explicit 8-bit downconversion was requested. Finalized bands go
    // straight from the tile pipeline into the encoder, so no whole-frame output
    // buffer is allocated. When post-upscale resizing or non-streaming formats
    // (such as TIFF/WebP/AVIF) are active, inference writes to a whole-frame
    // buffer before encoding.
    auto open_stream_encoder = [&]() -> std::unique_ptr<upix::StreamingImageEncoder> {
        if (resolved_size.needs_resize) {
            return nullptr;
        }
        if (config.encoder.bit_depth == upix::BitDepth::Bit16 &&
            !upix::format_supports_16bit(resolved_out_format)) {
            return nullptr;  // let Image::save emit the unsupported-format warning
        }
        if (use_u16_pipeline) {
            if (config.encoder.bit_depth == upix::BitDepth::Bit8 || resolved_out_format != "png") {
                return nullptr;
            }
            return upix::StreamingImageEncoder::open(
                final_output_path, resolved_out_format, native_width, native_height,
                image.channels(), config.output_quality, sr_xmp, config.encoder,
                image.metadata(), /*bit_depth=*/16);
        }
        if (resolved_out_format != "png" && resolved_out_format != "jpg" &&
            resolved_out_format != "jpeg") {
            return nullptr;
        }
        return upix::StreamingImageEncoder::open(
            final_output_path, resolved_out_format, native_width, native_height,
            image.channels(), config.output_quality, sr_xmp, config.encoder,
            image.metadata());
    };

    // GPU device-loss recovery (phenotype A): a transient-marked inference
    // failure triggers an engine rebuild + full re-inference. A stall
    // (phenotype B, submit_stalled) is final — and the engine must be LEAKED
    // (release()) because the abandoned submit thread is pinned inside the
    // old context; destroying it is use-after-free. The leaked engine keeps
    // g_engines_alive > 0, so every later deep-idle release refuses for this
    // process — the accepted cost of a clean exit.
    const int gpu_retry_budget =
        engine->current_device() == upix::DeviceType::GPU_VULKAN
            ? upix::gpu_retry_budget_from_env() : 0;
    bool processed_ok = false;
    upix::TileProcessorError last_error{1, "processing did not run"};

    LOG_INFO("Engine", "Processing image with tile_size={} overlap={} batch_size={}...",
             config.tile_size, config.tile_overlap, config.batch_size);

    bool enable_progress_log_single = false;
    if (const char* progress_env = std::getenv("UPIX_PROGRESS")) {
        enable_progress_log_single = std::string(progress_env) == "1";
    }

    auto process_start_time = std::chrono::steady_clock::now();

    for (int attempt = 0;; ++attempt) {
        auto stream_encoder = open_stream_encoder();
        const bool streaming = stream_encoder != nullptr;
        upix::Image output_image;
        if (!streaming) {
            output_image = upix::Image(
                native_width, native_height, image.channels(),
                use_u16_pipeline ? 16 : 8);
        }
        auto progress_cb = [&](const upix::ProcessingProgress& progress) {
            // Human: always print progress to stderr with ETA.
            // Machine: one JSON event per update on stdout.
            report_progress(progress, process_start_time);
            if (enable_progress_log_single && progress.total_tiles > 0) {
                float pct = progress.percentage();
                if (progress.completed_tiles % 10 == 0 ||
                    progress.completed_tiles == progress.total_tiles) {
                    LOG_INFO("Engine", "Progress: {}/{} tiles ({:.0f}%)",
                             progress.completed_tiles, progress.total_tiles, pct);
                }
            }
        };
        upix::TileProcessor processor;
        std::expected<void, upix::TileProcessorError> process_result;
        if (use_u16_pipeline) {
            upix::RowBandSinkU16 row_band_sink;
            if (streaming) {
                row_band_sink = [enc = stream_encoder.get()](int y0, int rows, const uint16_t* data) {
                    enc->write_rows_u16(y0, rows, data);  // noexcept: poisons on failure
                };
            }
            process_result = processor.process_image_u16_multipass(
                image, output_image,
                *engine, tile_config,
                config.double_upscale,
                progress_cb,
                g_cancel_requested,
                std::move(row_band_sink)
            );
        } else {
            upix::RowBandSink row_band_sink;
            if (streaming) {
                row_band_sink = [enc = stream_encoder.get()](int y0, int rows, const uint8_t* data) {
                    enc->write_rows(y0, rows, data);  // noexcept: poisons on failure
                };
            }
            process_result = processor.process_image_u8_multipass(
                image.data(), streaming ? nullptr : output_image.data(),
                image.width(), image.height(), image.channels(),
                *engine, tile_config,
                config.double_upscale,
                progress_cb,
                g_cancel_requested,
                /*enable_alpha_bicubic=*/true,
                std::move(row_band_sink)
            );
        }

        if (process_result.has_value()) {
            LOG_INFO("Engine", "Inference done, encoding and saving output...");
            if (streaming) {
                auto finish_result = stream_encoder->finish();
                stream_encoder.reset();
                if (!finish_result.has_value()) {
                    LOG_ERROR("Engine", "Failed to save output {}: {}",
                              final_output_path.string(), finish_result.error().message);
                    return 1;
                }
            } else {
                if (resolved_size.needs_resize) {
                    LOG_INFO("Engine", "Resizing output from {}x{} to {}x{} ({})",
                             native_width, native_height, out_width, out_height,
                             config.resize_filter.empty() ? "lanczos" : config.resize_filter);
                    auto resized = upix::resize_image(
                        output_image, out_width, out_height,
                        upix::parse_resize_filter(config.resize_filter));
                    if (!resized.has_value()) {
                        LOG_ERROR("Engine", "Post-upscale resize failed: {}",
                                  resized.error().message);
                        return 1;
                    }
                    output_image = std::move(resized.value());
                }
                auto save_result = output_image.save(
                    final_output_path, config.output_quality, sr_xmp,
                    config.encoder, image.metadata());
                if (!save_result.has_value()) {
                    LOG_ERROR("Engine", "Failed to save output {}: {}",
                              final_output_path.string(), save_result.error().message);
                    return 1;
                }
            }
            processed_ok = true;
            break;
        }

        const bool stalled = is_stalled_gpu_failure(process_result.error());
        if (stalled) {
            // The submit watchdog abandoned the u8 submit thread: it stays
            // pinned inside submit_and_wait on this engine's context. LEAK
            // the engine (documented in core/gpu_retry.hpp) — its destructor
            // would free Vulkan state the detached thread still references.
            (void)engine.release();
            last_error = process_result.error();
            break;
        }
        if (!is_retryable_gpu_failure(process_result.error()) ||
            attempt >= gpu_retry_budget || g_cancel_requested.load()) {
            last_error = process_result.error();
            break;
        }

        LOG_WARNING("Engine",
                    "GPU device-loss recovery: inference failed with a "
                    "transient Vulkan error ({}); attempt {}/{} — rebuilding "
                    "the engine and re-running from scratch",
                    process_result.error().message, attempt + 1, gpu_retry_budget);
        engine.reset();  // last engine gone → the stack release guard passes
        if (!upix::deep_idle_force_release_gpu()) {
            LOG_WARNING("Engine", "GPU stack release refused; giving up on this image");
            last_error = process_result.error();
            break;
        }
        auto rebuilt = upix::initialize_engine(upix::SetupDevice::GPU, selected_single_gpu_id);
        if (!rebuilt.has_value()) {
            LOG_WARNING("Engine", "GPU engine rebuild failed ({}); giving up on this image",
                        rebuilt.error());
            last_error = process_result.error();
            break;
        }
        engine = std::move(rebuilt.value());
        auto load_result = engine->load_model(selected_model->param_path.string(),
                                              selected_model->bin_path.string());
        if (!load_result.has_value()) {
            LOG_ERROR("Engine", "Failed to load model into the rebuilt engine: {}",
                      load_result.error().message);
            last_error = process_result.error();
            break;
        }
        if (!engine->scale_factor_detected()) {
            engine->set_scale_factor(selected_model->scale_factor);
        }
    }

    if (!processed_ok) {
        LOG_ERROR("Engine", "Processing failed: {}", last_error.message);
        return 1;  // a staged streaming file is removed by the encoder destructor
    }

    if (machine_output_enabled()) {
        emit_json_line(format_saved_event(final_output_path.string()));
        emit_json_line(format_note_event(std::format("{}x{}", out_width, out_height)));
    }
    LOG_INFO("Engine", "Output saved: {}", final_output_path.string());
    LOG_INFO("Engine", "Processing complete: {}x{}", out_width, out_height);
    return 0;
}

int cmd_list_gpus(bool json) {
    const bool env_json = [] {
        if (const char* progress_env = std::getenv("UPIX_PROGRESS");
            progress_env != nullptr && std::string_view(progress_env) == "json") {
            return true;
        }
        return false;
    }();
    if (json || env_json) {
        enable_machine_output();
    }
    auto engine = upix::create_ncnn_engine();
    const auto devices = engine->list_devices();
    if (json || machine_output_enabled()) {
        emit_json_line(format_gpu_list_json(devices));
        return 0;
    }
    bool found = false;
    for (const auto& d : devices) {
        if (d.type == upix::DeviceType::GPU_VULKAN) {
            std::println("{}: {}", d.device_index, d.name);
            found = true;
        }
    }
    if (!found) {
        std::println("No Vulkan GPUs found.");
    }
    return 0;
}
