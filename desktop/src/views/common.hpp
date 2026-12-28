// views/common.hpp — shared view-layer state and small draw helpers.
#pragma once

#include "app/texture_upload_helpers.hpp"
#include "app_state.hpp"
#include "ui/controls.hpp"
#include "ui/geist.hpp"
#include "ui/icons.hpp"
#include "ui/motion.hpp"

#include "imgui.h"

#include <SDL3/SDL.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace upix::views {

inline constexpr float kTopbarH = 52.0f;

struct VulkanTexture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkSampler samplerNearest = VK_NULL_HANDLE;
    VkDescriptorSet desc = VK_NULL_HANDLE;
    VkDescriptorSet descNearest = VK_NULL_HANDLE;
    int width = 0;
    int height = 0;
    bool ownsSamplers = false;

    bool valid() const { return desc != VK_NULL_HANDLE; }
    VkDescriptorSet descriptor(bool nearest) const noexcept {
        return (nearest && descNearest != VK_NULL_HANDLE) ? descNearest : desc;
    }
};

struct MmapFontRegion {
    void* ptr = nullptr;
    size_t size = 0;
};

/// Handle to one native file dialog (SDL3) guarded by lifetime flag.
struct DialogBridge {
    upix::gui::AppState* app = nullptr;
    int mode = 0; // 0 = input files, 1 = input folder, 2 = output folder, 3 = import models
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> recursive{false};
};

inline void SDLCALL onFileDialog(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* bridge = static_cast<DialogBridge*>(userdata);
    if (!bridge || !bridge->alive || !bridge->alive->load(std::memory_order_acquire)) return;
    if (!bridge->app || !filelist) return;
    std::vector<std::string> paths;
    for (int i = 0; filelist[i] != nullptr; ++i) {
        if (filelist[i][0] != '\0') paths.emplace_back(filelist[i]);
    }
    if (paths.empty()) return;
    if (bridge->mode == 0) {
        bridge->app->addPathsAsync(paths);
    } else if (bridge->mode == 1) {
        const bool rec = bridge->recursive.load(std::memory_order_acquire);
        for (const auto& p : paths) {
            bridge->app->addFolderAsync(p, rec);
        }
    } else if (bridge->mode == 2) {
        bridge->app->setCustomOutDir(paths[0]);
    } else if (bridge->mode == 3) {
        bridge->app->importModels(paths);
    }
}

struct TopbarHitRegion {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    bool contains(float x, float y) const noexcept {
        return x >= x0 && x < x1 && y >= y0 && y < y1;
    }
};

enum class CompareMode : uint8_t {
    Split = 0,
    SideBySide = 1,
    Lens = 2,
};

struct UiViewState {
    int activeTab = 0; // 0 = 工作台, 1 = 模型, 2 = 远程, 3 = 设置
    float splitRatio = 0.5f;
    CompareMode compareMode = CompareMode::Split;
    bool holdCompareActive = false;
    bool holdCompareKey = false;
    bool holdCompareBtn = false;
    bool lensHasPos = false;
    ImVec2 lensPos{0.5f, 0.5f};
    bool scrollFilmstripToActive = false;
    bool showModelPicker = false;
    bool showIpPicker = false;
    bool requestOpenFiles = false;
    TopbarHitRegion modelTriggerRect;
    TopbarHitRegion modelPickerOriginRect;
    bool modelPickerHasOrigin = false;
    float modelPickerAnimT = 0.0f;
    int prevRenderedTab = -1;
    double tabTransitionStartSec = 0.0;
    bool tabTransitionActive = false;
    std::string modelsSceneFilter = "all";
    char modelsSearch[128] = {};
    float zoom = 1.0f;
    ImVec2 pan{0.0f, 0.0f};
    bool fitMode = true;
    int requestDarkMode = -1; // -1 none, 0 light, 1 dark
    ImVec2 themeOrigin{0.0f, 0.0f};
    bool themeRevealActive = false;
    double themeRevealStartSec = 0.0;
    VulkanTexture themeRevealTex;
    int themeRevealFbW = 0;
    int themeRevealFbH = 0;

    bool showWindowControls = false;
    bool windowMaximized = false;
    int requestWindowAction = 0; // 0 none, 1 minimize, 2 toggle maximize, 3 close
    TopbarHitRegion topbarBrandRect;
    TopbarHitRegion topbarTabsRect;
    TopbarHitRegion topbarRightRect;
    bool modalBlockingHitTest = false;

    // Floating notice toast overlay state (managed by main.cpp)
    int noticeToastSeq = 0;
    bool noticeToastVisible = false;
    bool noticeToastHovered = false;
    bool noticeToastTimerActive = false;
    bool noticeToastFading = false;
    double noticeToastElapsedSec = 0.0;
    std::chrono::steady_clock::time_point noticeToastLastTick{};

    ImFont* fontSans = nullptr;
    ImFont* fontSansMedium = nullptr;
    ImFont* fontMono = nullptr;

    VulkanTexture beforeTex;
    std::string beforeTexPath;
    std::string beforePendingPath;
    uint64_t beforeDecodeGen = 0;
    std::vector<VulkanTexture> beforeAnimFrames;
    std::vector<int> beforeAnimDelaysMs;
    VulkanTexture afterTex;
    std::string afterTexPath;
    std::string afterPendingPath;
    uint64_t afterDecodeGen = 0;
    std::vector<VulkanTexture> afterAnimFrames;
    std::vector<int> afterAnimDelaysMs;

    // Synchronized multi-frame animation playback state for the compare stage.
    bool animPlaying = false;
    bool animLoop = true;
    int animFrameIdx = 0;
    int animTotalFrames = 0;
    double animAccumMs = 0.0;
    std::chrono::steady_clock::time_point animLastTick{};
    std::string animSourcePath;

    const VulkanTexture& activeBeforeTex() const noexcept {
        if (!beforeAnimFrames.empty()) {
            const size_t idx =
                static_cast<size_t>(std::clamp(animFrameIdx, 0, static_cast<int>(beforeAnimFrames.size()) - 1));
            if (beforeAnimFrames[idx].valid()) return beforeAnimFrames[idx];
        }
        return beforeTex;
    }

    const VulkanTexture& activeAfterTex() const noexcept {
        if (!afterAnimFrames.empty()) {
            const size_t idx =
                static_cast<size_t>(std::clamp(animFrameIdx, 0, static_cast<int>(afterAnimFrames.size()) - 1));
            if (afterAnimFrames[idx].valid()) return afterAnimFrames[idx];
        }
        return afterTex;
    }

    int activeAnimFrameCount() const noexcept {
        return std::max(static_cast<int>(beforeAnimFrames.size()), static_cast<int>(afterAnimFrames.size()));
    }

    int currentAnimDelayMs() const noexcept {
        const auto& delays = !beforeAnimDelaysMs.empty() ? beforeAnimDelaysMs : afterAnimDelaysMs;
        if (delays.empty()) return 100;
        const size_t idx = static_cast<size_t>(std::clamp(animFrameIdx, 0, static_cast<int>(delays.size()) - 1));
        return std::clamp(delays[idx], 20, 10000);
    }

    VulkanTexture checkerTex;
    ImU32 checkerTexA = 0;
    ImU32 checkerTexB = 0;

    // Visible filmstrip window updated each frame by filmstrip_dock for O(1) thumb loading
    int filmstripFirstVis = 0;
    int filmstripLastVis = -1;

    // Small bounded LRU filmstrip thumbnail cache (keyed by input file path)
    std::unordered_map<std::string, VulkanTexture> thumbCache;
    std::vector<std::string> thumbLru;
    std::unordered_map<std::string, bool> fileExistsCache;
    upix::app::OutputPathExistsCache outputExistsCache;

    // Paths whose decode/upload already failed (corrupt file, OOM, no device
    // memory). Kept bounded; prevents a multi-hundred-MB re-decode per frame.
    std::unordered_set<std::string> failedTexPaths;

    std::vector<MmapFontRegion> mappedFonts;
};

inline void drawCheckerboard(ImDrawList* dl, ImVec2 p0, ImVec2 p1,
                             float cellPx = upix::ui::dp(10.0f),
                             const UiViewState* ui = nullptr) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    if (p1.x <= p0.x || p1.y <= p0.y || cellPx <= 0.0f) return;

    const ImVec2 clipMin = dl->GetClipRectMin();
    const ImVec2 clipMax = dl->GetClipRectMax();
    const ImVec2 q0(std::max(p0.x, clipMin.x), std::max(p0.y, clipMin.y));
    const ImVec2 q1(std::min(p1.x, clipMax.x), std::min(p1.y, clipMax.y));
    if (q1.x <= q0.x || q1.y <= q0.y) return;

    if (ui && ui->checkerTex.valid()) {
        const float period = cellPx * 2.0f;
        const float u0Raw = (q0.x - p0.x) / period;
        const float v0Raw = (q0.y - p0.y) / period;
        const float u1Raw = (q1.x - p0.x) / period;
        const float v1Raw = (q1.y - p0.y) / period;
        const float uShift = std::floor(u0Raw);
        const float vShift = std::floor(v0Raw);
        dl->AddImage((ImTextureID)(intptr_t)ui->checkerTex.desc, q0, q1,
                     ImVec2(u0Raw - uShift, v0Raw - vShift),
                     ImVec2(u1Raw - uShift, v1Raw - vShift),
                     IM_COL32_WHITE);
        return;
    }

    dl->PushClipRect(q0, q1, true);
    dl->AddRectFilled(q0, q1, t.checkerA);
    const int rStart = std::max(0, static_cast<int>(std::floor((q0.y - p0.y) / cellPx)));
    const int rEnd = static_cast<int>(std::ceil((q1.y - p0.y) / cellPx));
    const int cStart = std::max(0, static_cast<int>(std::floor((q0.x - p0.x) / cellPx)));
    const int cEnd = static_cast<int>(std::ceil((q1.x - p0.x) / cellPx));
    for (int r = rStart; r < rEnd; ++r) {
        const float r_f = static_cast<float>(r);
        const float r1_f = static_cast<float>(r + 1);
        const int cFirst = cStart + ((cStart ^ r) & 1);
        for (int c = cFirst; c < cEnd; c += 2) {
            const float c_f = static_cast<float>(c);
            const float c1_f = static_cast<float>(c + 1);
            ImVec2 b0 = snapPt(std::max(q0.x, p0.x + c_f * cellPx),
                               std::max(q0.y, p0.y + r_f * cellPx));
            ImVec2 b1 = snapPt(std::min(q1.x, p0.x + c1_f * cellPx),
                               std::min(q1.y, p0.y + r1_f * cellPx));
            if (b1.x > b0.x && b1.y > b0.y) {
                dl->AddRectFilled(b0, b1, t.checkerB);
            }
        }
    }
    dl->PopClipRect();
}

inline void drawStageArtwork(ImDrawList* dl, ImVec2 p0, ImVec2 p1, bool highRes, const UiViewState& ui, bool nearest = false) {
    using namespace upix::ui;
    const VulkanTexture& after = ui.activeAfterTex();
    const VulkanTexture& before = ui.activeBeforeTex();
    const VulkanTexture& tex = (highRes && after.valid()) ? after : before;
    if (tex.valid()) {
        const ImU32 beforeTint = IM_COL32_WHITE;
        const ImU32 tint = (highRes || !after.valid()) ? IM_COL32_WHITE : beforeTint;
        dl->AddImage((ImTextureID)(intptr_t)tex.descriptor(nearest), p0, p1, ImVec2(0, 0), ImVec2(1, 1), tint);
        return;
    }
    dl->AddRectFilled(p0, p1, geist::tokens().wellBg);
}

inline void drawMiniThumb(ImDrawList* dl, ImVec2 p0, ImVec2 p1, const UiViewState& ui,
                          float radius = upix::ui::dp(4.0f), size_t cropIdx = 0, const std::string& path = {}) {
    using namespace upix::ui;
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    if (!path.empty()) {
        auto it = ui.thumbCache.find(path);
        if (it != ui.thumbCache.end() && it->second.valid()) {
            dl->AddImageRounded((ImTextureID)(intptr_t)it->second.desc, p0, p1,
                                ImVec2(0, 0), ImVec2(1, 1), rgba(255, 255, 255, 255), radius);
            return;
        }
    }
    const VulkanTexture& before = ui.activeBeforeTex();
    const VulkanTexture& fallback = before.valid() ? before : ui.activeAfterTex();
    if (fallback.valid()) {
        float ox = static_cast<float>(cropIdx % 3) * 0.08f;
        float oy = static_cast<float>((cropIdx / 2) % 2) * 0.08f;
        ImVec2 uv0(0.10f + ox, 0.05f + oy);
        ImVec2 uv1(0.74f + ox, 0.85f + oy);
        dl->AddImageRounded((ImTextureID)(intptr_t)fallback.desc, p0, p1, uv0, uv1, rgba(255, 255, 255, 255), radius);
    } else {
        dl->AddRectFilled(p0, p1, geist::tokens().container, radius);
    }
}

inline void openLocalPathInSystem(const std::filesystem::path& p) {
    std::error_code ec;
    const auto canon = std::filesystem::weakly_canonical(p, ec);
    const std::u8string u8 = (ec ? p : canon).generic_u8string();
    std::string url = "file://";
    if (u8.empty() || u8[0] != u8'/') {
        url.push_back('/');
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < u8.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(u8[i]);
        const bool is_drive_colon = (i == 1 && c == ':' &&
            ((u8[0] >= u8'A' && u8[0] <= u8'Z') || (u8[0] >= u8'a' && u8[0] <= u8'z')));
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || is_drive_colon;
        if (unreserved) {
            url.push_back(static_cast<char>(c));
        } else {
            url.push_back('%');
            url.push_back(kHex[(c >> 4) & 0x0F]);
            url.push_back(kHex[c & 0x0F]);
        }
    }
    SDL_OpenURL(url.c_str());
}

void renderTopBar(ImDrawList* dl, ImVec2 winSize, UiViewState& ui, const upix::gui::Snapshot& snap);
void renderWorkbench(ImDrawList* dl, ImVec2 winSize, UiViewState& ui,
                     upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                     SDL_Window* window, DialogBridge* dlgFiles, DialogBridge* dlgFolder, DialogBridge* dlgOutDir);
void renderModelsPage(ImDrawList* dl, ImVec2 winSize, UiViewState& ui,
                      upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                      SDL_Window* window, DialogBridge* dlgImport);
void renderRemotePage(ImDrawList* dl, ImVec2 winSize, UiViewState& ui,
                      upix::gui::AppState& app, const upix::gui::Snapshot& snap);
void renderSettingsPage(ImDrawList* dl, ImVec2 winSize, UiViewState& ui,
                        upix::gui::AppState& app, const upix::gui::Snapshot& snap);
void renderPairingModal(ImDrawList* dl, ImVec2 winSize, UiViewState& ui,
                        upix::gui::AppState& app, const upix::gui::Snapshot& snap);

} // namespace upix::views
