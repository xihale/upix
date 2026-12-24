#pragma once

#include <algorithm>
#include <string>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>
#include "utils/expected.hpp"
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
inline constexpr double kOutputScaleMax = 16.0;
inline constexpr int kOutputDimMax = 16384;

// Supported normalized output formats.
inline constexpr std::array<std::string_view, 8> kSupportedOutputFormats{
    "png", "jpg", "jpeg", "webp", "avif", "tif", "tiff", "bmp"};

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

    // 模型设置
    std::string model_name;

    // 输出设置
    int output_quality = kDefaultOutputQuality;
    std::string output_format;
    EncoderOptions encoder;

    // 输出尺寸设置（0 = 使用模型原生倍率，不执行后处理缩放）
    double output_scale = 0.0;
    int output_width = 0;
    int output_height = 0;
    std::string resize_filter = "lanczos";

    constexpr auto has_custom_output_size() const noexcept -> bool {
        return output_scale > 0.0 || output_width > 0 || output_height > 0;
    }

    // 从 JSON 文件加载
    static auto load(const std::filesystem::path& path)
        -> expected<ProcessingConfig, std::string>;

    // 验证配置
    auto validate() const -> std::vector<std::string>;
};

// Resolve target output dimensions from input size, native model scale, and
// ProcessingConfig sizing fields. When resolved dimensions match the native
// model output, `needs_resize` is false so streaming encoders stay active.
auto resolve_output_dimensions(
    int input_width,
    int input_height,
    int native_scale,
    const ProcessingConfig& config
) -> expected<ResolvedOutputSize, std::string>;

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
    return {};
}

// Default output location when none was given: `img.png` → `img_<model>.png`
// (sibling, input extension kept when it is a known output format, else
// .png); directory input `shots/` → `shots_<model>/` next to it. Single
// source for the CLI and for desktop single-file runs.
inline auto derive_default_output(const std::string& input_path,
                                  const std::string& model_name,
                                  bool input_is_dir) -> std::string {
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
    fs::path out = in.parent_path() / (in.stem().string() + tag + ext);
    return out.string();
}

} // namespace upix

#include "core/tile_optimizer.hpp"
