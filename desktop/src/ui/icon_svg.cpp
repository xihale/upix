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

#include "ui/geist.hpp" // currentDpiScale, snapPt

#include "imgui_internal.h" // ImGui::RegisterUserTexture / UnregisterUserTexture

#include "nanosvg/nanosvg_impl.h"

#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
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
constexpr int kMaxTexPx = 1024;               // memory bound: 1024² RGBA = 4 MiB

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
    std::vector<ImTextureData*> retiring;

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

void drawTexture(ImDrawList* dl, ImTextureData* tex, ImVec2 center, float size, ImU32 col) {
    float s = currentDpiScale();
    if (s <= 0.0f) s = 1.0f;
    // Quad spans exactly sizePx physical pixels (texture is rasterized at
    // ceil(size*dpi)), anchored on the snapped DPI grid for 1:1 texel mapping.
    const float half = size * 0.5f;
    const ImVec2 p0 = snapPt(center.x - half, center.y - half);
    const float span = static_cast<float>(tex->Width) / s;
    const ImVec2 p1(p0.x + span, p0.y + span);
    dl->AddImage(tex->GetTexRef(), p0, p1, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), col);
}

} // namespace

bool drawSvgIconIfAvailable(ImDrawList* dl, const char* kind, ImVec2 center,
                            float size, ImU32 col, float stroke) {
    (void)stroke; // stroke widths are baked into the SVG source at 24-grid scale
    if (!dl || !kind || !kind[0] || !(size > 0.0f) || !ImGui::GetCurrentContext()) return false;

    SvgTexCache& c = cache();
    c.sweep();

    float dpi = currentDpiScale();
    if (dpi <= 0.0f) dpi = 1.0f;
    int sizePx = static_cast<int>(std::ceil(size * dpi));
    if (sizePx < 1) sizePx = 1;
    if (sizePx > kMaxTexPx) sizePx = kMaxTexPx;

    const std::string name = resolveAlias(kind);
    std::string key = name;
    key += '@';
    key += std::to_string(sizePx);

    const uint64_t frame = static_cast<uint64_t>(ImGui::GetFrameCount());
    if (auto it = c.live.find(key); it != c.live.end()) {
        it->second.lastUseFrame = frame;
        drawTexture(dl, it->second.tex, center, size, col);
        return true;
    }

    // Cache miss: load + recolor + parse + raster. Any failure returns false so
    // the caller falls back to the hand-drawn branch. Silent by design — this
    // runs every frame until an SVG exists.
    std::string path = FIXTURE_DIR;
    path += "/icons/";
    path += name;
    path += ".svg";
    std::string src;
    if (!readWholeFile(path.c_str(), src)) return false;

    // The raster is a white alpha mask: theme/hover tinting happens via the
    // AddImage tint at draw time.
    replaceAll(src, "stroke=\"currentColor\"", "stroke=\"#FFFFFF\"");
    replaceAll(src, "fill=\"currentColor\"", "fill=\"#FFFFFF\"");

    std::unique_ptr<NSVGimage, NsvgImageDeleter> image(
        nsvgParse(src.data(), "px", 96.0f)); // parses in place, mutating src bytes
    if (!image || image->width <= 0.0f || image->height <= 0.0f) return false;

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

    drawTexture(dl, tex, center, size, col);
    return true;
}

} // namespace upix::ui::svg
