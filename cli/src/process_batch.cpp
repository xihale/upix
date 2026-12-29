// CLI adapter over share/core/batch.cpp — see process_batch.hpp. Every
// scheduling/validation/encode decision lives in the core; this file maps
// callbacks to the CLI's machine-event stream and stderr lines.
#include <atomic>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

#include "process_batch.hpp"

#include "core/batch.hpp"
#include "utils/logger.hpp"

namespace fs = std::filesystem;

int run_batch(const args::Process& a, EffectiveProcessingConfig effective) {
    const std::string& input_path = a.input_path;
    const std::string& output_path = a.output_path;
    auto& config = effective.config;

    if (output_path.empty()) {
        LOG_ERROR("CLI", "Output path required when input is a directory");
        return 1;
    }

    std::string error;
    auto tasks = upix::gather_directory_tasks(
        input_path, output_path, error, /*recursive=*/true,
        config.filename_template, a.model_name, config.output_scale);
    if (!tasks.has_value()) {
        LOG_ERROR("CLI", "{}", error);
        return 1;
    }
    if (tasks->empty()) {
        LOG_ERROR("CLI",
                  "No image files (.png/.jpg/.jpeg/.webp/.avif/.tif/.tiff/.bmp/.gif) found in {}",
                  input_path);
        return 1;
    }

    upix::BatchRequest request;
    request.tasks = std::move(*tasks);
    request.models_dir = a.models_dir;
    request.model_name = a.model_name;
    request.config = config;
    request.recommend_tile_size = effective.recommend_tile_size;
    request.force = a.force;
    request.overwrite_policy = config.overwrite_policy;
    request.use_gpu = a.use_gpu ||
                      (!a.use_cpu &&
                       (config.has_explicit_gpu_selection() || config.auto_multi_gpu));
    request.jobs = a.jobs;
    request.jobs_explicit = a.jobs_explicit;

    // Machine events key the GUI/script consumers; human mode renders the
    // stderr progress line + `[n/total] <file>` / `Saved: <path>` transcript.
    const bool machine = machine_output_enabled();
    const size_t total_count = request.tasks.size();
    std::atomic<size_t> started_count{0};
    upix::BatchCallbacks callbacks;
    callbacks.on_current = [machine, total_count, &started_count](const std::string& file) {
        if (machine) {
            emit_json_line(format_current_event(file));
        } else {
            const size_t n = started_count.fetch_add(1, std::memory_order_relaxed) + 1;
            const std::string name = fs::path(file).filename().string();
            LOG_INFO("Engine", "[{}/{}] {}", n, total_count, name.empty() ? file : name);
        }
    };
    callbacks.on_saved = [machine](const std::string& path, const upix::SavedTaskInfo& info) {
        if (machine) {
            emit_json_line(format_saved_event(path, info.wrote_static_fallback, info.frame_count));
        } else if (info.wrote_static_fallback) {
            LOG_WARNING("Engine", "Saved (static fallback, Frame 1 only): {}", path);
        } else {
            LOG_INFO("Engine", "Saved: {}", path);
        }
    };
    callbacks.on_skipped = [machine](const std::string& path, upix::SkipReason reason) {
        if (machine) {
            const std::string_view reason_str = (reason == upix::SkipReason::OutputExists)
                ? "output_exists"
                : "already_upscaled";
            emit_json_line(format_skipped_event(path, reason_str));
        }
    };
    callbacks.on_progress = [](const upix::ProcessingProgress& prog, int eta_sec) {
        report_progress(prog, static_cast<long long>(eta_sec));
    };

    auto stats = upix::run_batch(request, callbacks, g_cancel_requested,
                                 cli_cancel_stop_token());
    if (!stats.has_value()) {
        const auto kind = stats.error().kind;
        if (kind == upix::BatchSetupErrorKind::NoModelsFound ||
            kind == upix::BatchSetupErrorKind::ModelNotFound) {
            LOG_ERROR("Engine",
                      "Install a model with `upix model download <name>` "
                      "(see `upix model list-remote` or `upix model list`)");
        }
        return 1;  // fatal setup problem, already logged
    }
    return stats->succeeded + stats->skipped == stats->total ? 0 : 1;
}
