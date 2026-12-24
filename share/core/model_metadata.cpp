#include "core/model_metadata.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>

namespace upix {

namespace {

// Matching rules:
//   - Patterns are lowercase; the name is normalized the same way
//     (lowercase, '_' and ' ' → '-'), so "Real-ESRGANv3-anime_x2" and
//     "animesharp x4" both resolve.
//   - Substring match, table ordered most-specific first: "real-cugan" is
//     checked before the 1x "denoise" nets so Real-CUGAN's -denoise
//     variants keep their anime label instead of the photo-restoration one,
//     and "real-esrgan-x4plus-anime" precedes "real-esrgan-x4plus".
//   - `recommended` mirrors the picks models/README.md calls out as first
//     choices ("the default recommendation in both apps", "best photo
//     default on the phone", "first pick for PC-offloaded photo jobs",
//     "the community's default all-rounder", "recommended starting point").
struct SceneRule {
    std::string_view pattern;
    std::string_view scene;    // canonical lowercase ASCII token(s)
    bool recommended;
};

constexpr std::array kSceneRules{
    // Real-ESRGAN v3 compacts — the default recommendation in both apps.
    SceneRule{"real-esrganv3-anime",  "anime", true},
    SceneRule{"real-esrganv3-general","photo", true},
    // x4plus family; the anime variant must be tested before the photo base.
    SceneRule{"real-esrgan-x4plus-anime", "anime", false},
    SceneRule{"real-esrgan-x4plus",   "photo", true},
    SceneRule{"real-esrgan-x2plus",   "photo", false},
    // Real-CUGAN — anime specialist (before the 1x "-denoise" restores).
    SceneRule{"real-cugan",          "anime", false},
    // Phhofm photo compacts / 4x nets.
    SceneRule{"nomosuni-compact",    "photo", false},
    SceneRule{"parimg-compact",      "photo", false},
    SceneRule{"nomosuni-span",       "photo", false},
    SceneRule{"lsdir-compact",       "photo", false},
    SceneRule{"nomos2-otf",          "photo", false},
    SceneRule{"nomos8ksc",           "photo", false},
    SceneRule{"nomoswebphoto",       "photo", false},
    // 1x restoration nets — clean in place, no resize (scale already says x1).
    SceneRule{"dejpg",               "photo,restore", false},
    SceneRule{"denoise",             "photo,restore", false},
    SceneRule{"deh264",              "video,restore", false},
    SceneRule{"archivist-medium",    "anime,restore", true},
    SceneRule{"archivist-rough",     "anime,restore", false},
    SceneRule{"nes-composite",       "game,restore", false},
    SceneRule{"genesis-cleanup",     "game,restore", false},
    // Community anime restoration ladder (both HFA2k variants in one rule).
    SceneRule{"hfa2k",               "anime", false},
    SceneRule{"modernspanimation",   "anime", false},
    // Community classics.
    SceneRule{"ultrasharp",          "general", true},
    SceneRule{"remacri",             "general", true},
    SceneRule{"animesharp",          "anime", true},
    SceneRule{"animejanai",          "anime", false},
    SceneRule{"nmkd-siax",           "general", false},  // photos & textures
    SceneRule{"bsrgan",              "photo", false},
};

auto contains(std::string_view haystack, std::string_view needle) -> bool {
    return haystack.find(needle) != std::string_view::npos;
}

}  // namespace

auto classify_model_scene(std::string_view name) -> ModelSceneInfo {
    std::string key;
    key.reserve(name.size());
    for (char c : name) {
        c = (c == '_' || c == ' ') ? '-'
                                   : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        key.push_back(c);
    }
    const auto it = std::ranges::find_if(kSceneRules, [&](const SceneRule& r) {
        return contains(key, r.pattern);
    });
    if (it == kSceneRules.end()) return {};
    return ModelSceneInfo{it->scene, it->recommended};
}

} // namespace upix
