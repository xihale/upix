#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <expected>
#include "utils/encoder_options.hpp"
#include "engine.hpp"

namespace upix {

// Compile-time defaults and validation bounds shared by ProcessingConfig,
// the JSON loader shape, and validate(). Single source of truth.
inline constexpr int kDefaultTileSize = 256;
inline constexpr int kDefaultTileOverlap = 16;
inline constexpr int kDefaultBatchSize = 1;
inline constexpr int kDefaultMinTileSize = 64;
inline constexpr int kDefaultMaxTileSize = 512;
inline constexpr int kDefaultOutputQuality = 90;

inline constexpr int kTileSizeMin = 16;
inline constexpr int kTileSizeMax = 2048;
inline constexpr int kBatchSizeMin = 1;
inline constexpr int kBatchSizeMax = 64;
inline constexpr int kGpuIdMax = 64;
inline constexpr double kOutputScaleMax = 16.0;
inline constexpr int kOutputDimMax = 16384;

// Supported normalized output formats.
inline constexpr std::array<std::string_view, 9> kSupportedOutputFormats{
    "png", "jpg", "jpeg", "webp", "avif", "tif", "tiff", "bmp", "gif"};

// Behavior when an output file already exists on disk.
enum class OverwritePolicy {
    Overwrite,
    Skip,
    Rename,
};

auto overwrite_policy_to_string(OverwritePolicy policy) -> std::string_view;
auto parse_overwrite_policy(std::string_view value) -> std::optional<OverwritePolicy>;

// Context for expanding filename templates ({stem}, {model}, {scale}, {w}, {h}).
struct FilenameTemplateContext {
    std::string_view stem{};
    std::string_view model{};
    double scale = 0.0;
    int width = 0;
    int height = 0;
};

// Resolved post-upscale target dimensions for a single image.
struct ResolvedOutputSize {
    int width = 0;
    int height = 0;
    double effective_scale = 1.0;
    bool needs_resize = false;
};

// 处理配置
struct ProcessingConfig {
    // 瓦片设置
    int tile_size = kDefaultTileSize;
    int tile_overlap = kDefaultTileOverlap;
    bool auto_tile_size = false;
    int min_tile_size = kDefaultMinTileSize;
    int max_tile_size = kDefaultMaxTileSize;

    // 批处理设置
    int batch_size = kDefaultBatchSize;

    // 性能设置
    bool use_gpu = true;
    int gpu_id = -1;
    // Explicit multi-GPU list (e.g. from `-g 0,1` or JSON `"gpu_ids": [0, 1]`).
    // Empty means fall back to `gpu_id` (or auto-select when `gpu_id == -1`).
    std::vector<int> gpu_ids;
    // True when `-g auto` requested automatic multi-GPU selection across
    // eligible Vulkan devices (preferring discrete GPUs on hybrid hosts).
    bool auto_multi_gpu = false;

    // 模型设置
    std::string model_name;

    // 输出设置
    int output_quality = kDefaultOutputQuality;
    std::string output_format;
    BitDepth bit_depth = BitDepth::Auto;
    EncoderOptions encoder;
    std::string filename_template;
    OverwritePolicy overwrite_policy = OverwritePolicy::Overwrite;

    // 输出尺寸设置（0 = 使用模型原生倍率，不执行后处理缩放）
    double output_scale = 0.0;
    int output_width = 0;
    int output_height = 0;
    std::string resize_filter = "lanczos";

    // 画质与多轮超分设置
    bool tta_mode = false;
    bool double_upscale = false;

    constexpr auto has_custom_output_size() const noexcept -> bool {
        return output_scale > 0.0 || output_width > 0 || output_height > 0;
    }

    auto has_explicit_gpu_selection() const noexcept -> bool {
        return !gpu_ids.empty() || gpu_id >= 0;
    }

    auto primary_gpu_id() const noexcept -> int {
        return !gpu_ids.empty() ? gpu_ids.front() : gpu_id;
    }

    auto effective_gpu_ids() const -> std::vector<int> {
        if (!gpu_ids.empty()) {
            return gpu_ids;
        }
        if (gpu_id >= 0) {
            return {gpu_id};
        }
        return {};
    }

    // 从 JSON 文件加载
    static auto load(const std::filesystem::path& path) -> std::expected<ProcessingConfig, std::string>;

    // 序列化为 JSON 字符串
    auto to_json() const -> std::string;

    // 验证配置
    auto validate() const -> std::vector<std::string>;
};

// Parsed result of CLI `-g/--gpu-id` specification (`-1`, `0`, `0,1,2`, `auto`).
struct ParsedGpuSpec {
    int gpu_id = -1;
    std::vector<int> gpu_ids;
    bool auto_multi_gpu = false;
};

// Parse `-g/--gpu-id` string: accepts `-1`, a single non-negative integer
// (`0..kGpuIdMax`), a comma-separated list of unique non-negative integers
// (`0,1,2`), or `auto`. Rejects empty tokens, negative indices in lists,
// duplicates, and out-of-range indices.
auto parse_gpu_id_spec(std::string_view spec) -> std::expected<ParsedGpuSpec, std::string>;

// Resolve target Vulkan GPU device indices from ProcessingConfig and the
// enumerated devices. Validates explicit indices against available Vulkan GPUs;
// for `auto_multi_gpu`, selects all discrete Vulkan GPUs (or falls back to
// integrated/other Vulkan GPUs when no discrete GPU is present); for default
// single-GPU auto (`gpu_id == -1`, `gpu_ids` empty, `!auto_multi_gpu`), returns
// `{-1}`.
auto resolve_batch_gpu_targets(const ProcessingConfig& config, std::span<const DeviceCapability> devices)
    -> std::expected<std::vector<int>, std::string>;

// Resolve target output dimensions from input size, native model scale, and
// ProcessingConfig sizing fields. When resolved dimensions match the native
// model output, `needs_resize` is false so streaming encoders stay active.
auto resolve_output_dimensions(int input_width, int input_height, int native_scale,
                               const ProcessingConfig& config) -> std::expected<ResolvedOutputSize, std::string>;

// Output format helpers shared by CLI / Android.
auto normalize_output_format(std::string_view format) -> std::string;
constexpr auto is_supported_output_format(std::string_view format) -> bool {
    for (std::string_view candidate : kSupportedOutputFormats) {
        if (format == candidate) {
            return true;
        }
    }
    return false;
}

// Filesystem-safe tag from a model name ("Real-ESRGANv3-anime" stays as-is,
// separators/spaces become '_'). Used to derive default output filenames.
auto sanitize_model_for_filename(std::string_view model) -> std::string;

// Returns true if `tmpl` references `{w}` or `{h}` output-dimension tokens.
auto template_uses_dimensions(std::string_view tmpl) -> bool;

// Expand `{stem}`, `{model}`, `{scale}`, `{w}`, and `{h}` tokens in `tmpl`.
// Unknown tokens are kept verbatim; path separators, `..` traversal segments,
// control chars, and OS-forbidden chars are stripped while valid Unicode is
// preserved. Falls back to the sanitized input stem (or "output") if empty.
auto format_output_filename(
    std::string_view tmpl,
    const FilenameTemplateContext& ctx
) -> std::string;

// Return `path` if it does not exist on disk; otherwise append `_2`, `_3`, ...
// before the extension until an unused sibling path is found.
auto resolve_unique_output_path(const std::filesystem::path& path)
    -> std::filesystem::path;

auto resolve_output_path(
    const std::filesystem::path& requested_path,
    const ProcessingConfig& config
) -> std::filesystem::path;

// Infer output format ("png"/"jpg"/"webp"/"avif"/"tiff"/"bmp") from a file
// extension; "" if unknown. (Formerly CLI-only; the batch core needs it for
// the format-inference rule.)
inline auto infer_format_from_extension(const std::string& path) -> std::string {
    const auto dot = path.rfind('.');
    if (dot == std::string::npos) return {};
    std::string ext = path.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (ext == "png") return "png";
    if (ext == "jpg" || ext == "jpeg") return "jpg";
    if (ext == "webp") return "webp";
    if (ext == "avif") return "avif";
    if (ext == "tif" || ext == "tiff") return "tiff";
    if (ext == "bmp") return "bmp";
    if (ext == "gif") return "gif";
    return {};
}

// Default output location when none was given: `img.png` → `img_<model>.png`
// (sibling, input extension kept when it is a known output format, else
// .png); directory input `shots/` → `shots_<model>/` next to it. Single
// source for the CLI and for desktop single-file runs.
inline auto derive_default_output(const std::string& input_path,
                                  const std::string& model_name,
                                  bool input_is_dir,
                                  std::string_view filename_template = {},
                                  double scale = 0.0,
                                  int width = 0,
                                  int height = 0) -> std::string {
    namespace fs = std::filesystem;
    fs::path in(input_path);
    const std::string tag = "_" + sanitize_model_for_filename(model_name);

    if (input_is_dir) {
        // filename() of "shots/" is "shots"; of "/" is "" (rejected upstream).
        return (in.parent_path() / (in.filename().string() + tag)).string() + "/";
    }

    std::string ext = in.extension().string();
    if (ext.empty() || infer_format_from_extension(in.filename().string()).empty()) {
        ext = ".png";
    }
    if (!filename_template.empty()) {
        const std::string formatted = format_output_filename(
            filename_template,
            FilenameTemplateContext{
                .stem = in.stem().string(),
                .model = model_name,
                .scale = scale,
                .width = width,
                .height = height,
            });
        return (in.parent_path() / (formatted + ext)).string();
    }
    fs::path out = in.parent_path() / (in.stem().string() + tag + ext);
    return out.string();
}

namespace detail {
template <typename T>
struct JsonEnumTraits;

template <>
struct JsonEnumTraits<OverwritePolicy> {
    static auto to_string(OverwritePolicy v) -> std::string_view {
        return overwrite_policy_to_string(v);
    }
    static auto parse(std::string_view sv) -> std::optional<OverwritePolicy> {
        return parse_overwrite_policy(sv);
    }
};

template <>
struct JsonEnumTraits<BitDepth> {
    static auto to_string(BitDepth v) -> std::string_view {
        return bit_depth_to_string(v);
    }
    static auto parse(std::string_view sv) -> std::optional<BitDepth> {
        return parse_bit_depth(sv);
    }
};
} // namespace detail

} // namespace upix

#include "core/tile_optimizer.hpp"
