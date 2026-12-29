// Canonical option-value choice tables shared by CLI11 validators
// (cli_app_upscale.cpp, cli_app_model.cpp) and dynamic shell completion
// (cmd_complete.cpp) so accepted values and Tab candidates never drift.
#pragma once

#include <array>
#include <charconv>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cli_options {

struct OptionChoice {
    std::string_view value;
    std::string_view description;
};

inline constexpr std::array<OptionChoice, 9> kOutputFormatChoices{{
    {"png", "lossless"},
    {"jpg", "quality 1-100"},
    {"jpeg", "quality 1-100"},
    {"webp", "quality 1-100"},
    {"avif", "needs system libavif"},
    {"tif", "lossless LZW"},
    {"tiff", "lossless LZW"},
    {"bmp", "uncompressed 24/32-bit"},
    {"gif", "animated/indexed 256-color"},
}};

inline constexpr std::array<OptionChoice, 3> kJpegSubsamplingChoices{{
    {"420", "default"},
    {"422", ""},
    {"444", "best chroma"},
}};

inline constexpr std::array<OptionChoice, 2> kAvifSubsamplingChoices{{
    {"420", "default"},
    {"444", "best chroma"},
}};

inline constexpr std::array<OptionChoice, 3> kBitDepthChoices{{
    {"auto", "match input (default)"},
    {"8", "8-bit per channel"},
    {"16", "16-bit per channel"},
}};

inline constexpr std::array<OptionChoice, 3> kOverwritePolicyChoices{{
    {"overwrite", "replace existing file (default)"},
    {"skip", "skip if output exists"},
    {"rename", "append suffix if output exists"},
}};

inline constexpr std::array<OptionChoice, 3> kResizeFilterChoices{{
    {"lanczos", "Lanczos3 (default)"},
    {"lanczos3", "Lanczos3"},
    {"bicubic", "Bicubic"},
}};

inline constexpr std::array<OptionChoice, 3> kModelSourceChoices{{
    {"hf-mirror", "Hugging Face mirror (China)"},
    {"hf", "Hugging Face"},
    {"github", "GitHub Releases"},
}};

inline auto option_choice_strings(std::span<const OptionChoice> choices) -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(choices.size());
    for (const auto& c : choices) {
        out.emplace_back(c.value);
    }
    return out;
}

inline auto option_choice_ints(std::span<const OptionChoice> choices) -> std::vector<int> {
    std::vector<int> out;
    out.reserve(choices.size());
    for (const auto& c : choices) {
        int v = 0;
        const auto [ptr, ec] = std::from_chars(c.value.data(), c.value.data() + c.value.size(), v);
        if (ec == std::errc{} && ptr == c.value.data() + c.value.size()) {
            out.push_back(v);
        }
    }
    return out;
}

}  // namespace cli_options
