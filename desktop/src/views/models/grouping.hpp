// views/models/grouping.hpp — Model filtering, search matching, size formatting, and family grouping.
#pragma once

#include "app_state.hpp"
#include "i18n.hpp"
#include "ui/controls.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace upix::views::models_detail {

inline constexpr int kSourceCount = 3;
inline constexpr std::array<const char*, kSourceCount> kSourceLabels = {"HF-Mirror", "Hugging Face", "GitHub"};
inline constexpr std::array<const char*, kSourceCount> kSourceValues = {"hf-mirror", "hf", "github"};

inline constexpr int resolveSourceIndex(std::string_view modelSource) noexcept {
    for (int i = 0; i < kSourceCount; ++i) {
        if (modelSource == kSourceValues[static_cast<size_t>(i)]) {
            return i;
        }
    }
    return 0;
}

inline float sourceSegmentedWidth(ImFont* font, float fontSize) {
    using namespace upix::ui;
    float maxSrcLblW = 0.0f;
    for (int i = 0; i < kSourceCount; ++i) {
        maxSrcLblW = std::max(maxSrcLblW, calcText(font, fontSize, kSourceLabels[static_cast<size_t>(i)]).x);
    }
    return std::max(dp(48.0f), std::ceil(maxSrcLblW + dp(24.0f))) * static_cast<float>(kSourceCount) +
           dp(ctl::geom::SEG_PAD) * 2.0f;
}

inline std::string toLowerTrimmed(const char* raw) {
    if (!raw) return {};
    std::string s(raw);
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    s = s.substr(b, e - b);
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

inline std::string toLowerAscii(const std::string& in) {
    std::string out = in;
    for (char& c : out) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return out;
}

inline bool isCuratedPick(std::string_view name) {
    return name == "Real-ESRGANv3-anime-x2" ||
           name == "AnimeSharp-x4" ||
           name == "Real-ESRGANv3-general-x4" ||
           name == "Real-ESRGAN-x4plus" ||
           name == "UltraSharp-x4" ||
           name == "Archivist-Medium-Compact-x1";
}

inline const char* modelHint(std::string_view name) {
    const bool zh = (upix::i18n::current_locale() == upix::i18n::Locale::ZhCn);
    auto starts = [&](std::string_view prefix) {
        if (name.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(name[i])) != prefix[i]) return false;
        }
        return true;
    };
    if (starts("real-esrganv3-anime")) return zh ? "轻量动漫默认首选：线条利落且清噪极快" : "Lightweight anime default: crisp lines & fast denoising";
    if (starts("real-esrganv3-general")) return zh ? "轻量照片 4× 默认首选：抗压缩稳健" : "Lightweight 4x photo default: robust against compression";
    if (starts("real-esrgan-x4plus-anime")) return zh ? "动漫/插画 4× 参考画质，保留复杂纹理与渐变" : "Reference 4x anime quality for dense artwork";
    if (name == "Real-ESRGAN-x4plus") return zh ? "照片 4× 重建旗舰（31 MB，建议 GPU）" : "Heavyweight 4x photo reference (31 MB, GPU recommended)";
    if (name == "Real-ESRGAN-x2plus") return zh ? "照片 2× 参考画质（31 MB，建议 GPU）" : "Heavyweight 2x photo reference (31 MB, GPU recommended)";
    if (name.contains("no-denoise"))
        return zh ? "动漫无降噪：保留原始颗粒，适合干净片源" : "Anime zero smoothing: preserves grain on clean sources";
    if (name.contains("conservative"))
        return zh ? "动漫温和修复：尽量少改动原图结构" : "Conservative anime restoration";
    if (starts("real-cugan")) return zh ? "动漫强力去噪：适合重压缩番剧与低码率截图" : "Strong anime denoising for compressed captures";
    if (starts("animesharp")) return zh ? "动漫 4× 线条锐化经典（CC-BY-NC-SA）" : "Classic 4x anime line sharpener (CC-BY-NC-SA)";
    if (starts("animejanai")) return zh ? "源自 mpv 实时播放生态的 2× 轻量动漫网" : "Fast 2x compact anime model from mpv";
    if (starts("modernspanimation")) return zh ? "现代动画 2× SPAN 网络，兼顾清晰度与自然观感" : "Modern 2x anime SPAN balancing crispness & shading";
    if (starts("hfa2k-ludvae")) return zh ? "极轻量粗糙动漫源 2× 修复网（0.8 MB）" : "Ultra-light 0.8 MB 2x cleaner for rough anime";
    if (name == "HFA2k-x4") return zh ? "粗糙动漫源 4× 重型重建网" : "Heavyweight 4x restoration for degraded anime";
    if (starts("ultrasharp")) return zh ? "综合写实 4× 首选：高锐度保纹理（适合干净源）" : "All-rounder 4x pick: crisp textures on clean inputs";
    if (starts("remacri")) return zh ? "综合写实 4× 经典：观感自然温和，适合人像" : "Natural 4x classic avoiding over-sharpening";
    if (starts("nmkd-siax")) return zh ? "专注纹理保留的 4× 写实/材质模型" : "Detail-preserving 4x model for photos & textures";
    if (starts("bsrgan")) return zh ? "ICCV 2021 多劣化实用模型（Apache-2.0）" : "ICCV 2021 practical blind degradation model";
    if (starts("lsdir-compact")) return zh ? "照片 4× 轻量网，同速下画面比 v3-general 更干净" : "Fast 4x photo net, cleaner than v3-general";
    if (starts("nomoswebphoto")) return zh ? "网络照片 4× RealPLKSR：画质与体积均衡" : "Web photo 4x RealPLKSR: balanced quality & size";
    if (starts("nomos2-otf")) return zh ? "现代相机与网络劣化 4× 照片大模型" : "Modern 4x photo model for real camera/web degradations";
    if (starts("nomos8ksc")) return zh ? "强去模糊与去压缩 4× 照片大模型" : "Heavyweight 4x photo model with strong cleanup";
    if (starts("nomosuni-span")) return zh ? "极轻量照片系列（0.8 MB），适合快速批处理" : "Ultra-light photo model (0.8 MB) for fast batching";
    if (starts("nomosuni-compact")) return zh ? "轻量照片 2× 模型，适配社交软件压缩图" : "Fast 2x photo model for JPEG compression";
    if (starts("parimg-compact")) return zh ? "轻量照片 2× 模型，清理与降噪力度更强" : "Fast 2x photo compact with stronger cleanup";
    if (starts("archivist-medium")) return zh ? "1× 原尺寸修复首选：均衡清胶片颗粒与压缩污损" : "Top 1x restoration pick: cleans film grain & defects";
    if (starts("archivist-rough")) return zh ? "激进 1× 修复网，仅建议重度损毁片源使用" : "Aggressive 1x cleaner for severely damaged frames";
    if (starts("dejpg-realplksr")) return zh ? "1× 原尺寸去除严重 JPEG 8×8 块效应" : "1x specialist for removing heavy JPEG blocking";
    if (starts("denoise-realplksr")) return zh ? "1× 原尺寸照片降噪（高 ISO 夜景与彩噪）" : "1x high-ISO photo denoiser";
    if (starts("deh264-realplksr")) return zh ? "1× 原尺寸去除 H.264 视频压缩块与振铃" : "1x cleaner for H.264 macroblocking & ringing";
    if (starts("nes-composite")) return zh ? "1× 复古 NES/FC 复合视频采集画面还原 RGB" : "1x NES composite capture cleanup";
    if (starts("genesis-cleanup")) return zh ? "1× Mega Drive / Genesis 采集画面清理" : "1x Genesis/MD composite capture cleanup";
    return nullptr;
}

inline bool filterMatches(const std::string& filter, const upix::gui::ModelItem& m) {
    if (filter == "all" || filter.empty()) return true;
    if (filter == "rec") return isCuratedPick(m.name);
    const std::string scene = toLowerAscii(m.scene);
    if (filter == "anime" || filter == "动漫") {
        return scene.contains("anime") || scene.contains("动漫");
    }
    if (filter == "photo" || filter == "照片") {
        return scene.contains("photo") || scene.contains("照片");
    }
    if (filter == "general" || filter == "综合") {
        return scene.contains("general") || scene.contains("综合") || scene.contains("通用") || scene.empty();
    }
    if (filter == "restore" || filter == "修复") {
        return scene.contains("restore") || scene.contains("修复");
    }
    return scene.contains(toLowerAscii(filter));
}

inline bool queryMatches(const std::string& qLower, const upix::gui::ModelItem& m, const std::string& family) {
    if (qLower.empty()) return true;
    char scBuf[32] = {};
    const char* scLbl = upix::ui::ctl::sceneLabel(m.scene.c_str(), scBuf, sizeof(scBuf));
    if (toLowerAscii(m.name).contains(qLower)) return true;
    if (!m.short_name.empty() && toLowerAscii(m.short_name).contains(qLower)) return true;
    if (!family.empty() && toLowerAscii(family).contains(qLower)) return true;
    if (!m.scene.empty() && toLowerAscii(m.scene).contains(qLower)) return true;
    if (scLbl && scLbl[0] && toLowerAscii(scLbl).contains(qLower)) return true;
    return false;
}

inline bool isMissingSize(const std::string& s) {
    return s.empty() || s == "0.00 MB" || s == "0 MB" || s == "0 B";
}

inline std::string_view stripFamilyPrefixForDisplay(const std::string& familyTitle,
                                                    const upix::gui::ModelItem& m) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    if (familyTitle.empty() ||
        familyTitle == "独立模型" || familyTitle == tr(Key::ModelsStandalone) ||
        familyTitle == "已安装模型" || familyTitle == tr(Key::ModelsGroupInstalled) ||
        familyTitle == "可下载模型" || familyTitle == tr(Key::ModelsGroupAvailable)) {
        return m.name;
    }
    if (!m.short_name.empty() && m.short_name != m.name) {
        return m.short_name;
    }

    auto normKey = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char ch : s) {
            const auto c = static_cast<unsigned char>(ch);
            if (c == '-' || c == '_' || c == ' ') continue;
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        return out;
    };

    const std::string target = normKey(familyTitle);
    if (target.empty()) return m.name;

    std::string acc;
    for (size_t i = 0; i < m.name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(m.name[i]);
        if (c != '-' && c != '_' && c != ' ') {
            acc.push_back(static_cast<char>(std::tolower(c)));
            if (acc.size() == target.size() && acc == target) {
                if (i + 1 < m.name.size() && (m.name[i + 1] == '-' || m.name[i + 1] == '_')) {
                    const std::string_view rest = std::string_view(m.name).substr(i + 2);
                    if (!rest.empty()) return rest;
                }
                break;
            }
            if (acc.size() >= target.size()) break;
        }
    }
    return m.name;
}

struct MergedModelGroup {
    std::string title;
    std::vector<upix::gui::ModelItem> items;
};

inline std::vector<MergedModelGroup> buildUnifiedFilteredGroups(const upix::gui::Snapshot& snap,
                                                                const std::string& filter,
                                                                const std::string& qLower) {
    std::unordered_map<std::string, upix::gui::ModelItem> byName;
    std::vector<std::string> candidateNames;

    auto ingest = [&](const upix::gui::ModelItem& m, bool isRemote) {
        if (byName.count(m.name)) return;
        upix::gui::ModelItem copy = m;
        copy.remote = isRemote;
        byName.emplace(copy.name, std::move(copy));
    };

    for (const auto& g : snap.installed_groups) {
        for (const auto& m : g.items) ingest(m, false);
    }
    for (const auto& m : snap.installed) ingest(m, false);
    for (const auto& g : snap.remote_groups) {
        for (const auto& m : g.items) ingest(m, true);
    }
    for (const auto& m : snap.remote) ingest(m, true);

    // Map each model to its family label once so family-name search also works.
    std::vector<std::string> allNames;
    allNames.reserve(byName.size());
    for (const auto& [name, _] : byName) allNames.push_back(name);
    std::unordered_map<std::string, std::string> familyOf;
    for (const auto& fg : upix::groups(allNames)) {
        const std::string fam = fg.label.empty()
            ? std::string(upix::i18n::tr(upix::i18n::Key::ModelsStandalone))
            : fg.label;
        for (const auto& it : fg.items) familyOf[it.name] = fam;
    }

    for (const auto& [name, item] : byName) {
        if (!filterMatches(filter, item)) continue;
        if (!queryMatches(qLower, item, familyOf[name])) continue;
        candidateNames.push_back(name);
    }

    std::vector<MergedModelGroup> result;
    std::vector<upix::gui::ModelItem> orphans;
    // Rule 4 (model_families.hpp): curated-pick-first / fewest-members ordering.
    for (const auto& fg : upix::groups(candidateNames, [&](const std::string& n) {
             return isCuratedPick(n);
         })) {
        std::vector<upix::gui::ModelItem> items;
        items.reserve(fg.items.size());
        for (const auto& fit : fg.items) {
            auto it = byName.find(fit.name);
            if (it == byName.end()) continue;
            upix::gui::ModelItem mi = it->second;
            mi.short_name = fit.short_name;
            items.push_back(std::move(mi));
        }
        if (items.empty()) continue;
        if (fg.label.empty()) {
            orphans.insert(orphans.end(), std::make_move_iterator(items.begin()), std::make_move_iterator(items.end()));
        } else {
            result.push_back(MergedModelGroup{fg.label, std::move(items)});
        }
    }
    if (!orphans.empty()) {
        result.push_back(MergedModelGroup{upix::i18n::tr(upix::i18n::Key::ModelsStandalone), std::move(orphans)});
    }
    return result;
}

} // namespace upix::views::models_detail
