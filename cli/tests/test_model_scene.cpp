// Scene catalog conformance: every one of the 44 shipped models must
// classify to its documented scene (models/README.md "Use it for") and the
// recommended picks must be exactly the ones the README calls out. Also
// pins the normalization variants (underscore/space separators) and the
// ordering traps (Real-CUGAN's -denoise variants vs the 1x DeNoise net;
// x4plus-anime vs x4plus). Pure name-table test — needs no models dir.

#include "core/model_metadata.hpp"

#include <iostream>
#include <string>
#include <string_view>

namespace {

struct Case {
    std::string_view name;
    std::string_view scene;    // "" = must not classify
    bool recommended;
};

// The full release catalog (see models/README.md).
constexpr Case kCases[] = {
    // Real-ESRGAN v3 compacts — default recommendation in both apps.
    {"Real-ESRGANv3-anime-x2", "anime", true},
    {"Real-ESRGANv3-anime-x3", "anime", true},
    {"Real-ESRGANv3-anime-x4", "anime", true},
    {"Real-ESRGANv3-general-x4", "photo", true},
    // x4plus family.
    {"Real-ESRGAN-x4plus", "photo", true},
    {"Real-ESRGAN-x2plus", "photo", false},
    {"Real-ESRGAN-x4plus-anime", "anime", false},
    // Real-CUGAN se + pro, all six variants per generation.
    {"Real-CUGAN-conservative-x2", "anime", false},
    {"Real-CUGAN-conservative-x3", "anime", false},
    {"Real-CUGAN-denoise-x2", "anime", false},
    {"Real-CUGAN-denoise-x3", "anime", false},
    {"Real-CUGAN-no-denoise-x2", "anime", false},
    {"Real-CUGAN-no-denoise-x3", "anime", false},
    {"Real-CUGAN-pro-conservative-x2", "anime", false},
    {"Real-CUGAN-pro-conservative-x3", "anime", false},
    {"Real-CUGAN-pro-denoise-x2", "anime", false},
    {"Real-CUGAN-pro-denoise-x3", "anime", false},
    {"Real-CUGAN-pro-no-denoise-x2", "anime", false},
    {"Real-CUGAN-pro-no-denoise-x3", "anime", false},
    // Community photo models.
    {"NomosUni-Compact-x2", "photo", false},
    {"Parimg-Compact-x2", "photo", false},
    {"NomosUni-SPAN-x2", "photo", false},
    {"LSDIR-Compact-v2-x4", "photo", false},
    {"NomosUni-SPAN-x4", "photo", false},
    {"Nomos2-OTF-x4", "photo", false},
    {"Nomos8kSC-x4", "photo", false},
    {"NomosWebPhoto-RealPLKSR-x4", "photo", false},
    // 1x restoration nets.
    {"DeJPG-RealPLKSR-x1", "photo,restore", false},
    {"DeNoise-RealPLKSR-x1", "photo,restore", false},
    {"DeH264-RealPLKSR-x1", "video,restore", false},
    {"Archivist-Medium-Compact-x1", "anime,restore", true},
    {"Archivist-Rough-Compact-x1", "anime,restore", false},
    {"NES-Composite-RGB-Compact-x1", "game,restore", false},
    {"Genesis-Cleanup-Compact-x1", "game,restore", false},
    // Community anime restoration.
    {"HFA2k-x4", "anime", false},
    {"HFA2k-LUDVAE-SPAN-x2", "anime", false},
    {"ModernSpanimation-x2", "anime", false},
    // Community classics.
    {"UltraSharp-x4", "general", true},
    {"Remacri-x4", "general", true},
    {"AnimeSharp-x4", "anime", true},
    {"AnimeJaNai-v2-Compact-x2", "anime", false},
    {"NMKD-Siax-x4", "general", false},
    {"BSRGAN-x4", "photo", false},
    {"BSRGAN-x2", "photo", false},
};

int check(const Case& c) {
    const auto got = upix::classify_model_scene(c.name);
    if (got.scene != c.scene || got.recommended != c.recommended) {
        std::cerr << "FAIL " << c.name << ": scene=\"" << got.scene
                  << "\" recommended=" << got.recommended
                  << ", expected \"" << c.scene << "\"/" << c.recommended << "\n";
        return 1;
    }
    return 0;
}

}  // namespace

int main() {
    int failures = 0;
    for (const auto& c : kCases) failures += check(c);

    // Separator/case normalization must resolve every spelling (the Android
    // asset layout uses '_' before the scale, the CLI shell habit uses ' ').
    const auto spaced = upix::classify_model_scene("real cugan conservative x2");
    if (spaced.scene != "anime") {
        std::cerr << "FAIL space normalization: \"" << spaced.scene << "\"\n";
        failures++;
    }
    const auto underscored = upix::classify_model_scene("Real-ESRGANv3-anime_x4");
    if (underscored.scene != "anime" || !underscored.recommended) {
        std::cerr << "FAIL underscore normalization: \"" << underscored.scene << "\"\n";
        failures++;
    }

    // Non-catalog models (user imports) get no label at all.
    for (std::string_view unknown : {"my-experimental-net-x2", "waifu2x-x2", "x2"}) {
        if (const auto got = upix::classify_model_scene(unknown); !got.scene.empty()) {
            std::cerr << "FAIL unknown \"" << unknown
                      << "\" classified as \"" << got.scene << "\"\n";
            failures++;
        }
    }

    if (failures != 0) {
        std::cerr << failures << " scene classification failure(s)\n";
        return 1;
    }
    std::cout << "ok " << std::size(kCases)
              << " catalog scene checks + normalization/unknown rules\n";
    return 0;
}
