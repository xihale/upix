// The batch pipeline — see batch.hpp. Body lifted verbatim from the former
// cli/src/process_batch.cpp (same scheduling, same guards, same log wording);
// only the three seams differ (callbacks / cancel atomic / no CLI args).
#include "core/batch.hpp"
#include "core/batch_internal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <expected>

#include "utils/animated_image.hpp"
#include "utils/codec_threads.hpp"
#include "utils/exif.hpp"
#include "utils/image.hpp"
#include "utils/image_internal.hpp"
#include "utils/logger.hpp"
#include "utils/sr_marker.hpp"
#include "core/animated_upscale.hpp"
#include "core/band_geometry.hpp"
#include "core/bicubic_rows.hpp"
#include "core/engine.hpp"
#include "core/engine_pool.hpp"
#include "core/gpu_retry.hpp"
#include "core/model_manager.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/tile_processor.hpp"

namespace fs = std::filesystem;

namespace upix {
namespace detail {

auto sniff_image_dimensions(const fs::path& path)
    -> std::pair<uint32_t, uint32_t> {
    if (auto dims = Image::probe_dimensions(path, /*allow_full_decode=*/false)) {
        return {static_cast<uint32_t>(dims->first),
                static_cast<uint32_t>(dims->second)};
    }
    return {0, 0};
}

void sort_tasks_largest_first(
    std::vector<std::pair<std::string, std::string>>& tasks) {
    if (tasks.size() <= 1) {
        return;
    }
    struct TaskSortKey {
        std::uintmax_t size;
        size_t index;
    };
    std::vector<TaskSortKey> keys;
    keys.reserve(tasks.size());
    for (size_t i = 0; i < tasks.size(); ++i) {
        std::error_code ec;
        const auto sz = fs::file_size(tasks[i].first, ec);
        keys.push_back({ec ? std::uintmax_t{0} : sz, i});
    }
    std::sort(keys.begin(), keys.end(),
              [&tasks](const TaskSortKey& a, const TaskSortKey& b) {
                  if (a.size != b.size) {
                      return a.size > b.size;
                  }
                  return tasks[a.index].first > tasks[b.index].first;
              });
    std::vector<std::pair<std::string, std::string>> sorted;
    sorted.reserve(tasks.size());
    for (const auto& k : keys) {
        sorted.push_back(std::move(tasks[k.index]));
    }
    tasks = std::move(sorted);
}

auto BatchRunner::claim_unique_output_path(const fs::path& path) const -> fs::path {
    std::lock_guard<std::mutex> lock(out_path_mtx);
    auto is_available = [&](const fs::path& candidate) -> bool {
        const std::string key = candidate.string();
        if (claimed_out_paths.contains(key)) {
            return false;
        }
        std::error_code ec;
        return !fs::exists(candidate, ec);
    };
    if (is_available(path)) {
        claimed_out_paths.insert(path.string());
        return path;
    }
    const fs::path dir = path.parent_path();
    const std::string stem = path.stem().string();
    const std::string ext = path.extension().string();
    for (int n = 2; n < 100000; ++n) {
        fs::path candidate = dir / (stem + "_" + std::to_string(n) + ext);
        if (is_available(candidate)) {
            claimed_out_paths.insert(candidate.string());
            return candidate;
        }
    }
    claimed_out_paths.insert(path.string());
    return path;
}

struct ResolvedTemplatePath {
    fs::path path;
    std::string formatted_stem;
};

auto resolve_template_output_path(const fs::path& in_path,
                                  const fs::path& base_out,
                                  const ProcessingConfig& config,
                                  const std::string& model_name,
                                  int model_scale_factor) -> ResolvedTemplatePath {
    const int safe_model_scale = std::max(1, model_scale_factor);
    double eff_scale = config.output_scale > 0.0
        ? config.output_scale
        : static_cast<double>(config.double_upscale
                                  ? static_cast<int64_t>(safe_model_scale) * safe_model_scale
                                  : safe_model_scale);
    int out_w = 0;
    int out_h = 0;
    const bool needs_dim_resolve =
        template_uses_dimensions(config.filename_template) ||
        config.double_upscale ||
        config.has_custom_output_size();
    if (needs_dim_resolve) {
        if (auto dims = Image::probe_dimensions(in_path, /*allow_full_decode=*/false)) {
            if (auto res = resolve_output_dimensions(
                    dims->first, dims->second, safe_model_scale, config)) {
                out_w = res->width;
                out_h = res->height;
                eff_scale = res->effective_scale;
            }
        }
    }
    const std::string formatted = format_output_filename(
        config.filename_template,
        FilenameTemplateContext{
            .stem = in_path.stem().string(),
            .model = model_name,
            .scale = eff_scale,
            .width = out_w,
            .height = out_h,
        });
    return {
        .path = base_out.parent_path() / (formatted + base_out.extension().string()),
        .formatted_stem = formatted,
    };
}

auto BatchRunner::prepare_task(const std::string& in_path,
                               const std::string& out_path) -> PrepareOutcome {
    if (is_cancelled()) {
        return {PrepareStatus::Failed, std::nullopt};
    }

    fs::path effective_out = overwrite_original
        ? fs::path(in_path)
        : resolve_output_path(fs::path(out_path), config);
    std::string template_stem;

    if (!overwrite_original && !config.filename_template.empty()) {
        auto resolved = resolve_template_output_path(
            fs::path(in_path), effective_out, config, model_name_used, model_scale_factor);
        effective_out = std::move(resolved.path);
        template_stem = std::move(resolved.formatted_stem);
    }

    if (!overwrite_original) {
        if (overwrite_policy == OverwritePolicy::Skip) {
            std::error_code ex_ec;
            if (fs::exists(effective_out, ex_ec) && !ex_ec) {
                skip_count.fetch_add(1);
                skip_output_exists_count.fetch_add(1);
                LOG_INFO("Task",
                         "Skipped (output already exists): {} -> {}",
                         in_path, effective_out.string());
                if (callbacks.on_skipped) callbacks.on_skipped(in_path, SkipReason::OutputExists);
                return {PrepareStatus::Skipped, std::nullopt};
            }
        } else if (overwrite_policy == OverwritePolicy::Rename) {
            effective_out = claim_unique_output_path(effective_out);
        }
    }

    // Read once: the SR-marker check needs the raw bytes and the
    // decode below reuses them (same extension-based dispatch as
    // Image::load).
    auto raw = Image::load_raw(in_path);
    if (!raw.has_value()) {
        LOG_ERROR("Task", "Failed to load image: {}", in_path);
        if (callbacks.on_error) callbacks.on_error(in_path, raw.error().message);
        return {PrepareStatus::Failed, std::nullopt};
    }
    if (!force) {
        if (auto marker = sr_marker::probe(raw.value().data(),
                                           raw.value().size())) {
            if (sr_marker::matches_model(*marker, model_name_used)) {
                skip_count.fetch_add(1);
                skip_sr_marker_count.fetch_add(1);
                LOG_INFO("Task",
                         "Skipped (already super-resolved by this tool): {} "
                         "[model={} scale={}x ts={}]; --force re-processes",
                         in_path, marker->model, marker->scale, marker->ts);
                if (callbacks.on_skipped) callbacks.on_skipped(in_path, SkipReason::AlreadySuperResolved);
                return {PrepareStatus::Skipped, std::nullopt};
            }
            LOG_INFO("Task",
                     "Re-processing with {} (previously super-resolved with {}): {}",
                     model_name_used, marker->model, in_path);
        }
    }
    const std::string in_ext = fs::path(in_path).extension().string();
    const AnimationInfo anim_info = probe_animation(in_ext, raw.value());
    if (anim_info.is_animated) {
        PreparedTask prepared;
        prepared.in_path = in_path;
        prepared.out_path = effective_out.string();
        prepared.is_animated = true;
        prepared.animated_input_format = in_ext;
        prepared.animated_raw_bytes = std::move(raw.value());
        prepared.width = anim_info.width;
        prepared.height = anim_info.height;
        prepared.channels = anim_info.has_alpha ? 4 : 3;
        prepared.pixel_bytes = prepared.animated_raw_bytes.size();
        return {PrepareStatus::Ok, std::move(prepared)};
    }

    auto img_res = Image::load_from_memory(in_ext, raw.value());
    if (!img_res.has_value()) {
        LOG_ERROR("Task", "Failed to load image: {}", in_path);
        if (callbacks.on_error) callbacks.on_error(in_path, img_res.error().message);
        return {PrepareStatus::Failed, std::nullopt};
    }

    PreparedTask prepared;
    prepared.in_path = in_path;
    prepared.out_path = effective_out.string();
    prepared.template_stem = std::move(template_stem);
    prepared.input_image = std::move(img_res.value());

    // Portrait JPEGs: bake the EXIF orientation in right after
    // decode (same rule as the single-image and remote paths).
    const int exif_orientation = exif::parse_jpeg_exif_orientation(
        raw.value().data(), raw.value().size());
    if (exif_orientation != 1 &&
        exif::autorotate_image(prepared.input_image, exif_orientation)) {
        LOG_INFO("Task", "applied EXIF orientation {} for {}",
                 exif_orientation, in_path);
    }

    if (!normalize_image_channels(prepared.input_image,
                                  model_input_channels, in_path)) {
        if (callbacks.on_error) callbacks.on_error(in_path, "incompatible image channels");
        return {PrepareStatus::Failed, std::nullopt};
    }

    prepared.width = prepared.input_image.width();
    prepared.height = prepared.input_image.height();
    prepared.channels = prepared.input_image.channels();
    prepared.pixel_bytes = prepared.input_image.size();

    return {PrepareStatus::Ok, std::move(prepared)};
}

namespace {

struct ResolvedTaskOutput {
    ResolvedOutputSize resolved_size{};
    fs::path resolved_final_path;
    std::string resolved_out_format;
    bool use_u16_pipeline = false;
    int native_width = 0;
    int native_height = 0;
    int effective_marker_scale = 1;
};

struct TaskOutputSink {
    std::unique_ptr<StreamingImageEncoder> stream_encoder;
    fs::path stream_final_path;
    Image output_image;
};

auto resolve_task_output(const BatchRunner& runner, PreparedTask& prepared,
                         int scale_factor) -> std::expected<ResolvedTaskOutput, std::string> {
    // 64-bit math, then range-check BEFORE the narrowing cast: an
    // overflowed int would make Image() allocate a bogus (often
    // negative -> huge) buffer, and the byte product must still fit a
    // size_t. The bound is the int payload the rest of the pipeline
    // (TileConfig/Image/ServeResponse) carries — not a memory policy,
    // so previously-working large inputs keep working.
    const auto resolved_res = resolve_output_dimensions(prepared.width, prepared.height, scale_factor, runner.config);
    if (!resolved_res.has_value()) {
        LOG_ERROR("Task", "Invalid output dimensions for {}: {}",
                  prepared.in_path, resolved_res.error());
        if (runner.callbacks.on_error) {
            runner.callbacks.on_error(prepared.in_path, resolved_res.error());
        }
        return std::unexpected(resolved_res.error());
    }
    const ResolvedOutputSize resolved_size = resolved_res.value();

    // Refresh templated output path with exact post-EXIF resolved dimensions
    // and effective scale so rotated JPEGs or formats without header-only
    // probing still get exact target tokens in the filename.
    if (!runner.overwrite_original && !runner.config.filename_template.empty() &&
        (template_uses_dimensions(runner.config.filename_template) || runner.config.double_upscale ||
         runner.config.has_custom_output_size())) {
        const fs::path current_out(prepared.out_path);
        const std::string formatted = format_output_filename(runner.config.filename_template,
                                                             FilenameTemplateContext{
                                                                 .stem = fs::path(prepared.in_path).stem().string(),
                                                                 .model = runner.model_name_used,
                                                                 .scale = resolved_size.effective_scale,
                                                                 .width = resolved_size.width,
                                                                 .height = resolved_size.height,
                                                             });
        if (formatted != prepared.template_stem) {
            fs::path refreshed = current_out.parent_path() /
                                 (formatted + current_out.extension().string());
            if (refreshed != current_out) {
                if (runner.overwrite_policy == OverwritePolicy::Rename) {
                    refreshed = runner.claim_unique_output_path(refreshed);
                }
                prepared.out_path = refreshed.string();
            }
            prepared.template_stem = formatted;
        }
    }

    const fs::path out_path_obj(prepared.out_path);
    const fs::path resolved_final_path =
        runner.overwrite_original ? fs::path(prepared.in_path) : resolve_output_path(out_path_obj, runner.config);
    const std::string resolved_out_format =
        infer_format_from_extension(resolved_final_path.string());
    const bool use_u16_pipeline =
        prepared.input_image.is_16bit() ||
        (runner.config.encoder.bit_depth == BitDepth::Bit16 && format_supports_16bit(resolved_out_format));

    const int64_t neural_scale = runner.config.double_upscale ? static_cast<int64_t>(scale_factor) * scale_factor
                                                              : static_cast<int64_t>(scale_factor);
    const int64_t out_w64 = static_cast<int64_t>(prepared.width) * neural_scale;
    const int64_t out_h64 = static_cast<int64_t>(prepared.height) * neural_scale;
    const uint64_t bytes_per_pixel =
        static_cast<uint64_t>(std::max(1, prepared.channels)) *
        static_cast<uint64_t>(use_u16_pipeline ? 2 : 1);
    const bool size_overflow =
        out_w64 > 0 && out_h64 > 0 &&
        static_cast<uint64_t>(out_w64) >
            std::numeric_limits<size_t>::max() /
                (static_cast<uint64_t>(out_h64) * bytes_per_pixel);
    if (out_w64 <= 0 || out_h64 <= 0 ||
        out_w64 > std::numeric_limits<int>::max() ||
        out_h64 > std::numeric_limits<int>::max() || size_overflow) {
        LOG_ERROR("Task", "Upscaled output out of range: {}x{} at {}x",
                  prepared.width, prepared.height, scale_factor);
        if (runner.callbacks.on_error) {
            runner.callbacks.on_error(prepared.in_path, "upscaled output dimensions out of range");
        }
        return std::unexpected(std::string("upscaled output dimensions out of range"));
    }

    return ResolvedTaskOutput{
        .resolved_size = resolved_size,
        .resolved_final_path = resolved_final_path,
        .resolved_out_format = resolved_out_format,
        .use_u16_pipeline = use_u16_pipeline,
        .native_width = static_cast<int>(out_w64),
        .native_height = static_cast<int>(out_h64),
        .effective_marker_scale = std::max(1, static_cast<int>(std::lround(resolved_size.effective_scale))),
    };
}

auto prepare_task_output_sink(const BatchRunner& runner, const PreparedTask& prepared,
                              const ResolvedTaskOutput& resolved) -> std::expected<TaskOutputSink, std::string> {
    // Line-encodable formats stream when output stays at native model scale:
    // the 8-bit fast path streams every StreamingImageEncoder-supported format
    // (PNG/JPEG/TIFF/BMP); the 16-bit pipeline streams PNG (bit_depth=16)
    // unless explicit 8-bit downconversion was requested. The final output path
    // is resolved and the backup taken BEFORE inference, the StreamingImageEncoder
    // opens on it, and finalized bands go straight from the tile pipeline into
    // the encoder — no whole-frame output buffer is allocated. When
    // post-upscale resizing or unsupported formats are active, inference writes
    // to a whole-frame buffer before encoding.
    TaskOutputSink sink;
    const bool suppress_stream_for_warning =
        runner.config.encoder.bit_depth == BitDepth::Bit16 && !format_supports_16bit(resolved.resolved_out_format);
    const bool can_stream_u16 = resolved.use_u16_pipeline &&
                                runner.config.encoder.bit_depth != BitDepth::Bit8 &&
                                resolved.resolved_out_format == "png";
    const bool can_stream_u8 = !resolved.use_u16_pipeline &&
                               StreamingImageEncoder::supports_format(resolved.resolved_out_format);
    if (!resolved.resolved_size.needs_resize && !suppress_stream_for_warning && (can_stream_u16 || can_stream_u8)) {
        // Backup BEFORE the encoder opens: with overwrite_original the
        // final path IS the input path and the encoder writes it directly,
        // so the original must already be safe when the first band lands.
        if (runner.overwrite_original && runner.backup_original) {
            std::string backup_err;
            if (!backup_original_once(prepared.in_path, backup_err)) {
                LOG_ERROR("Task", "Failed to backup original before overwrite: {}", backup_err);
                if (runner.callbacks.on_error) {
                    runner.callbacks.on_error(prepared.in_path, backup_err);
                }
                return std::unexpected(std::move(backup_err));
            }
        }
        if (!resolved.resolved_final_path.parent_path().empty()) {
            std::error_code mk_ec;
            fs::create_directories(resolved.resolved_final_path.parent_path(), mk_ec);
            if (mk_ec) {
                LOG_ERROR("Task", "Cannot create output directory {}: {}",
                          resolved.resolved_final_path.parent_path().string(), mk_ec.message());
                if (runner.callbacks.on_error) {
                    runner.callbacks.on_error(prepared.in_path, mk_ec.message());
                }
                return std::unexpected(mk_ec.message());
            }
        }
        // SR marker embeds while the bands arrive (same as the single-image
        // path); the whole-frame path rebuilds it at save time.
        const auto sr_xmp = sr_marker::build_xmp(runner.model_name_used, resolved.effective_marker_scale,
                                                 static_cast<int64_t>(std::time(nullptr)));
        sink.stream_encoder = StreamingImageEncoder::open(
            resolved.resolved_final_path, resolved.resolved_out_format, resolved.native_width,
            resolved.native_height, prepared.channels, runner.config.output_quality, sr_xmp, runner.config.encoder,
            prepared.input_image.metadata(), can_stream_u16 ? 16 : 8);
        if (sink.stream_encoder) {
            sink.stream_final_path = resolved.resolved_final_path;
        }
    }

    if (!sink.stream_encoder) {
        sink.output_image =
            Image(resolved.native_width, resolved.native_height, prepared.channels, resolved.use_u16_pipeline ? 16 : 8);
    }

    return sink;
}

auto make_u8_queue_tile_config(const ProcessingConfig& config, const Engine& eng,
                               std::optional<int> tile_size_override = std::nullopt) -> TileConfig {
    TileConfig tile_config;
    const int effective_tile_size =
        (tile_size_override.has_value() && *tile_size_override > 0) ? *tile_size_override : config.tile_size;
    tile_config.tile_size = std::max(1, effective_tile_size);
    tile_config.overlap = std::clamp(config.tile_overlap, 0, tile_config.tile_size - 1);
    tile_config.batch_size = std::max(1, config.batch_size);
    if (eng.current_device() == DeviceType::GPU_VULKAN && tile_config.batch_size == 1) {
        tile_config.batch_size = 2;
    }
    tile_config.tta_mode = config.tta_mode;
    return tile_config;
}

auto make_tile_progress_callback(std::chrono::steady_clock::time_point start_time,
                                 const std::function<void(const ProcessingProgress&, int)>& on_progress)
    -> std::function<void(const ProcessingProgress&)> {
    if (!on_progress) {
        return {};
    }
    return [start_time, &on_progress](const ProcessingProgress& prog) {
        long long eta = 0;
        if (prog.completed_tiles > 0 && prog.total_tiles > prog.completed_tiles) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
            if (elapsed > 0.1) {
                const double tiles_per_sec = static_cast<double>(prog.completed_tiles) / elapsed;
                eta = std::llround(static_cast<double>(prog.total_tiles - prog.completed_tiles) / tiles_per_sec);
                eta = std::clamp<long long>(eta, 0, std::numeric_limits<int>::max());
            }
        }
        on_progress(prog, static_cast<int>(eta));
    };
}

auto assemble_processed_task(PreparedTask& prepared, const ResolvedOutputSize& resolved_size,
                             int effective_marker_scale, TaskOutputSink&& output_sink) -> ProcessedTask {
    ProcessedTask processed;
    processed.in_path = prepared.in_path;
    processed.out_path = prepared.out_path;
    processed.task_index = prepared.task_index;
    processed.out_width = resolved_size.width;
    processed.out_height = resolved_size.height;
    processed.channels = prepared.channels;
    processed.scale = effective_marker_scale;
    processed.needs_resize = resolved_size.needs_resize;
    if (output_sink.stream_encoder) {
        processed.pixel_bytes = 0; // no whole-frame buffer held (queue byte caps)
        processed.final_out_path = output_sink.stream_final_path.string();
        processed.stream_encoder = std::move(output_sink.stream_encoder);
    } else {
        processed.pixel_bytes = output_sink.output_image.size();
        processed.output_image = std::move(output_sink.output_image);
        processed.metadata = std::move(prepared.input_image.metadata());
    }
    return processed;
}

} // namespace

auto BatchRunner::infer_prepared_task(PreparedTask&& prepared, Engine& eng, InferenceFailure* failure,
                                      std::optional<int> tile_size_override) const -> std::optional<ProcessedTask> {
    if (failure != nullptr) {
        *failure = InferenceFailure{};
    }
    if (callbacks.on_current) {
        callbacks.on_current(fs::path(prepared.in_path).filename().string());
    }

    ProcessingConfig local_config = config;
    if (tile_size_override.has_value() && *tile_size_override > 0) {
        local_config.tile_size = *tile_size_override;
    }

    if (local_config.auto_tile_size) {
        LOG_INFO("Task", "Auto-tile for {}", prepared.in_path);
        TileSizeOptimizer optimizer;
        ModelConstraints mc;
        mc.model_name = model_name_used;
        mc.model_size_mb = model_total_size / (1024 * 1024);
        mc.min_tile_size = local_config.min_tile_size;
        mc.max_tile_size = local_config.max_tile_size;

        local_config.tile_size =
            optimizer.find_optimal_tile_size(eng, mc, local_config, prepared.width, prepared.height);
        local_config.auto_tile_size = true;
        LOG_INFO("Task", "Optimal tile size: {}", local_config.tile_size);
    }

    TileConfig tile_config;
    tile_config.tile_size = local_config.tile_size;
    tile_config.overlap = local_config.tile_overlap;
    tile_config.batch_size = local_config.batch_size;
    tile_config.tta_mode = local_config.tta_mode;

    const int scale_factor = eng.get_scale_factor();
    auto resolved_output = resolve_task_output(*this, prepared, scale_factor);
    if (!resolved_output.has_value()) {
        return std::nullopt;
    }
    const ResolvedTaskOutput& resolved = resolved_output.value();

    if (prepared.is_animated) {
        const auto sr_xmp = sr_marker::build_xmp(model_name_used, resolved.effective_marker_scale,
                                                 static_cast<int64_t>(std::time(nullptr)));

        auto anim_res = upscale_animated_from_memory(
            prepared.animated_input_format, prepared.animated_raw_bytes, resolved.resolved_out_format, prepared.in_path,
            eng, local_config, tile_config, model_input_channels, sr_xmp,
            [&](const ProcessingProgress& prog) {
                if (!callbacks.on_progress) return;
                long long eta = 0;
                if (prog.completed_tiles > 0 && prog.total_tiles > prog.completed_tiles) {
                    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - batch_start_time).count();
                    eta = secs * (static_cast<long long>(prog.total_tiles) -
                                  static_cast<long long>(prog.completed_tiles)) /
                          static_cast<long long>(prog.completed_tiles);
                }
                callbacks.on_progress(prog, static_cast<int>(eta));
            },
            cancel,
            /*max_total_pixels=*/0, stop_token);
        if (!anim_res.has_value()) {
            const bool retryable = anim_res.error().transient_gpu;
            const bool stalled = anim_res.error().submit_stalled;
            const bool defer_error_callback = (failure != nullptr && retryable);
            if (is_cancelled()) {
                LOG_WARNING("Task", "Processing cancelled by signal");
            } else if (callbacks.on_error && !defer_error_callback) {
                callbacks.on_error(prepared.in_path, anim_res.error().message);
            }
            LOG_ERROR("Task", "Animated processing failed: {}", anim_res.error().message);
            if (failure != nullptr) {
                failure->retryable = retryable;
                failure->stalled = stalled;
                failure->message = anim_res.error().message;
            }
            return std::nullopt;
        }

        ProcessedTask processed;
        processed.in_path = prepared.in_path;
        processed.out_path = prepared.out_path;
        processed.task_index = prepared.task_index;
        processed.out_width = anim_res->out_width;
        processed.out_height = anim_res->out_height;
        processed.channels = anim_res->channels;
        processed.scale = anim_res->effective_marker_scale;
        processed.wrote_static_fallback = anim_res->wrote_static_fallback;
        processed.frame_count = anim_res->frame_count;
        if (anim_res->wrote_static_fallback) {
            processed.pixel_bytes = anim_res->static_first_frame.size();
            processed.output_image = std::move(anim_res->static_first_frame);
            processed.metadata = std::move(anim_res->metadata);
        } else {
            processed.has_pre_encoded = true;
            processed.pixel_bytes = anim_res->encoded_bytes.size();
            processed.pre_encoded_bytes = std::move(anim_res->encoded_bytes);
        }
        return processed;
    }

    auto sink_res = prepare_task_output_sink(*this, prepared, resolved);
    if (!sink_res.has_value()) {
        return std::nullopt;
    }
    TaskOutputSink output_sink = std::move(sink_res.value());

    const auto image_start_time = std::chrono::steady_clock::now();
    auto progress_cb = make_tile_progress_callback(image_start_time, callbacks.on_progress);

    TileProcessor processor;
    std::expected<void, TileProcessorError> result;
    if (resolved.use_u16_pipeline) {
        upix::RowBandSinkU16 row_band_sink;
        if (output_sink.stream_encoder) {
            row_band_sink = [enc = output_sink.stream_encoder.get()](int y0, int rows, const uint16_t* data) {
                enc->write_rows_u16(y0, rows, data);  // noexcept: poisons on failure
            };
        }
        result = processor.process_image_u16_multipass(prepared.input_image, output_sink.output_image, eng, tile_config,
                                                       config.double_upscale, progress_cb, cancel,
                                                       std::move(row_band_sink));
    } else {
        upix::RowBandSink row_band_sink;
        if (output_sink.stream_encoder) {
            row_band_sink = [enc = output_sink.stream_encoder.get()](int y0, int rows, const uint8_t* data) {
                enc->write_rows(y0, rows, data);  // noexcept: poisons on failure
            };
        }
        result = processor.process_image_u8_multipass(
            prepared.input_image.data(), output_sink.stream_encoder ? nullptr : output_sink.output_image.data(),
            prepared.width, prepared.height, prepared.channels, eng, tile_config, config.double_upscale, progress_cb,
            cancel,
            /*enable_alpha_bicubic=*/true, std::move(row_band_sink));
    }

    if (!result.has_value()) {
        const bool retryable = is_retryable_gpu_failure(result.error());
        const bool stalled = is_stalled_gpu_failure(result.error());
        const bool defer_error_callback = (failure != nullptr && retryable);
        if (is_cancelled()) {
            LOG_WARNING("Task", "Processing cancelled by signal");
        } else if (callbacks.on_error && !defer_error_callback) {
            callbacks.on_error(prepared.in_path, result.error().message);
        }
        LOG_ERROR("Task", "Processing failed: {}", result.error().message);
        if (failure != nullptr) {
            // Structured recovery markers only — no message sniffing here.
            failure->retryable = retryable;
            failure->stalled = stalled;
            failure->message = result.error().message;
        }
        // A staged streaming file is removed by the encoder destructor when
        // output_sink.stream_encoder goes out of scope.
        return std::nullopt;
    }

    return assemble_processed_task(prepared, resolved.resolved_size, resolved.effective_marker_scale,
                                   std::move(output_sink));
}

auto BatchRunner::can_coalesce_u8_queue_task(const PreparedTask& prepared,
                                             const Engine& eng) const -> bool {
    if (!eng.supports_gpu_tile_pipeline_u8_queue()) {
        return false;
    }
    if (config.double_upscale || config.auto_tile_size || config.tta_mode) {
        return false;
    }
    if (prepared.is_animated || prepared.input_image.is_16bit()) {
        return false;
    }
    if (prepared.width <= 0 || prepared.height <= 0 || prepared.channels <= 0) {
        return false;
    }
    if (prepared.channels == 4 && eng.model_input_channels() == 3 && eng.get_scale_factor() <= 0) {
        return false;
    }
    // Preserve test-only single-shot VK_LOST fault injection in TileProcessor.
    if (const char* inject = std::getenv("UPIX_TEST_INJECT_VK_LOST");
        inject != nullptr && inject[0] == '1') {
        return false;
    }
    const std::filesystem::path resolved_final_path = overwrite_original
        ? fs::path(prepared.in_path)
        : resolve_output_path(std::filesystem::path(prepared.out_path), config);
    const std::string resolved_out_format =
        infer_format_from_extension(resolved_final_path.string());
    if (config.encoder.bit_depth == BitDepth::Bit16 &&
        format_supports_16bit(resolved_out_format)) {
        return false;
    }
    return true;
}

auto BatchRunner::estimate_u8_queue_task_tiles_and_vram(const PreparedTask& prepared, const Engine& eng,
                                                        std::optional<int> tile_size_override) const
    -> U8QueueTaskEstimate {
    const TileConfig tile_config = make_u8_queue_tile_config(config, eng, tile_size_override);

    const auto regions = TileProcessor{}.compute_tile_layout(
        prepared.width, prepared.height, tile_config);
    const size_t tile_count = regions.size();

    const int scale = std::max(1, eng.get_scale_factor());
    const size_t out_w = static_cast<size_t>(prepared.width) * static_cast<size_t>(scale);
    const size_t out_h = static_cast<size_t>(prepared.height) * static_cast<size_t>(scale);
    const bool alpha_bypass = (prepared.channels == 4 && eng.model_input_channels() == 3);
    const size_t in_ch = static_cast<size_t>(std::max(1, prepared.channels));
    const size_t model_ch = alpha_bypass ? size_t{3} : in_ch;
    const size_t out_ch = in_ch;
    const auto band_geo = band_geometry::compute(
        regions, scale, tile_config, static_cast<int>(std::min<size_t>(
            out_h, static_cast<size_t>(std::numeric_limits<int>::max()))));
    const size_t working_set_bytes =
        detail::tile_working_set_bytes_for_layers(tile_config.tile_size, tile_config.overlap, tile_config.batch_size,
                                                  static_cast<int>(model_ch), /*prepadding=*/0,
                                                  eng.model_layer_count());
    const size_t resident_bytes = detail::u8_queue_task_resident_bytes(
        static_cast<size_t>(prepared.width), static_cast<size_t>(prepared.height), out_w, out_h, model_ch,
        static_cast<size_t>(band_geo.band_rows), band_geo.ring_slots, band_geo.band_count,
        /*task_count=*/1, /*use_direct_staging=*/true, in_ch, out_ch);

    return {tile_count, resident_bytes, working_set_bytes};
}

auto BatchRunner::infer_prepared_batch(std::vector<PreparedTask>&& batch, Engine& eng,
                                       std::optional<int> tile_size_override) const
    -> std::vector<BatchInferItemResult> {
    std::vector<BatchInferItemResult> results;
    if (batch.empty()) {
        return results;
    }
    if (batch.size() == 1 || !eng.supports_gpu_tile_pipeline_u8_queue()) {
        results.reserve(batch.size());
        for (auto& prepared : batch) {
            BatchInferItemResult item;
            item.task_index = prepared.task_index;
            item.processed = infer_prepared_task(std::move(prepared), eng, &item.failure, tile_size_override);
            results.push_back(std::move(item));
        }
        return results;
    }

    const int scale_factor = eng.get_scale_factor();
    const TileConfig tile_config = make_u8_queue_tile_config(config, eng, tile_size_override);

    struct ActiveItem {
        size_t result_index = 0;
        PreparedTask prepared;
        ResolvedOutputSize resolved_size{};
        int effective_marker_scale = 1;
        std::vector<TileRegion> regions;
        TaskOutputSink output_sink;
        bool emitted_to_caller_sink = false;
        bool merge_output_alpha = false;
        std::optional<detail::BicubicRows<uint8_t>> alpha_scaler;
        std::vector<uint8_t> band_rgba_staging;
    };

    results.resize(batch.size());
    std::vector<ActiveItem> active;
    active.reserve(batch.size());

    for (size_t i = 0; i < batch.size(); ++i) {
        PreparedTask& prepared = batch[i];
        results[i].task_index = prepared.task_index;

        if (!can_coalesce_u8_queue_task(prepared, eng)) {
            results[i].processed =
                infer_prepared_task(std::move(prepared), eng, &results[i].failure, tile_size_override);
            continue;
        }

        if (callbacks.on_current) {
            callbacks.on_current(fs::path(prepared.in_path).filename().string());
        }

        auto resolved_output = resolve_task_output(*this, prepared, scale_factor);
        if (!resolved_output.has_value()) {
            results[i].failure.message = std::move(resolved_output.error());
            continue;
        }
        const ResolvedTaskOutput& resolved = resolved_output.value();

        auto sink_res = prepare_task_output_sink(*this, prepared, resolved);
        if (!sink_res.has_value()) {
            results[i].failure.message = std::move(sink_res.error());
            continue;
        }

        ActiveItem item;
        item.result_index = i;
        item.prepared = std::move(prepared);
        item.resolved_size = resolved.resolved_size;
        item.effective_marker_scale = resolved.effective_marker_scale;
        item.regions = TileProcessor{}.compute_tile_layout(
            item.prepared.width, item.prepared.height, tile_config);
        item.output_sink = std::move(sink_res.value());
        active.push_back(std::move(item));
    }

    if (active.empty()) {
        return results;
    }

    const auto batch_infer_start = std::chrono::steady_clock::now();
    std::vector<GPUTileTaskU8> gpu_tasks;
    gpu_tasks.reserve(active.size());
    for (auto& item : active) {
        const bool alpha_bypass = (item.prepared.channels == 4 && eng.model_input_channels() == 3);
        const int out_w = item.prepared.width * scale_factor;
        const int out_h = item.prepared.height * scale_factor;
        item.merge_output_alpha = alpha_bypass;
        if (alpha_bypass) {
            item.alpha_scaler.emplace(item.prepared.input_image.data(), static_cast<uint32_t>(item.prepared.width),
                                      static_cast<uint32_t>(item.prepared.height), static_cast<uint32_t>(out_w),
                                      static_cast<uint32_t>(out_h),
                                      /*src_stride=*/4u,
                                      /*src_offset=*/3u);
        }

        GPUTileTaskU8 gpu_task;
        gpu_task.input_data = item.prepared.input_image.data();
        gpu_task.output_data =
            (alpha_bypass || item.output_sink.stream_encoder) ? nullptr : item.output_sink.output_image.data();
        gpu_task.input_width = item.prepared.width;
        gpu_task.input_height = item.prepared.height;
        gpu_task.channels = alpha_bypass ? 3 : item.prepared.channels;
        gpu_task.input_channels = item.prepared.channels;
        gpu_task.output_channels = item.prepared.channels;
        gpu_task.regions = &item.regions;
        gpu_task.config = tile_config;
        gpu_task.progress_callback = make_tile_progress_callback(batch_infer_start, callbacks.on_progress);
        if (alpha_bypass) {
            gpu_task.row_band_sink = [item_ptr = &item, out_w, out_h](int row0, int rows, const uint8_t* rgba_band) {
                if (rows <= 0 || rgba_band == nullptr || row0 < 0 || row0 >= out_h) {
                    return;
                }
                const int clamped_rows = std::min(rows, out_h - row0);
                const size_t band_width = static_cast<size_t>(out_w);
                const size_t band_bytes = static_cast<size_t>(clamped_rows) * band_width * 4u;
                uint8_t* dst_band = nullptr;
                if (item_ptr->output_sink.stream_encoder) {
                    if (item_ptr->band_rgba_staging.size() < band_bytes) {
                        item_ptr->band_rgba_staging.resize(band_bytes);
                    }
                    dst_band = item_ptr->band_rgba_staging.data();
                } else {
                    dst_band = item_ptr->output_sink.output_image.data() + static_cast<size_t>(row0) * band_width * 4u;
                }
                std::memcpy(dst_band, rgba_band, band_bytes);
                item_ptr->alpha_scaler->scale_rows(dst_band + 3u, band_width * 4u, 4u, static_cast<uint32_t>(row0),
                                                   static_cast<uint32_t>(clamped_rows));
                if (item_ptr->output_sink.stream_encoder) {
                    item_ptr->emitted_to_caller_sink = true;
                    item_ptr->output_sink.stream_encoder->write_rows(row0, clamped_rows, dst_band);
                }
            };
        } else if (item.output_sink.stream_encoder) {
            gpu_task.row_band_sink = [enc = item.output_sink.stream_encoder.get(),
                                      emitted = &item.emitted_to_caller_sink](int y0, int rows, const uint8_t* data) {
                *emitted = true;
                enc->write_rows(y0, rows, data);
            };
        }
        gpu_tasks.push_back(std::move(gpu_task));
    }

    auto queue_res = eng.process_tiles_gpu_u8_queue(gpu_tasks, cancel);
    if (queue_res.has_value()) {
        for (auto& item : active) {
            results[item.result_index].processed = assemble_processed_task(
                item.prepared, item.resolved_size, item.effective_marker_scale, std::move(item.output_sink));
        }
        return results;
    }

    const EngineError& err = queue_res.error();
    const bool stalled = err.submit_stalled;
    const bool retryable = err.transient_gpu && !stalled;

    // Watchdog stall, cancellation, or transient GPU device loss: do not
    // fall back; classify each active task and let StreamingImageEncoder
    // destructors remove any staged files.
    if (stalled || is_cancelled() || retryable) {
        const bool defer_error_callback = retryable;
        for (auto& item : active) {
            item.output_sink.stream_encoder.reset();
            auto& out = results[item.result_index];
            out.failure.retryable = retryable;
            out.failure.stalled = stalled;
            out.failure.message = err.message;
            if (is_cancelled()) {
                LOG_WARNING("Task", "Processing cancelled by signal");
            } else if (callbacks.on_error && !defer_error_callback) {
                callbacks.on_error(item.prepared.in_path, err.message);
            }
            LOG_ERROR("Task", "Batch GPU queue processing failed for {}: {}",
                      item.prepared.in_path, err.message);
        }
        return results;
    }

    // OOM or capability/dispatch failure: clean up staged streaming encoders
    // and fall back to per-image infer_prepared_task for every task that has
    // not already emitted bands to its streaming sink.
    LOG_WARNING("Task",
                "Coalesced u8 queue batch of {} failed ({}), falling back to per-image inference",
                active.size(), err.message);
    for (auto& item : active) {
        item.output_sink.stream_encoder.reset();
        item.output_sink.output_image = Image{};
        auto& out = results[item.result_index];
        if (item.emitted_to_caller_sink) {
            out.failure.message = err.message;
            if (!is_cancelled() && callbacks.on_error) {
                callbacks.on_error(item.prepared.in_path, err.message);
            }
            LOG_ERROR("Task", "Processing failed after partial stream emit for {}: {}",
                      item.prepared.in_path, err.message);
            continue;
        }
        if (is_cancelled()) {
            out.failure.message = "Processing cancelled";
            continue;
        }
        out.processed = infer_prepared_task(std::move(item.prepared), eng, &out.failure, tile_size_override);
    }
    return results;
}

auto BatchRunner::save_processed_task(ProcessedTask&& processed,
                                      size_t resize_max_threads) const -> bool {
    // Streaming path: the bands were encoded into a staged file during
    // inference (backup + directory creation already happened before the
    // encoder opened), so saving is just publish — or report and leave the
    // original untouched when the encode went bad mid-stream.
    if (processed.stream_encoder) {
        const std::filesystem::path final_out_path(processed.final_out_path);
        auto finish_res = processed.stream_encoder->finish();
        processed.stream_encoder.reset();
        if (!finish_res.has_value()) {
            LOG_ERROR("Task", "Failed to save output: {} -> {}",
                      finish_res.error().message, final_out_path.string());
            if (callbacks.on_error) callbacks.on_error(processed.in_path,
                                                       finish_res.error().message);
            return false;
        }
        if (callbacks.on_saved) {
            callbacks.on_saved(final_out_path.string(),
                               SavedTaskInfo{processed.wrote_static_fallback, processed.frame_count});
        }
        return true;
    }

    if (processed.needs_resize) {
        LOG_INFO("Task", "Resizing output from {}x{} to {}x{} ({})",
                 processed.output_image.width(), processed.output_image.height(),
                 processed.out_width, processed.out_height,
                 config.resize_filter.empty() ? "lanczos" : config.resize_filter);
        auto resized = resize_image(
            processed.output_image, processed.out_width, processed.out_height,
            parse_resize_filter(config.resize_filter), resize_max_threads);
        if (!resized.has_value()) {
            LOG_ERROR("Task", "Post-upscale resize failed: {}", resized.error().message);
            if (callbacks.on_error) callbacks.on_error(processed.in_path, resized.error().message);
            return false;
        }
        processed.output_image = std::move(resized.value());
        processed.needs_resize = false;
    }

    const std::filesystem::path out_path_obj(processed.out_path);
    const std::filesystem::path final_out_path = overwrite_original
        ? fs::path(processed.in_path)
        : resolve_output_path(out_path_obj, config);
    if (!final_out_path.parent_path().empty()) {
        std::error_code mk_ec;
        std::filesystem::create_directories(final_out_path.parent_path(), mk_ec);
        if (mk_ec) {
            LOG_ERROR("Task", "Cannot create output directory {}: {}",
                      final_out_path.parent_path().string(), mk_ec.message());
            if (callbacks.on_error) callbacks.on_error(processed.in_path, mk_ec.message());
            return false;
        }
    }

    if (overwrite_original && backup_original) {
        std::string backup_err;
        if (!backup_original_once(processed.in_path, backup_err)) {
            LOG_ERROR("Task", "Failed to backup original before overwrite: {}", backup_err);
            if (callbacks.on_error) callbacks.on_error(processed.in_path, backup_err);
            return false;
        }
    }

    if (processed.has_pre_encoded) {
        auto write_res = detail::write_file(final_out_path, processed.pre_encoded_bytes);
        if (!write_res.has_value()) {
            LOG_ERROR("Task", "Failed to save output: {} -> {}",
                      write_res.error().message, final_out_path.string());
            if (callbacks.on_error) callbacks.on_error(processed.in_path, write_res.error().message);
            return false;
        }
        if (callbacks.on_saved) {
            callbacks.on_saved(final_out_path.string(),
                               SavedTaskInfo{processed.wrote_static_fallback, processed.frame_count});
        }
        return true;
    }

    const auto sr_xmp = sr_marker::build_xmp(
        model_name_used, processed.scale,
        static_cast<int64_t>(std::time(nullptr)));
    auto save_res = processed.output_image.save(
        final_out_path, config.output_quality, sr_xmp, config.encoder,
        processed.metadata);
    if (!save_res.has_value()) {
        LOG_ERROR("Task", "Failed to save output: {} -> {}",
                  save_res.error().message, final_out_path.string());
        if (callbacks.on_error) callbacks.on_error(processed.in_path, save_res.error().message);
        return false;
    }

    if (callbacks.on_saved) {
        callbacks.on_saved(final_out_path.string(),
                           SavedTaskInfo{processed.wrote_static_fallback, processed.frame_count});
    }
    return true;
}

auto BatchRunner::process_one(const std::string& in_path,
                              const std::string& out_path,
                              Engine& eng,
                              size_t resize_max_threads) -> TaskResult {
    auto prepared = prepare_task(in_path, out_path);
    if (prepared.status != PrepareStatus::Ok) {
        return prepared.status == PrepareStatus::Skipped
                   ? TaskResult::Skipped
                   : TaskResult::Failure;
    }
    auto processed = infer_prepared_task(std::move(prepared.task.value()), eng);
    if (!processed.has_value()) {
        return TaskResult::Failure;
    }
    return save_processed_task(std::move(processed.value()), resize_max_threads)
               ? TaskResult::Success
               : TaskResult::Failure;
}

auto plan_cpu_batch_thread_budgets(unsigned int hw_threads, size_t worker_count) noexcept -> CpuBatchThreadBudgets {
    const size_t workers = std::max(size_t{1}, worker_count);
    const size_t per_worker = std::max(size_t{1}, static_cast<size_t>(hw_threads) / workers);
    CpuBatchThreadBudgets plan;
    plan.resize_threads_per_worker = per_worker;
    plan.codec_threads_per_worker = static_cast<int>(per_worker);
    return plan;
}

auto run_cpu_batch_workers(BatchRunner& runner, std::span<const std::pair<std::string, std::string>> tasks,
                           size_t worker_count, const std::function<Engine*()>& acquire_engine,
                           const std::function<void(Engine*)>& release_engine, unsigned int hw_threads) -> size_t {
    if (tasks.empty() || worker_count == 0) {
        return 0;
    }

    const CpuBatchThreadBudgets cpu_budgets = plan_cpu_batch_thread_budgets(hw_threads, worker_count);
    std::atomic<size_t> success_count{0};
    std::atomic<size_t> next_task{0};
    {
        std::vector<std::jthread> workers;
        workers.reserve(worker_count);

        for (size_t i = 0; i < worker_count; ++i) {
            workers.emplace_back([&]() {
                const ScopedCodecThreadBudget codec_budget(cpu_budgets.codec_threads_per_worker);
                while (!runner.is_cancelled()) {
                    size_t idx = next_task.fetch_add(1);
                    if (idx >= tasks.size()) {
                        break;
                    }
                    upix::Engine* eng = acquire_engine();
                    bool ok = false;
                    try {
                        ok = runner.process_one(tasks[idx].first, tasks[idx].second, *eng,
                                                cpu_budgets.resize_threads_per_worker) == detail::TaskResult::Success;
                    } catch (const std::exception& e) {
                        LOG_ERROR("Engine", "Task processing exception: {}", e.what());
                        if (runner.callbacks.on_error) {
                            runner.callbacks.on_error(tasks[idx].first, e.what());
                        }
                        ok = false;
                    } catch (...) {
                        LOG_ERROR("Engine", "Task processing unknown exception");
                        if (runner.callbacks.on_error) {
                            runner.callbacks.on_error(tasks[idx].first, "unknown processing exception");
                        }
                        ok = false;
                    }
                    release_engine(eng);
                    if (ok) {
                        success_count.fetch_add(1);
                    }
                }
            });
        }
    }

    return success_count.load();
}

}  // namespace detail

auto run_batch(const BatchRequest& request, const BatchCallbacks& callbacks,
               const std::atomic<bool>& cancel,
               std::stop_token stop_token)
    -> std::expected<BatchStats, BatchSetupError> {
    ProcessingConfig config = request.config;
    const bool recommend_tile_size = request.recommend_tile_size;
    const int jobs = request.jobs;
    const bool use_gpu = request.use_gpu;
    const bool force = request.force;
    const bool overwrite_original = request.overwrite_original;
    const bool backup_original = request.backup_original;
    std::vector<std::pair<std::string, std::string>> tasks = request.tasks;

    if (tasks.empty()) {
        LOG_WARNING("CLI", "No image files found in input directory");
        BatchStats empty_stats;
        empty_stats.cancelled = cancel.load() || stop_token.stop_requested();
        return empty_stats;
    }
    LOG_INFO("CLI", "Found {} images to process", tasks.size());

    // Overwriting originals requires matching each file's own container format;
    // switching formats would create a sibling instead of overwriting. Also
    // ignore filename templates and non-overwrite policies so in-place
    // replacement stays explicit and unambiguous.
    const OverwritePolicy effective_policy = overwrite_original
        ? OverwritePolicy::Overwrite
        : (request.overwrite_policy != OverwritePolicy::Overwrite
               ? request.overwrite_policy
               : config.overwrite_policy);
    if (overwrite_original) {
        config.output_format.clear();
        config.filename_template.clear();
        config.overwrite_policy = OverwritePolicy::Overwrite;
    } else {
        config.overwrite_policy = effective_policy;
    }

    // Largest-first (LPT) scheduling: the biggest image dominates the
    // critical path, so it must start first when workers run in
    // parallel; for a single worker the order does not change the total.
    detail::sort_tasks_largest_first(tasks);

    // Model selection
    upix::ModelManager manager(request.models_dir);
    auto models_opt = manager.scan_models();
    if (!models_opt.has_value() || models_opt->empty()) {
        std::string msg = std::format("No models found in {}", request.models_dir);
        LOG_ERROR("Engine", "{}", msg);
        return std::unexpected(BatchSetupError{
            .kind = BatchSetupErrorKind::NoModelsFound,
            .message = std::move(msg),
        });
    }
    auto& models = models_opt.value();

    const upix::ModelInfo* selected_model = nullptr;
    if (request.model_name.empty()) {
        selected_model = &models[0];
        LOG_INFO("Engine", "No model specified, using first available: {}",
                 selected_model->name);
    } else {
        const auto it = std::ranges::find(models, request.model_name,
                                          &upix::ModelInfo::name);
        if (it != models.end()) selected_model = &*it;
        if (!selected_model) {
            std::string msg = std::format("Model not found: {}", request.model_name);
            LOG_ERROR("Engine", "{}", msg);
            LOG_ERROR("Engine", "Available models:");
            for (const auto& m : models) {
                LOG_ERROR("Engine", "  - {} ({}x)", m.name, m.scale_factor);
            }
            return std::unexpected(BatchSetupError{
                .kind = BatchSetupErrorKind::ModelNotFound,
                .message = std::move(msg),
            });
        }
    }

    std::string param_path = selected_model->param_path.string();
    std::string bin_path = selected_model->bin_path.string();
    std::string model_name_used = selected_model->name;
    size_t model_total_size = selected_model->total_size;
    int model_input_channels = std::max(1, selected_model->input_channels);
    LOG_INFO("Engine", "Using model: {} ({}x)", model_name_used,
             selected_model->scale_factor);

    // An explicit `config.output_format` override or duplicate target paths
    // (e.g., `a.png` + `a.jpg` with `--output-format png`, or two inputs
    // targeting the same output file) can map two inputs to the SAME output
    // path. Both would be processed, both counted as successes, and one result
    // silently overwritten by the other (nondeterministically, since saves run
    // in parallel). Refuse the batch up front instead of losing a file, unless
    // OverwritePolicy::Rename is active to disambiguate targets with _2/_3.
    if (effective_policy != OverwritePolicy::Rename) {
        std::unordered_map<std::string, std::string> outputs;
        for (const auto& [in_file, out_file] : tasks) {
            fs::path final_p = overwrite_original
                ? fs::path(in_file)
                : upix::resolve_output_path(fs::path(out_file), config);
            if (!overwrite_original && !config.filename_template.empty()) {
                final_p = detail::resolve_template_output_path(
                    fs::path(in_file), final_p, config, model_name_used,
                    selected_model->scale_factor).path;
            }
            const std::string final_path = final_p.string();
            const auto [it, inserted] = outputs.emplace(final_path, in_file);
            if (!inserted) {
                std::string msg = std::format(
                    "Output collision: {} and {} both map to {} — "
                    "use separate input trees or a per-file output format",
                    it->second, in_file, final_path);
                LOG_ERROR("CLI", "{}", msg);
                return std::unexpected(BatchSetupError{
                    .kind = BatchSetupErrorKind::OutputCollision,
                    .message = std::move(msg),
                });
            }
        }
    }

    // Validate configuration
    auto errors = config.validate();
    if (!errors.empty()) {
        LOG_ERROR("Config", "Configuration errors:");
        for (const auto& err : errors) {
            LOG_ERROR("Config", "  - {}", err);
        }
        return std::unexpected(BatchSetupError{
            .kind = BatchSetupErrorKind::InvalidConfig,
            .message = errors.front(),
        });
    }

    detail::BatchRunner runner{
        .config = config,
        .callbacks = callbacks,
        .cancel = cancel,
        .stop_token = std::move(stop_token),
        .model_name_used = model_name_used,
        .model_total_size = model_total_size,
        .model_input_channels = model_input_channels,
        .model_scale_factor = std::max(1, selected_model->scale_factor),
        .force = force,
        .overwrite_original = overwrite_original,
        .backup_original = backup_original,
        .overwrite_policy = effective_policy,
        .batch_start_time = std::chrono::steady_clock::now(),
    };

    BatchStats stats;
    stats.total = tasks.size();
    auto finalize_stats = [&](size_t succeeded) -> BatchStats {
        stats.succeeded = succeeded;
        stats.skipped = runner.skip_count.load();
        stats.cancelled = runner.is_cancelled();
        const size_t skipped_sr = runner.skip_sr_marker_count.load();
        const size_t skipped_exists = runner.skip_output_exists_count.load();
        std::string skip_summary;
        if (stats.skipped > 0) {
            if (skipped_sr > 0 && skipped_exists > 0) {
                skip_summary = std::format(
                    ", {} skipped ({} output exists, {} already super-resolved)",
                    stats.skipped, skipped_exists, skipped_sr);
            } else if (skipped_exists > 0) {
                skip_summary = std::format(
                    ", {} skipped (output already exists)", stats.skipped);
            } else {
                skip_summary = std::format(
                    ", {} skipped (already super-resolved)", stats.skipped);
            }
        }
        LOG_INFO("CLI", "Processing summary: {}/{} succeeded{}{}",
                 stats.succeeded, tasks.size(),
                 skip_summary,
                 stats.cancelled ? " (cancelled)" : "");
        return stats;
    };

    // All GPU batches (including single-image runs and explicit -j 1) go
    // through run_gpu_multi_engine_batch so VRAM sizing, tile-size selection,
    // transient device-loss recovery, and stalled-engine leak handling apply
    // uniformly. CPU jobs<=1 keeps the plain serial loop below.
    if (use_gpu) {
        auto succeeded = detail::run_gpu_multi_engine_batch(
            runner, config, request, tasks, param_path, bin_path,
            selected_model->scale_factor);
        if (!succeeded.has_value()) {
            return std::unexpected(std::move(succeeded.error()));
        }
        return finalize_stats(*succeeded);
    }

    if (jobs <= 1) {
        auto engine = upix::create_ncnn_engine();
        auto init_result = engine->initialize(upix::DeviceType::CPU);
        if (!init_result.has_value()) {
            LOG_ERROR("Engine", "Failed to initialize engine");
            return std::unexpected(BatchSetupError{
                .kind = BatchSetupErrorKind::EngineInitFailed,
                .message = init_result.error().message.empty()
                    ? std::string("Failed to initialize engine")
                    : init_result.error().message,
            });
        }
        const bool initialized_on_gpu = engine->current_device() == upix::DeviceType::GPU_VULKAN;
        LOG_INFO("Engine", "Engine initialized on {}",
                 initialized_on_gpu ? "GPU" : "CPU");

        // Load model once
        auto load_result = engine->load_model(param_path, bin_path);
        if (!load_result.has_value()) {
            LOG_ERROR("Engine", "Failed to load model: {}", load_result.error().message);
            return std::unexpected(BatchSetupError{
                .kind = BatchSetupErrorKind::EngineInitFailed,
                .message = load_result.error().message.empty()
                    ? std::string("Failed to load model")
                    : load_result.error().message,
            });
        }
        // Fall back to the filename-parsed scale only when the engine
        // could not detect it from the param graph.
        if (!engine->scale_factor_detected()) {
            engine->set_scale_factor(selected_model->scale_factor);
        }
        LOG_INFO("Engine", "Model loaded successfully");

        int scale = engine->get_scale_factor();
        LOG_INFO("Engine", "Scale factor: {}x", scale);

        if (recommend_tile_size) {
            config.tile_size = std::clamp(
                engine->get_recommended_tile_size(), config.min_tile_size,
                config.max_tile_size);
            LOG_INFO("Engine", "Auto-selected tile size: {}", config.tile_size);
        }

        for (const auto& task : tasks) {
            if (runner.is_cancelled()) {
                break;
            }
            if (runner.process_one(task.first, task.second, *engine) ==
                detail::TaskResult::Success) {
                stats.succeeded++;
            }
        }
        return finalize_stats(stats.succeeded);
    }

    // CPU EnginePool: fixed worker pool pulling tasks via an atomic
    // index (same shape as the GPU jobs>1 branch). One std::async
    // per file would race acquire() with more tasks than engines
    // and stack N engines' default ncnn thread armies.
    // `-j` is only range-checked (1..1024) and every pool engine
    // loads its own copy of the model, so an absurd -j pins
    // gigabytes of RAM for no gain. Clamp to the machine's
    // parallelism (and the task count) and say when it was reduced.
    const size_t requested_workers = static_cast<size_t>(std::max(1, jobs));
    const unsigned int detected_hw = std::thread::hardware_concurrency();
    const size_t hw_threads = static_cast<size_t>(std::max(1u, detected_hw));
    const size_t worker_count =
        std::min({requested_workers, tasks.size(), hw_threads});
    if (worker_count < requested_workers) {
        LOG_INFO("Engine",
                 "Reduced CPU workers from {} to {} (hardware "
                 "concurrency / task count)",
                 requested_workers, worker_count);
    }
    upix::EnginePool pool(worker_count, param_path, bin_path, upix::DeviceType::CPU);
    LOG_INFO("Engine", "Created engine pool with {} CPU engines", worker_count);

    // Same auto tile-size selection as the jobs<=1 path: without
    // this, jobs>1 silently used the CLI default (256) while
    // jobs=1 used the engine recommendation (128 on CPU), so the tile grid —
    // and therefore the output — depended on --jobs.
    if (recommend_tile_size) {
        upix::Engine* probe = pool.acquire();
        config.tile_size = std::clamp(
            probe->get_recommended_tile_size(), config.min_tile_size,
            config.max_tile_size);
        pool.release(probe);
        LOG_INFO("Engine", "Auto-selected tile size: {}", config.tile_size);
    }

    const size_t succeeded = detail::run_cpu_batch_workers(
        runner, tasks, worker_count, [&]() { return pool.acquire(); }, [&](upix::Engine* eng) { pool.release(eng); },
        detected_hw);

    return finalize_stats(succeeded);
}

}  // namespace upix
