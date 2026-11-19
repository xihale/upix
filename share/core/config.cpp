#include "config.hpp"
#include "utils/logger.hpp"
#include "utils/yyjson_helpers.hpp"
#include <fstream>
#include <sstream>
#include <cctype>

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
        JsonField{"model_name", &ProcessingConfig::model_name},
        JsonField{"output_format", &ProcessingConfig::output_format},
        JsonField{"output_quality", &ProcessingConfig::output_quality},
        JsonField{"encoder", &ProcessingConfig::encoder},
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

auto ProcessingConfig::load(const std::filesystem::path& path)
    -> expected<ProcessingConfig, std::string> {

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

    return config;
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
        errors.push_back("output_format must be one of: png, jpg, jpeg, webp, avif");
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

    return errors;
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

} // namespace upix
