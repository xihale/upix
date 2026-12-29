// Upscale CLI11 schema: the implicit root verb (bare `upix img.png [out.png]`)
// plus the per-format encoder knobs. Split out of cli_app.cpp — see
// cli_app_internal.hpp for the split layout.

#include <CLI/CLI.hpp>

#include "args.hpp"
#include "cli_app.hpp"  // cmd_process
#include "cli_app_internal.hpp"
#include "cli_option_choices.hpp"
#include "common.hpp"  // default_models_dir
#include "core/config.hpp"

// ── upscale (implicit root verb) ─────────────────────────────────────────
// Bare `upix img.png [out.png]` is the upscale path; a first token
// matching a subcommand name still wins, so only a file literally named
// "model"/"daemon"/... is shadowed. The old explicit `process` subcommand
// is gone — its options live on the root, so `upix in.png -m x
// --tile-size 256` works anywhere.
static args::Process proc_args;

void add_upscale_command(CLI::App& app) {
    // Reusable validators.
    auto tile_range = CLI::Range(16, 8192);

    proc_args.models_dir = default_models_dir();  // env-aware (common.cpp)

    // Each option mixes a positional name with flags, so `upix img.png`
    // and `upix -i img.png` are interchangeable. Output is optional —
    // omitted, it derives `img_<model>.png` (or `dir_<model>/` in batch mode).
    auto* input_opt = app.add_option("input,-i,--input", proc_args.input_path,
                                     "Input image or directory")
                           ->expected(0, 1);
    app.add_option("output,-o,--output", proc_args.output_path,
                    "Output path (default: derived from input + model)")
        ->expected(0, 1);
    app.add_option("-m,--model", proc_args.model_name, "Model name (default: first available)");
    app.add_option("--models-dir,--models", proc_args.models_dir, "Models directory")
        ->capture_default_str();
    auto* tile_size_opt = app.add_option("--tile-size", proc_args.tile_size, "Tile size")
        ->check(tile_range)->capture_default_str();
    auto* tile_overlap_opt = app.add_option("--tile-overlap", proc_args.tile_overlap, "Tile overlap")
        ->check(CLI::Range(0, 1024))->capture_default_str();
    auto* batch_size_opt = app.add_option("--batch-size", proc_args.batch_size, "Batch size")
        ->check(CLI::Range(1, 64))->capture_default_str();
    auto* auto_tile_opt = app.add_flag("--auto-tile", proc_args.auto_tile, "Auto-select tile size from GPU VRAM");
    auto* min_tile_opt = app.add_option("--min-tile", proc_args.min_tile, "Minimum auto-tile size")
        ->check(tile_range)->capture_default_str();
    auto* max_tile_opt = app.add_option("--max-tile", proc_args.max_tile, "Maximum auto-tile size")
        ->check(tile_range)->capture_default_str();
    auto* jobs_opt = app.add_option("-j,--jobs", proc_args.jobs,
                                     "Parallel workers for directory mode")
        ->check(CLI::Range(1, 1024))->capture_default_str();
    // --gpu / --cpu are explicit device overrides and mutually exclusive; a
    // config file's `use_gpu: false` is honored when neither is given.
    auto* gpu_opt = app.add_flag("--gpu", proc_args.use_gpu,
                                  "Force GPU (directory mode: GPU submit-queue "
                                  "pipeline; single image: prefer GPU)");
    auto* cpu_opt = app.add_flag("--cpu", proc_args.use_cpu,
                                  "Force CPU only (never GPU, and never the GPU "
                                  "warm-engine daemon)");
    gpu_opt->excludes(cpu_opt);
    cpu_opt->excludes(gpu_opt);
    auto gpu_id_validator = CLI::Validator(
        [](const std::string& value) -> std::string {
            auto parsed = upix::parse_gpu_id_spec(value);
            return parsed.has_value() ? std::string{} : parsed.error();
        },
        "GPU_ID", "GPU device index (-1, 0..64), comma-separated list (0,1), or 'auto'");
    auto* gpu_id_opt = app.add_option(
        "-g,--gpu-id", proc_args.gpu_id_spec,
        "Vulkan GPU device(s): -1 = default auto, 0..N = specific GPU, "
        "0,1,... = multi-GPU list, auto = all eligible GPUs")
        ->check(gpu_id_validator);
    gpu_id_opt->excludes(cpu_opt);
    cpu_opt->excludes(gpu_id_opt);
    app.add_flag("--list-gpus", proc_args.list_gpus,
                 "List available Vulkan GPU devices and exit");
    app.add_flag("--json", proc_args.json,
                 "Emit JSON output (for --list-gpus)");
    app.add_flag("--no-daemon", proc_args.no_daemon,
                  "Never use the warm-engine daemon (process inline)");
    app.add_flag("--reupscale,-f,--force", proc_args.force,
                  "Re-upscale inputs already processed by Upix "
                  "(skipped by default)");
    auto* tta_opt = app.add_flag("-x,--tta", proc_args.tta_mode,
                                  "Enable 8-way Test-Time Augmentation (TTA) for higher quality");
    auto* double_upscale_opt = app.add_flag("--double-upscale", proc_args.double_upscale,
                                             "Run two sequential neural upscale passes (e.g. 4x -> 16x)");
    auto* filename_template_opt =
        app.add_option("--filename-template", proc_args.filename_template,
                        "Output filename template (tokens: {stem}, {model}, {scale}, {w}, {h})");
    auto* skip_existing_opt =
        app.add_flag("--skip-existing", proc_args.skip_existing,
                      "Skip processing if the output file already exists "
                      "(shorthand for --overwrite-policy skip)");
    auto* overwrite_policy_opt =
        app.add_option("--overwrite-policy", proc_args.overwrite_policy,
                        "Behavior when output file exists: overwrite, skip, rename")
            ->check(CLI::IsMember(cli_options::option_choice_strings(cli_options::kOverwritePolicyChoices)));
    skip_existing_opt->excludes(overwrite_policy_opt);
    overwrite_policy_opt->excludes(skip_existing_opt);
    app.add_option("--output-quality", proc_args.output_quality,
                    "Output quality 0-100, shared by the lossy encoders (default: 90)")
        ->check(CLI::Range(0, 100));
    app.add_option("--output-format", proc_args.output_format,
                    "Output format (default: auto from extension)")
        ->check(CLI::IsMember(cli_options::option_choice_strings(cli_options::kOutputFormatChoices)));
    auto* bit_depth_opt =
        app.add_option("--bit-depth", proc_args.bit_depth,
                        "Output bit depth per channel: auto, 8, 16 (default: auto)")
            ->check(CLI::IsMember(cli_options::option_choice_strings(cli_options::kBitDepthChoices)));
    auto* scale_opt =
        app.add_option("--scale", proc_args.output_scale,
                        "Custom output scale factor relative to input (0.01-16, default: native model scale)")
            ->check(CLI::Range(0.01, upix::kOutputScaleMax));
    auto* width_opt =
        app.add_option("--width", proc_args.output_width,
                        "Target output width in pixels (1-16384; preserves aspect ratio if --height is omitted)")
            ->check(CLI::Range(1, upix::kOutputDimMax));
    auto* height_opt =
        app.add_option("--height", proc_args.output_height,
                        "Target output height in pixels (1-16384; preserves aspect ratio if --width is omitted)")
            ->check(CLI::Range(1, upix::kOutputDimMax));
    scale_opt->excludes(width_opt, height_opt);
    width_opt->excludes(scale_opt);
    height_opt->excludes(scale_opt);
    auto* resize_filter_opt =
        app.add_option("--resize-filter", proc_args.resize_filter,
                       "Post-upscale resize filter: lanczos, lanczos3, bicubic")
            ->check(CLI::IsMember(cli_options::option_choice_strings(cli_options::kResizeFilterChoices)))
            ->capture_default_str();

    // ── per-format encoder knobs ────────────────────────────────────────────
    // Sentinel defaults (-1 / 0 = auto) would print misleadingly via
    // capture_default_str, so those spell the default out in the description
    // (same rationale as --output-quality above); real defaults use
    // capture_default_str. Flags given explicitly override the --config file.
    auto* png_level_opt =
        app.add_option("--png-level", proc_args.png_level,
                        "PNG zlib compression level 0-9 (default: auto, derived from --output-quality)")
            ->check(CLI::Range(-1, 9));
    auto* jpeg_subsampling_opt =
        app.add_option("--jpeg-subsampling", proc_args.jpeg_subsampling,
                        "JPEG chroma subsampling")
            ->check(CLI::IsMember(cli_options::option_choice_ints(cli_options::kJpegSubsamplingChoices)))
            ->capture_default_str();
    auto* webp_method_opt =
        app.add_option("--webp-method", proc_args.webp_method,
                        "WebP encode effort 0-6, higher = smaller but slower (default: auto, 4)")
            ->check(CLI::Range(-1, 6));
    auto* webp_lossless_opt =
        app.add_flag("--webp-lossless", proc_args.webp_lossless,
                      "Force lossless WebP (default: lossy at --output-quality)");
    auto* avif_speed_opt =
        app.add_option("--avif-speed", proc_args.avif_speed,
                        "AVIF encoder speed 0-10, higher = much faster, larger files")
            ->check(CLI::Range(0, 10))
            ->capture_default_str();
    auto* avif_subsampling_opt =
        app.add_option("--avif-subsampling", proc_args.avif_subsampling,
                        "AVIF chroma subsampling")
            ->check(CLI::IsMember(cli_options::option_choice_ints(cli_options::kAvifSubsamplingChoices)))
            ->capture_default_str();
    auto* avif_threads_opt =
        app.add_option("--avif-threads", proc_args.avif_threads,
                        "AVIF encoder tile threads (default: auto, hardware concurrency)")
            ->check(CLI::Range(0, 64));
    app.add_option("--config", proc_args.config_file, "Config file path");
    app.callback([input_opt, tile_size_opt, tile_overlap_opt, batch_size_opt,
                   auto_tile_opt, min_tile_opt, max_tile_opt, jobs_opt,
                   gpu_id_opt, tta_opt, double_upscale_opt,
                   filename_template_opt, overwrite_policy_opt, bit_depth_opt,
                   scale_opt, width_opt, height_opt, resize_filter_opt,
                   png_level_opt,
                   jpeg_subsampling_opt, webp_method_opt, webp_lossless_opt,
                   avif_speed_opt, avif_subsampling_opt, avif_threads_opt] {
        proc_args.tile_size_explicit = tile_size_opt->count() > 0;
        proc_args.tile_overlap_explicit = tile_overlap_opt->count() > 0;
        proc_args.batch_size_explicit = batch_size_opt->count() > 0;
        proc_args.auto_tile_explicit = auto_tile_opt->count() > 0;
        proc_args.min_tile_explicit = min_tile_opt->count() > 0;
        proc_args.max_tile_explicit = max_tile_opt->count() > 0;
        proc_args.jobs_explicit = jobs_opt->count() > 0;
        proc_args.gpu_id_explicit = gpu_id_opt->count() > 0;
        if (proc_args.gpu_id_explicit) {
            if (auto parsed = upix::parse_gpu_id_spec(proc_args.gpu_id_spec)) {
                proc_args.gpu_id = parsed->gpu_id;
                proc_args.gpu_ids = std::move(parsed->gpu_ids);
                proc_args.gpu_auto_all = parsed->auto_multi_gpu;
            }
        }
        proc_args.tta_mode_explicit = tta_opt->count() > 0;
        proc_args.double_upscale_explicit = double_upscale_opt->count() > 0;
        proc_args.filename_template_explicit = filename_template_opt->count() > 0;
        proc_args.overwrite_policy_explicit = overwrite_policy_opt->count() > 0;
        proc_args.bit_depth_explicit = bit_depth_opt->count() > 0;
        proc_args.output_scale_explicit = scale_opt->count() > 0;
        proc_args.output_width_explicit = width_opt->count() > 0;
        proc_args.output_height_explicit = height_opt->count() > 0;
        proc_args.resize_filter_explicit = resize_filter_opt->count() > 0;
        proc_args.png_level_explicit = png_level_opt->count() > 0;
        proc_args.jpeg_subsampling_explicit = jpeg_subsampling_opt->count() > 0;
        proc_args.webp_method_explicit = webp_method_opt->count() > 0;
        proc_args.webp_lossless_explicit = webp_lossless_opt->count() > 0;
        proc_args.avif_speed_explicit = avif_speed_opt->count() > 0;
        proc_args.avif_subsampling_explicit = avif_subsampling_opt->count() > 0;
        proc_args.avif_threads_explicit = avif_threads_opt->count() > 0;
        if (proc_args.list_gpus) {
            g_exit_code = cmd_list_gpus(proc_args.json);
            return;
        }
        if (input_opt->count() > 0) {
            g_exit_code = cmd_process(proc_args);
        }
    });
}
