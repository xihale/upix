// ui/icon_svg.cpp — SVG icon raster + texture cache. See icon_svg.hpp.
//
// Texture pipeline: each (kind, sizePx) key owns one ImTextureData registered
// with ImGui::RegisterUserTexture(). The ImGui Vulkan backend creates the
// VkImage / descriptor on its own device and uploads the CPU raster during
// ImGui_ImplVulkan_RenderDrawData — the same renderer backend the rest of the
// desktop uses (ImGuiBackendFlags_RendererHasTextures is on since 1.92), so
// icons share the app's device, descriptor pool and frame pacing. Eviction sets
// WantDestroyNextFrame and keeps the entry registered until the backend has
// freed its resources (Status == ImTextureStatus_Destroyed, deferred by
// UnusedFrames >= ImageCount for in-flight frames), mirroring the frame-lagged
// QueueDestroyVulkanTexture pattern of the thumbnail cache.
#include "ui/icon_svg.hpp"

#include "ui/geist.hpp" // snapPt

#include "imgui_internal.h" // ImGui::RegisterUserTexture / UnregisterUserTexture

#include "nanosvg/nanosvg_impl.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef FIXTURE_DIR
// Build-time asset root injected by desktop/xmake.lua; fall back to CWD-relative
// for ad-hoc tooling builds of this TU alone.
#define FIXTURE_DIR "."
#endif

namespace upix::ui::svg {

namespace {

// Call-site kinds that do not match an asset file name 1:1.
constexpr const char* kAliases[][2] = {
    {"alert", "alert-circle"},
    {"settings", "gear"},
    {"fit", "maximize"},
    {"close", "x"},
};

constexpr float kLucideViewbox = 24.0f; // lucide viewBox is 0 0 24 24
constexpr size_t kMaxLiveTextures = 192;      // kinds × sizes in rotation
constexpr size_t kMaxMissingEntries = 256;    // cap negative cache for dynamic names
constexpr int kMaxTexPx = 1024;               // memory bound: 1024² RGBA = 4 MiB

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

const char* resolveAlias(const char* kind) {
    for (const auto& a : kAliases) {
        if (std::strcmp(kind, a[0]) == 0) return a[1];
    }
    return kind;
}

void replaceAll(std::string& s, const char* from, const char* to) {
    const size_t flen = std::strlen(from);
    const size_t tlen = std::strlen(to);
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, flen, to);
        pos += tlen;
    }
}

bool readWholeFile(const char* path, std::string& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz < 0 || static_cast<unsigned long>(sz) > (4u << 20)) { std::fclose(f); return false; }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    const size_t rd = (sz > 0) ? std::fread(out.data(), 1, static_cast<size_t>(sz), f) : 0u;
    std::fclose(f);
    return rd == static_cast<size_t>(sz);
}

struct NsvgImageDeleter {
    void operator()(NSVGimage* p) const { if (p) nsvgDelete(p); }
};
struct NsvgRasterizerDeleter {
    void operator()(NSVGrasterizer* p) const { if (p) nsvgDeleteRasterizer(p); }
};

// Lifecycle: live cache → (WantDestroyNextFrame) → retiring → backend frees
// Vulkan resources and flags Status==Destroyed → we unregister + delete.
struct SvgTexCache {
    struct Entry {
        ImTextureData* tex = nullptr;
        uint64_t lastUseFrame = 0;
    };
    std::unordered_map<std::string, Entry> live; // "name@sizePx"
    std::unordered_set<std::string, TransparentStringHash, std::equal_to<>> missing; // resolved names
    std::vector<ImTextureData*> retiring;

    void recordMissing(std::string_view name) {
        if (missing.size() < kMaxMissingEntries) {
            missing.emplace(name);
        }
    }

    void sweep() {
        for (size_t i = 0; i < retiring.size();) {
            ImTextureData* tex = retiring[i];
            if (tex->Status == ImTextureStatus_Destroyed) {
                ImGui::UnregisterUserTexture(tex); // detach before freeing memory
                delete tex;
                retiring[i] = retiring.back();
                retiring.pop_back();
                continue;
            }
            ++i;
        }
    }

    void retire(ImTextureData* tex) {
        tex->WantDestroyNextFrame = true; // still drawable this frame, freed next
        retiring.push_back(tex);
    }

    void enforceBound(uint64_t frame) {
        while (live.size() > kMaxLiveTextures) {
            auto oldest = live.begin();
            for (auto it = live.begin(); it != live.end(); ++it) {
                if (it->second.lastUseFrame < oldest->second.lastUseFrame) oldest = it;
            }
            retire(oldest->second.tex);
            live.erase(oldest);
        }
        (void)frame;
    }
};

SvgTexCache& cache() {
    static SvgTexCache c;
    return c;
}

void drawTexture(ImDrawList* dl, ImTextureData* tex, ImVec2 center, ImU32 col) {
    // Quad spans exact tex->Width × tex->Height physical pixels, centered and
    // snapped to the physical pixel grid for 1:1 texel mapping.
    const float w = static_cast<float>(tex->Width);
    const float h = static_cast<float>(tex->Height);
    const ImVec2 p0 = snapPt(center.x - w * 0.5f, center.y - h * 0.5f);
    const ImVec2 p1(p0.x + w, p0.y + h);
    dl->AddImage(tex->GetTexRef(), p0, p1, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
}

} // namespace

bool drawSvgIconIfAvailable(ImDrawList* dl, const char* kind, ImVec2 center,
                            float size, ImU32 col, float stroke) {
    (void)stroke; // stroke widths are baked into the SVG source at 24-grid scale
    if (!dl || !kind || !kind[0] || !(size > 0.0f) || !ImGui::GetCurrentContext()) return false;

    SvgTexCache& c = cache();
    c.sweep();

    const std::string_view resolved = resolveAlias(kind);
    if (c.missing.contains(resolved)) return false;

    int sizePx = std::max(1, static_cast<int>(std::ceil(size)));
    if (sizePx > kMaxTexPx) sizePx = kMaxTexPx;

    std::string key;
    key.reserve(resolved.size() + 12);
    key.append(resolved);
    key += '@';
    key += std::to_string(sizePx);

    const uint64_t frame = static_cast<uint64_t>(ImGui::GetFrameCount());
    if (auto it = c.live.find(key); it != c.live.end()) {
        it->second.lastUseFrame = frame;
        drawTexture(dl, it->second.tex, center, col);
        return true;
    }

    // Cache miss: load + recolor + parse + raster. Missing or unparseable
    // assets are negatively cached by resolved icon name so later frames
    // return immediately without re-probing the filesystem.
    std::string path = FIXTURE_DIR;
    path += "/icons/";
    path.append(resolved);
    path += ".svg";
    std::string src;
    if (!readWholeFile(path.c_str(), src)) {
        c.recordMissing(resolved);
        return false;
    }

    // The raster is a white alpha mask: theme/hover tinting happens via the
    // AddImage tint at draw time.
    replaceAll(src, "stroke=\"currentColor\"", "stroke=\"#FFFFFF\"");
    replaceAll(src, "fill=\"currentColor\"", "fill=\"#FFFFFF\"");

    std::unique_ptr<NSVGimage, NsvgImageDeleter> image(
        nsvgParse(src.data(), "px", 96.0f)); // parses in place, mutating src bytes
    if (!image || image->width <= 0.0f || image->height <= 0.0f) {
        c.recordMissing(resolved);
        return false;
    }

    std::unique_ptr<NSVGrasterizer, NsvgRasterizerDeleter> rast(nsvgCreateRasterizer());
    if (!rast) return false;

    const float scale = static_cast<float>(sizePx) / kLucideViewbox;
    std::vector<unsigned char> px(static_cast<size_t>(sizePx) * static_cast<size_t>(sizePx) * 4u);
    nsvgRasterize(rast.get(), image.get(), 0.0f, 0.0f, scale,
                  px.data(), sizePx, sizePx, sizePx * 4);

    auto* tex = new ImTextureData();
    tex->Create(ImTextureFormat_RGBA32, sizePx, sizePx);
    std::memcpy(tex->Pixels, px.data(), px.size());
    ImGui::RegisterUserTexture(tex); // backend creates + uploads it in RenderDrawData

    c.live.emplace(key, SvgTexCache::Entry{tex, frame});
    c.enforceBound(frame);

    drawTexture(dl, tex, center, col);
    return true;
}

} // namespace upix::ui::svg
