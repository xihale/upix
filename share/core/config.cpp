#include "config.hpp"
#include "utils/logger.hpp"
#include "utils/yyjson_helpers.hpp"
#include <fstream>
#include <sstream>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_set>

namespace upix::detail {

template <>
struct JsonMeta<EncoderOptions> {
    static constexpr std::tuple fields{
        JsonField{"png_level", &EncoderOptions::png_level},
        JsonField{"jpeg_subsampling", &EncoderOptions::jpeg_subsampling},
        JsonField{"webp_method", &EncoderOptions::webp_method},
        JsonField{"webp_lossless", &EncoderOptions::webp_lossless},
        JsonField{"avif_speed", &EncoderOptions::avif_speed},
        JsonField{"avif_subsampling", &EncoderOptions::avif_subsampling},
        JsonField{"avif_threads", &EncoderOptions::avif_threads},
        JsonField{"bit_depth", &EncoderOptions::bit_depth},
    };
};

template <>
struct JsonMeta<ProcessingConfig> {
    static constexpr std::tuple fields{
        JsonField{"tile_size", &ProcessingConfig::tile_size},
        JsonField{"tile_overlap", &ProcessingConfig::tile_overlap},
        JsonField{"batch_size", &ProcessingConfig::batch_size},
        JsonField{"auto_tile_size", &ProcessingConfig::auto_tile_size},
        JsonField{"min_tile_size", &ProcessingConfig::min_tile_size},
        JsonField{"max_tile_size", &ProcessingConfig::max_tile_size},
        JsonField{"use_gpu", &ProcessingConfig::use_gpu},
        JsonField{"gpu_id", &ProcessingConfig::gpu_id},
        JsonField{"gpu_ids", &ProcessingConfig::gpu_ids},
        JsonField{"model_name", &ProcessingConfig::model_name},
        JsonField{"output_format", &ProcessingConfig::output_format},
        JsonField{"output_quality", &ProcessingConfig::output_quality},
        JsonField{"bit_depth", &ProcessingConfig::bit_depth},
        JsonField{"encoder", &ProcessingConfig::encoder},
        JsonField{"filename_template", &ProcessingConfig::filename_template},
        JsonField{"overwrite_policy", &ProcessingConfig::overwrite_policy},
        JsonField{"output_scale", &ProcessingConfig::output_scale},
        JsonField{"output_width", &ProcessingConfig::output_width},
        JsonField{"output_height", &ProcessingConfig::output_height},
        JsonField{"resize_filter", &ProcessingConfig::resize_filter},
        JsonField{"tta_mode", &ProcessingConfig::tta_mode},
        JsonField{"double_upscale", &ProcessingConfig::double_upscale},
    };
};

} // namespace upix::detail

namespace upix {

namespace {

// Locale-independent ASCII helpers matching C-locale isspace()/tolower()
// exactly (0x09-0x0D + 0x20, A-Z), so the normalization helpers stay constexpr.
constexpr auto ascii_tolower(unsigned char ch) -> char {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a')
                                    : static_cast<char>(ch);
}
constexpr auto ascii_isspace(unsigned char ch) -> bool {
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

constexpr auto normalize_output_extension(std::string_view format) -> std::string {
    if (format == "jpeg") {
        return "jpg";
    }
    if (format == "tif") {
        return "tiff";
    }
    return std::string(format);
}

} // namespace

auto normalize_output_format(std::string_view format) -> std::string {
    std::string normalized;
    normalized.reserve(format.size());
    for (char raw : format) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        if (raw == '.' || ascii_isspace(ch)) {
            continue;
        }
        normalized += ascii_tolower(ch);
    }
    return normalized;
}

auto resolve_output_path(
    const std::filesystem::path& requested_path,
    const ProcessingConfig& config
) -> std::filesystem::path {
    const std::string normalized_format = normalize_output_format(config.output_format);
    if (normalized_format.empty()) {
        return requested_path;
    }

    std::filesystem::path resolved = requested_path;
    const std::string extension = normalize_output_extension(normalized_format);
    resolved.replace_extension("." + extension);
    return resolved;
}

auto ProcessingConfig::load(const std::filesystem::path& path) -> std::expected<ProcessingConfig, std::string> {

    std::ifstream file(path);
    if (!file.is_open()) {
        return std::unexpected("Cannot open config file: " + path.string());
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string json = buffer.str();

    std::string parse_err;
    auto doc = detail::parse_json_object(json, parse_err);
    if (!doc) {
        return std::unexpected("Failed to parse config JSON: " + parse_err);
    }
    yyjson_val* root = yyjson_doc_get_root(doc.get());

    ProcessingConfig config;
    if (!detail::read_json_object(root, config, parse_err)) {
        return std::unexpected("Failed to parse config JSON: " + parse_err);
    }
    config.output_format = normalize_output_format(config.output_format);
    if (config.bit_depth != BitDepth::Auto && config.encoder.bit_depth == BitDepth::Auto) {
        config.encoder.bit_depth = config.bit_depth;
    } else if (config.encoder.bit_depth != BitDepth::Auto && config.bit_depth == BitDepth::Auto) {
        config.bit_depth = config.encoder.bit_depth;
    }

    return config;
}

auto ProcessingConfig::to_json() const -> std::string {
    detail::YyjsonMutDocPtr doc{yyjson_mut_doc_new(nullptr)};
    if (!doc) {
        return {};
    }
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    if (!root) {
        return {};
    }
    yyjson_mut_doc_set_root(doc.get(), root);
    if (!detail::write_json_object(doc.get(), root, *this)) {
        return {};
    }
    size_t len = 0;
    detail::YyjsonStrPtr raw{yyjson_mut_write(doc.get(), YYJSON_WRITE_NOFLAG, &len)};
    if (!raw) {
        return {};
    }
    return std::string(raw.get(), len);
}

auto ProcessingConfig::validate() const -> std::vector<std::string> {
    std::vector<std::string> errors;

    if (tile_size < kTileSizeMin || tile_size > kTileSizeMax) {
        errors.push_back("tile_size must be between 16 and 2048");
    }

    if (tile_overlap < 0 || tile_overlap >= tile_size / 2) {
        errors.push_back("tile_overlap must be between 0 and tile_size/2");
    }

    if (batch_size < kBatchSizeMin || batch_size > kBatchSizeMax) {
        errors.push_back("batch_size must be between 1 and 64");
    }

    if (gpu_id < -1 || gpu_id > kGpuIdMax) {
        errors.push_back(std::format("gpu_id must be -1 (auto) or between 0 and {}", kGpuIdMax));
    }

    if (!gpu_ids.empty()) {
        std::unordered_set<int> seen;
        seen.reserve(gpu_ids.size());
        for (int id : gpu_ids) {
            if (id < 0 || id > kGpuIdMax) {
                errors.push_back(std::format(
                    "gpu_ids entries must be between 0 and {} (got {})", kGpuIdMax, id));
                break;
            }
            if (!seen.insert(id).second) {
                errors.push_back(std::format("gpu_ids contains duplicate GPU index {}", id));
                break;
            }
        }
    }

    if (min_tile_size > max_tile_size) {
        errors.push_back("min_tile_size cannot exceed max_tile_size");
    }

    if (tile_size < min_tile_size || tile_size > max_tile_size) {
        errors.push_back("tile_size must be within [min_tile_size, max_tile_size]");
    }

    if (output_quality < 1 || output_quality > 100) {
        errors.push_back("output_quality must be between 1 and 100");
    }
    const std::string normalized_format = normalize_output_format(output_format);
    if (!normalized_format.empty() && !is_supported_output_format(normalized_format)) {
        errors.push_back("output_format must be one of: png, jpg, jpeg, webp, avif, tif, tiff, bmp, gif");
    }

    if (encoder.png_level < -1 || encoder.png_level > 9) {
        errors.push_back("encoder.png_level must be -1 (auto) or 0-9");
    }
    if (encoder.jpeg_subsampling != 420 && encoder.jpeg_subsampling != 422 &&
        encoder.jpeg_subsampling != 444) {
        errors.push_back("encoder.jpeg_subsampling must be 420, 422 or 444");
    }
    if (encoder.webp_method < -1 || encoder.webp_method > 6) {
        errors.push_back("encoder.webp_method must be -1 (auto) or 0-6");
    }
    if (encoder.avif_speed < 0 || encoder.avif_speed > 10) {
        errors.push_back("encoder.avif_speed must be between 0 and 10");
    }
    if (encoder.avif_subsampling != 420 && encoder.avif_subsampling != 444) {
        errors.push_back("encoder.avif_subsampling must be 420 or 444");
    }
    if (encoder.avif_threads < 0 || encoder.avif_threads > 64) {
        errors.push_back("encoder.avif_threads must be between 0 (auto) and 64");
    }
    auto is_valid_bit_depth = [](BitDepth d) {
        return d == BitDepth::Auto || d == BitDepth::Bit8 || d == BitDepth::Bit16;
    };
    if (!is_valid_bit_depth(bit_depth) || !is_valid_bit_depth(encoder.bit_depth)) {
        errors.push_back("bit_depth must be one of: auto, 8, 16");
    }

    if (!std::isfinite(output_scale) || output_scale < 0.0 ||
        output_scale > kOutputScaleMax) {
        errors.push_back("output_scale must be 0 (native) or between (0, 16]");
    }
    if (output_width < 0 || output_width > kOutputDimMax) {
        errors.push_back("output_width must be between 0 (auto) and 16384");
    }
    if (output_height < 0 || output_height > kOutputDimMax) {
        errors.push_back("output_height must be between 0 (auto) and 16384");
    }
    if (output_scale > 0.0 && (output_width > 0 || output_height > 0)) {
        errors.push_back("output_scale cannot be combined with output_width or output_height");
    }
    if (!resize_filter.empty()) {
        std::string norm_filter;
        norm_filter.reserve(resize_filter.size());
        for (char c : resize_filter) {
            norm_filter += ascii_tolower(static_cast<unsigned char>(c));
        }
        if (norm_filter != "lanczos" && norm_filter != "lanczos3" &&
            norm_filter != "bicubic") {
            errors.push_back("resize_filter must be one of: lanczos, lanczos3, bicubic");
        }
    }

    if (overwrite_policy != OverwritePolicy::Overwrite &&
        overwrite_policy != OverwritePolicy::Skip &&
        overwrite_policy != OverwritePolicy::Rename) {
        errors.push_back("overwrite_policy must be one of: overwrite, skip, rename");
    }

    if (!filename_template.empty()) {
        if (filename_template.find('\0') != std::string::npos ||
            filename_template.find('/') != std::string::npos ||
            filename_template.find('\\') != std::string::npos ||
            filename_template.find("..") != std::string::npos) {
            errors.push_back(
                "filename_template must not contain path separators or '..' traversal");
        } else {
            bool has_usable_char = false;
            for (char raw : filename_template) {
                const unsigned char ch = static_cast<unsigned char>(raw);
                if (ch >= 0x80 || (!ascii_isspace(ch) && raw != '.')) {
                    has_usable_char = true;
                    break;
                }
            }
            if (!has_usable_char) {
                errors.push_back("filename_template must not expand to an empty stem");
            }
        }
    }

    return errors;
}

auto parse_gpu_id_spec(std::string_view spec) -> std::expected<ParsedGpuSpec, std::string> {
    auto trim = [](std::string_view sv) -> std::string_view {
        size_t start = 0;
        while (start < sv.size() && ascii_isspace(static_cast<unsigned char>(sv[start]))) {
            ++start;
        }
        size_t end = sv.size();
        while (end > start && ascii_isspace(static_cast<unsigned char>(sv[end - 1]))) {
            --end;
        }
        return sv.substr(start, end - start);
    };

    const std::string_view trimmed = trim(spec);
    if (trimmed.empty()) {
        return std::unexpected("GPU ID specification must not be empty");
    }

    std::string lower;
    lower.reserve(trimmed.size());
    for (char ch : trimmed) {
        lower += ascii_tolower(static_cast<unsigned char>(ch));
    }
    if (lower == "auto") {
        ParsedGpuSpec out;
        out.gpu_id = -1;
        out.auto_multi_gpu = true;
        return out;
    }

    const bool is_list = trimmed.find(',') != std::string_view::npos;
    if (!is_list) {
        int val = 0;
        const char* begin = trimmed.data();
        const char* end = begin + trimmed.size();
        const auto [ptr, ec] = std::from_chars(begin, end, val);
        if (ec != std::errc{} || ptr != end) {
            return std::unexpected(std::format(
                "Invalid GPU ID '{}': expected -1, a GPU index (0..{}), a comma-separated list (e.g. 0,1), or 'auto'",
                trimmed, kGpuIdMax));
        }
        if (val < -1 || val > kGpuIdMax) {
            return std::unexpected(std::format(
                "GPU index {} is out of range (expected -1 or 0..{})", val, kGpuIdMax));
        }
        ParsedGpuSpec out;
        out.gpu_id = val;
        return out;
    }

    ParsedGpuSpec out;
    std::unordered_set<int> seen;
    size_t pos = 0;
    while (true) {
        const size_t comma = trimmed.find(',', pos);
        const std::string_view raw_token = comma == std::string_view::npos
            ? trimmed.substr(pos)
            : trimmed.substr(pos, comma - pos);
        const std::string_view token = trim(raw_token);
        if (token.empty()) {
            return std::unexpected(std::format(
                "Invalid GPU ID list '{}': empty entry between commas", trimmed));
        }
        if (token.front() == '-') {
            return std::unexpected(std::format(
                "Invalid GPU ID list '{}': negative index '{}' cannot be mixed into a GPU list",
                trimmed, token));
        }
        int val = 0;
        const char* begin = token.data();
        const char* end = begin + token.size();
        const auto [ptr, ec] = std::from_chars(begin, end, val);
        if (ec != std::errc{} || ptr != end) {
            return std::unexpected(std::format(
                "Invalid GPU ID '{}' in list '{}': expected non-negative integer (0..{})",
                token, trimmed, kGpuIdMax));
        }
        if (val < 0 || val > kGpuIdMax) {
            return std::unexpected(std::format(
                "GPU index {} in list '{}' is out of range (expected 0..{})",
                val, trimmed, kGpuIdMax));
        }
        if (!seen.insert(val).second) {
            return std::unexpected(std::format(
                "Duplicate GPU index {} in list '{}'", val, trimmed));
        }
        out.gpu_ids.push_back(val);
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }

    if (out.gpu_ids.size() == 1) {
        out.gpu_id = out.gpu_ids.front();
        out.gpu_ids.clear();
    } else {
        out.gpu_id = out.gpu_ids.front();
    }
    return out;
}

auto resolve_batch_gpu_targets(const ProcessingConfig& config, std::span<const DeviceCapability> devices)
    -> std::expected<std::vector<int>, std::string> {
    std::vector<const DeviceCapability*> vulkan_gpus;
    for (const auto& d : devices) {
        if (d.type == DeviceType::GPU_VULKAN && d.device_index >= 0) {
            vulkan_gpus.push_back(&d);
        }
    }

    const std::vector<int> explicit_ids = config.effective_gpu_ids();
    if (!explicit_ids.empty()) {
        if (vulkan_gpus.empty()) {
            return std::unexpected(std::format(
                "Vulkan GPU index {} requested, but no Vulkan GPUs are available",
                explicit_ids.front()));
        }
        std::unordered_set<int> available;
        available.reserve(vulkan_gpus.size());
        int max_idx = 0;
        for (const auto* gpu : vulkan_gpus) {
            available.insert(gpu->device_index);
            max_idx = std::max(max_idx, gpu->device_index);
        }
        for (int requested : explicit_ids) {
            if (!available.contains(requested)) {
                return std::unexpected(std::format(
                    "Vulkan GPU index {} is out of range (available: 0..{})",
                    requested, max_idx));
            }
        }
        return explicit_ids;
    }

    if (config.auto_multi_gpu) {
        if (vulkan_gpus.empty()) {
            return std::vector<int>{-1};
        }
        std::vector<int> discrete;
        std::vector<int> integrated;
        std::vector<int> other;
        for (const auto* gpu : vulkan_gpus) {
            if (gpu->vulkan_device_type == 0) {
                discrete.push_back(gpu->device_index);
            } else if (gpu->vulkan_device_type == 1) {
                integrated.push_back(gpu->device_index);
            } else {
                other.push_back(gpu->device_index);
            }
        }
        if (!discrete.empty()) {
            return discrete;
        }
        if (!integrated.empty()) {
            return integrated;
        }
        return other;
    }

    return std::vector<int>{-1};
}

auto resolve_output_dimensions(int input_width, int input_height, int native_scale,
                               const ProcessingConfig& config) -> std::expected<ResolvedOutputSize, std::string> {
    if (input_width <= 0 || input_height <= 0 || native_scale <= 0) {
        return std::unexpected("invalid input dimensions or model scale factor");
    }
    const auto cfg_errors = config.validate();
    if (!cfg_errors.empty()) {
        return std::unexpected(cfg_errors.front());
    }

    const int64_t pass1_w64 = static_cast<int64_t>(input_width) * native_scale;
    const int64_t pass1_h64 = static_cast<int64_t>(input_height) * native_scale;
    if (pass1_w64 <= 0 || pass1_h64 <= 0 ||
        pass1_w64 > std::numeric_limits<int>::max() ||
        pass1_h64 > std::numeric_limits<int>::max()) {
        return std::unexpected("native upscaled dimensions exceed integer range");
    }

    int64_t native_w64 = pass1_w64;
    int64_t native_h64 = pass1_h64;
    int64_t neural_scale64 = native_scale;
    if (config.double_upscale) {
        if (pass1_w64 > kOutputDimMax || pass1_h64 > kOutputDimMax) {
            return std::unexpected(std::format(
                "intermediate two-pass dimensions {}x{} exceed maximum edge limit ({} px)",
                pass1_w64, pass1_h64, kOutputDimMax));
        }
        if (native_scale > std::numeric_limits<int64_t>::max() / native_scale ||
            pass1_w64 > std::numeric_limits<int64_t>::max() / native_scale ||
            pass1_h64 > std::numeric_limits<int64_t>::max() / native_scale) {
            return std::unexpected("two-pass upscaled dimensions exceed integer range");
        }
        neural_scale64 = static_cast<int64_t>(native_scale) * native_scale;
        native_w64 = pass1_w64 * native_scale;
        native_h64 = pass1_h64 * native_scale;
        if (native_w64 <= 0 || native_h64 <= 0 ||
            native_w64 > std::numeric_limits<int>::max() ||
            native_h64 > std::numeric_limits<int>::max()) {
            return std::unexpected("two-pass upscaled dimensions exceed integer range");
        }
        if (native_w64 > kOutputDimMax || native_h64 > kOutputDimMax) {
            return std::unexpected(std::format(
                "two-pass upscaled dimensions {}x{} exceed maximum edge limit ({} px)",
                native_w64, native_h64, kOutputDimMax));
        }
    }

    if (!config.has_custom_output_size()) {
        return ResolvedOutputSize{
            .width = static_cast<int>(native_w64),
            .height = static_cast<int>(native_h64),
            .effective_scale = static_cast<double>(neural_scale64),
            .needs_resize = false,
        };
    }

    int64_t dst_w64 = 0;
    int64_t dst_h64 = 0;
    double effective_scale = static_cast<double>(neural_scale64);

    if (config.output_scale > 0.0) {
        dst_w64 = std::max<int64_t>(
            1, std::llround(static_cast<double>(input_width) * config.output_scale));
        dst_h64 = std::max<int64_t>(
            1, std::llround(static_cast<double>(input_height) * config.output_scale));
        effective_scale = config.output_scale;
    } else if (config.output_width > 0 && config.output_height > 0) {
        dst_w64 = config.output_width;
        dst_h64 = config.output_height;
        effective_scale = std::sqrt(
            (static_cast<double>(dst_w64) * static_cast<double>(dst_h64)) /
            (static_cast<double>(input_width) * static_cast<double>(input_height)));
    } else if (config.output_width > 0) {
        dst_w64 = config.output_width;
        dst_h64 = std::max<int64_t>(
            1, std::llround(static_cast<double>(input_height) *
                            static_cast<double>(config.output_width) /
                            static_cast<double>(input_width)));
        effective_scale = static_cast<double>(dst_w64) / static_cast<double>(input_width);
    } else {
        dst_h64 = config.output_height;
        dst_w64 = std::max<int64_t>(
            1, std::llround(static_cast<double>(input_width) *
                            static_cast<double>(config.output_height) /
                            static_cast<double>(input_height)));
        effective_scale = static_cast<double>(dst_h64) / static_cast<double>(input_height);
    }

    if (dst_w64 <= 0 || dst_h64 <= 0 ||
        dst_w64 > kOutputDimMax || dst_h64 > kOutputDimMax) {
        return std::unexpected(std::format(
            "resolved output dimensions {}x{} exceed maximum edge limit ({} px)",
            dst_w64, dst_h64, kOutputDimMax));
    }

    const bool needs_resize = (dst_w64 != native_w64 || dst_h64 != native_h64);
    return ResolvedOutputSize{
        .width = static_cast<int>(dst_w64),
        .height = static_cast<int>(dst_h64),
        .effective_scale = effective_scale,
        .needs_resize = needs_resize,
    };
}

auto overwrite_policy_to_string(OverwritePolicy policy) -> std::string_view {
    switch (policy) {
        case OverwritePolicy::Overwrite: return "overwrite";
        case OverwritePolicy::Skip: return "skip";
        case OverwritePolicy::Rename: return "rename";
    }
    return "overwrite";
}

auto parse_overwrite_policy(std::string_view value) -> std::optional<OverwritePolicy> {
    size_t start = 0;
    while (start < value.size() && ascii_isspace(static_cast<unsigned char>(value[start]))) {
        ++start;
    }
    size_t end = value.size();
    while (end > start && ascii_isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    std::string norm;
    norm.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        norm += ascii_tolower(static_cast<unsigned char>(value[i]));
    }
    if (norm == "overwrite") return OverwritePolicy::Overwrite;
    if (norm == "skip") return OverwritePolicy::Skip;
    if (norm == "rename") return OverwritePolicy::Rename;
    return std::nullopt;
}

auto sanitize_model_for_filename(std::string_view model) -> std::string {
    std::string out;
    out.reserve(model.size());
    for (char c : model) {
        switch (c) {
            case '/': case '\\': case ' ': case '\t':
                out += '_';
                break;
            default:
                out += c;
        }
    }
    return out.empty() ? "model" : out;
}

auto template_uses_dimensions(std::string_view tmpl) -> bool {
    return tmpl.find("{w}") != std::string_view::npos ||
           tmpl.find("{h}") != std::string_view::npos;
}

namespace {

auto sanitize_filename_stem(std::string_view raw) -> std::string {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char ch = static_cast<unsigned char>(c);
        // Preserve all multi-byte UTF-8 / Unicode bytes verbatim.
        if (ch >= 0x80) {
            out += c;
            continue;
        }
        // Strip control chars, path separators, and OS-forbidden characters.
        if (ch < 0x20 || ch == 0x7F ||
            c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            continue;
        }
        out += c;
    }
    // Strip any ".." traversal segments.
    for (;;) {
        const size_t pos = out.find("..");
        if (pos == std::string::npos) break;
        out.erase(pos, 2);
    }
    // Trim leading/trailing ASCII whitespace and dots.
    size_t start = 0;
    while (start < out.size() &&
           (ascii_isspace(static_cast<unsigned char>(out[start])) || out[start] == '.')) {
        ++start;
    }
    size_t end = out.size();
    while (end > start &&
           (ascii_isspace(static_cast<unsigned char>(out[end - 1])) || out[end - 1] == '.')) {
        --end;
    }
    return out.substr(start, end - start);
}

auto format_scale_token(double scale) -> std::string {
    if (!std::isfinite(scale) || scale <= 0.0) {
        return {};
    }
    const double rounded = std::round(scale);
    if (std::abs(scale - rounded) < 1e-6) {
        return std::to_string(static_cast<long long>(rounded));
    }
    std::string s = std::format("{:.2f}", scale);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

} // namespace

auto format_output_filename(
    std::string_view tmpl,
    const FilenameTemplateContext& ctx
) -> std::string {
    const std::string safe_stem = sanitize_filename_stem(ctx.stem);
    const std::string fallback_stem = safe_stem.empty() ? std::string("output") : safe_stem;
    if (tmpl.empty()) {
        return fallback_stem;
    }

    const std::string safe_model = sanitize_filename_stem(
        sanitize_model_for_filename(ctx.model));
    const std::string scale_str = format_scale_token(ctx.scale);
    const std::string w_str = ctx.width > 0 ? std::to_string(ctx.width) : std::string{};
    const std::string h_str = ctx.height > 0 ? std::to_string(ctx.height) : std::string{};

    std::string expanded;
    expanded.reserve(tmpl.size() + fallback_stem.size() + safe_model.size());
    size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl[i] == '{') {
            const size_t close = tmpl.find('}', i + 1);
            if (close != std::string_view::npos) {
                const std::string_view token = tmpl.substr(i + 1, close - (i + 1));
                if (token == "stem") {
                    expanded += fallback_stem;
                    i = close + 1;
                    continue;
                }
                if (token == "model") {
                    expanded += safe_model.empty() ? std::string("model") : safe_model;
                    i = close + 1;
                    continue;
                }
                if (token == "scale") {
                    expanded += scale_str;
                    i = close + 1;
                    continue;
                }
                if (token == "w") {
                    expanded += w_str;
                    i = close + 1;
                    continue;
                }
                if (token == "h") {
                    expanded += h_str;
                    i = close + 1;
                    continue;
                }
                // Unknown token: keep verbatim.
                expanded.append(tmpl.substr(i, close - i + 1));
                i = close + 1;
                continue;
            }
        }
        expanded += tmpl[i];
        ++i;
    }

    std::string cleaned = sanitize_filename_stem(expanded);
    return cleaned.empty() ? fallback_stem : cleaned;
}

auto resolve_unique_output_path(const std::filesystem::path& path)
    -> std::filesystem::path {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return path;
    }
    const fs::path dir = path.parent_path();
    const std::string stem = path.stem().string();
    const std::string ext = path.extension().string();
    for (int n = 2; n < 100000; ++n) {
        fs::path candidate = dir / (stem + "_" + std::to_string(n) + ext);
        ec.clear();
        if (!fs::exists(candidate, ec)) {
            return candidate;
        }
    }
    return path;
}

} // namespace upix
