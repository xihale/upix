// POD parameter structs, one per subcommand.
//
// CLI11 options are bound to these fields by reference in cli_app.cpp. Keeping
// the data separate from the schema lets cmd_*.cpp take a plain struct with no
// dependency on CLI11.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace args {

// `process`. The largest surface.
struct Process {
    std::string input_path;
    std::string output_path;
    std::string model_name;
    std::string models_dir;         // pre-filled by cli_app.cpp from default_models_dir()
    std::string config_file;        // empty = none
    int tile_size = 256;
    int tile_overlap = 16;
    int min_tile = 64;
    int max_tile = 512;
    int batch_size = 1;
    bool tile_overlap_explicit = false;
    bool min_tile_explicit = false;
    bool max_tile_explicit = false;
    bool batch_size_explicit = false;
    int jobs = 1;
    bool jobs_explicit = false;     // set by cli_app.cpp when -j/--jobs is given
                                    // (unset: GPU dir mode sizes workers by VRAM)
    // -1 = "not set"; downstream treats unset as quality 90 (kDefaultOutputQuality,
    // share/core/config.hpp). CLI11's capture_default_str would print "-1" in
    // help, which is misleading, so the option is registered without
    // capture_default_str and help text spells the default out.
    int output_quality = -1;
    std::string output_format;      // empty = auto from extension
    std::string bit_depth;          // auto / 8 / 16
    bool bit_depth_explicit = false;
    double output_scale = 0.0;      // 0 = native model scale
    bool output_scale_explicit = false;
    int output_width = 0;           // 0 = auto
    bool output_width_explicit = false;
    int output_height = 0;          // 0 = auto
    bool output_height_explicit = false;
    std::string resize_filter = "lanczos";
    bool resize_filter_explicit = false;
    // Per-format encoder knobs (see upix::EncoderOptions). Same override
    // semantics as output_quality: *_explicit is set by cli_app.cpp when the
    // flag was given, and only explicit flags override the config file.
    // Field defaults equal the EncoderOptions defaults so a bare `upix` run
    // and the config-file path behave identically.
    int png_level = -1;             // -1 = auto (from --output-quality)
    bool png_level_explicit = false;
    int jpeg_subsampling = 420;     // 420 / 422 / 444
    bool jpeg_subsampling_explicit = false;
    int webp_method = -1;           // -1 = auto (libwebp default 4)
    bool webp_method_explicit = false;
    bool webp_lossless = false;     // one-sided flag, like --gpu
    bool webp_lossless_explicit = false;
    int avif_speed = 6;             // 0-10
    bool avif_speed_explicit = false;
    int avif_subsampling = 420;     // 420 / 444
    bool avif_subsampling_explicit = false;
    int avif_threads = 0;           // 0 = auto (hardware concurrency)
    bool avif_threads_explicit = false;
    bool auto_tile = false;
    bool auto_tile_explicit = false;
    bool tile_size_explicit = false;  // set by cli_app.cpp when --tile-size is given
    bool use_gpu = false;
    bool use_cpu = false;             // explicit --cpu (excludes --gpu): CPU-only
                                      // engine, and no GPU warm-engine daemon
    int gpu_id = -1;                  // -1 = auto, >= 0 = explicit Vulkan GPU index
    std::string gpu_id_spec;          // raw `-g/--gpu-id` value ("-1", "0", "0,1", "auto")
    std::vector<int> gpu_ids;         // parsed multi-GPU list when `-g 0,1,...` is given
    bool gpu_auto_all = false;        // true when `-g auto` requests automatic multi-GPU
    bool gpu_id_explicit = false;
    bool list_gpus = false;           // --list-gpus: enumerate Vulkan GPUs and exit
    bool json = false;                // --json: machine-readable output (e.g. with --list-gpus)
    bool no_daemon = false;
    bool force = false;               // re-process inputs carrying an SR marker
                                      // (default: such inputs are skipped)
    bool tta_mode = false;
    bool tta_mode_explicit = false;
    bool double_upscale = false;
    bool double_upscale_explicit = false;
    std::string filename_template;
    bool filename_template_explicit = false;
    bool skip_existing = false;
    std::string overwrite_policy;
    bool overwrite_policy_explicit = false;
};

// `model {list, list-remote, download, import}`. One instance per nested
// subcommand (see cli_app.cpp) so each carries its own models_dir/repo.
struct Model {
    std::string subcommand;         // list / list-remote / download / import
    std::string models_dir;         // pre-filled by cli_app.cpp from default_models_dir()
    std::string source;             // "hf-mirror" / "hf" / "github", empty = locale default
    std::string repo;               // "owner/name", empty = default upstream
    std::vector<std::string> names; // download: model names from the manifest
    std::vector<std::string> files; // import: local .param/.bin paths
    bool names_only = false;        // list: one name per line, no header/sizes
                                    // (machine-readable; used by completions)
    bool json = false;              // one-shot JSON document / JSON-lines events
                                    // on stdout (desktop GUI + script consumers)
};

// `host {start, info}` — the coordination server phones pair with.
struct Host {
    std::string subcommand;         // start / info (bare `host` = start)
    uint16_t port = 9527;
    bool auto_approve = false;      // start: auto-approve pairing requests (testing/CI)
    std::string models_dir;         // pre-filled by cli_app.cpp from default_models_dir()
    bool json = false;              // JSON events on stdout; logs/prompts to stderr
};

// `daemon {start, stop, status}` — the local warm-engine daemon.
struct Daemon {
    std::string subcommand;         // start / stop / status (bare `daemon` = start)
    std::string model_name;
    std::string models_dir;         // pre-filled by cli_app.cpp from default_models_dir()
    std::string socket_path;        // empty = default_serve_socket_path()
    int gpu_id = -1;                // -1 = auto, >= 0 = explicit Vulkan GPU index
    bool force_cpu = false;
    bool foreground = false;
    int idle_timeout_s = 600;       // exit after this many idle seconds (0 = never)
    bool json = false;              // stop/status: one-shot JSON document on stdout
};

// `completions <bash|zsh|fish>` — emit a shell completion script to stdout,
// or with -i/--install write it into the shell's user completion directory.
struct Completions {
    std::string shell;              // bash / zsh / fish
    bool install = false;           // write to the standard dir instead of printing
};

}  // namespace args
