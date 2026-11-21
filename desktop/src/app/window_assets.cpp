#include "app/internal.hpp"

#include "imgui_internal.h"
#include "imgui_freetype.h"
#include "backends/imgui_impl_sdl3.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace upix::app {

namespace {

using upix::views::UiViewState;
using upix::views::kTopbarH;

// Nominal-size compensation for ImGui's FreeType loader, which requests pixel
// sizes with FT_SIZE_REQUEST_TYPE_REAL_DIM: the requested "size" maps to the
// face's hhea (ascender - descender) span, so every font rasterizes scaled by
// upem / realDim of its own metrics (Adwaita 0.83, Noto Sans CJK 0.69). Two
// fonts merged into one ImFont then land on different scales — mixed Latin/CJK
// strings misalign on the shared baseline — and every page renders below the
// token spec. ImFontConfig::ExtraSizeScale multiplies the FT request and is
// divided back out of the baked ascent/descent, so scaling each source by
// realDim / upem restores nominal em semantics for every font.
// Reads 'head'.unitsPerEm and 'hhea'.ascender/descender from the sfnt/TTC.
float FontNominalSizeScale(const char* path, uint32_t fontNo) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return 1.0f;
    auto rd16 = [](const uint8_t* q) { return static_cast<uint16_t>((q[0] << 8) | q[1]); };
    auto rd32 = [](const uint8_t* q) {
        return (static_cast<uint32_t>(q[0]) << 24) | (static_cast<uint32_t>(q[1]) << 16) |
               (static_cast<uint32_t>(q[2]) << 8) | q[3];
    };
    auto rd16s = [](const uint8_t* q) { return static_cast<int16_t>((q[0] << 8) | q[1]); };
    uint8_t hdr[12];
    f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (f.gcount() != static_cast<std::streamsize>(sizeof(hdr))) return 1.0f;
    uint64_t dirOff = 0;
    if (std::memcmp(hdr, "ttcf", 4) == 0) {
        uint8_t cnt[4];
        f.seekg(8, std::ios::beg);
        f.read(reinterpret_cast<char*>(cnt), 4);
        if (f.gcount() != 4) return 1.0f;
        const uint32_t faces = rd32(cnt);
        if (faces == 0) return 1.0f;
        // Face index may carry named-instance bits in the high half; those
        // share the base face's tables (hhea is not instance-scaled).
        if (fontNo >= faces) fontNo = 0;
        uint8_t off[4];
        f.seekg(12 + 4u * fontNo, std::ios::beg);
        f.read(reinterpret_cast<char*>(off), 4);
        if (f.gcount() != 4) return 1.0f;
        dirOff = rd32(off);
    }
    uint8_t dir[12];
    f.seekg(static_cast<std::streamoff>(dirOff), std::ios::beg);
    f.read(reinterpret_cast<char*>(dir), sizeof(dir));
    if (f.gcount() != static_cast<std::streamsize>(sizeof(dir))) return 1.0f;
    const uint16_t numTables = rd16(dir + 4);
    uint32_t headOff = 0, hheaOff = 0;
    for (uint16_t i = 0; i < numTables; ++i) {
        uint8_t rec[16];
        f.read(reinterpret_cast<char*>(rec), sizeof(rec));
        if (f.gcount() != static_cast<std::streamsize>(sizeof(rec))) return 1.0f;
        const uint32_t tag = rd32(rec);
        if (tag == 0x68656164u) headOff = rd32(rec + 8);      // 'head'
        else if (tag == 0x68686561u) hheaOff = rd32(rec + 8); // 'hhea'
    }
    if (headOff == 0 || hheaOff == 0) return 1.0f;
    uint8_t head[20];
    f.seekg(static_cast<std::streamoff>(headOff), std::ios::beg);
    f.read(reinterpret_cast<char*>(head), sizeof(head));
    if (f.gcount() != static_cast<std::streamsize>(sizeof(head))) return 1.0f;
    uint8_t hhea[8];
    f.seekg(static_cast<std::streamoff>(hheaOff), std::ios::beg);
    f.read(reinterpret_cast<char*>(hhea), sizeof(hhea));
    if (f.gcount() != static_cast<std::streamsize>(sizeof(hhea))) return 1.0f;
    const int upem = rd16(head + 18);
    const int realDim = rd16s(hhea + 4) - rd16s(hhea + 6);
    if (upem <= 0 || realDim <= 0) return 1.0f;
    return static_cast<float>(realDim) / static_cast<float>(upem);
}

SDL_Surface* RasterizeUpixIconSurface(int size) {
    SDL_Surface* surf = SDL_CreateSurface(size, size, SDL_PIXELFORMAT_RGBA32);
    if (!surf) return nullptr;

    auto smoothCov = [](float sdf, float aa) -> float {
        return std::clamp(0.5f - sdf / aa, 0.0f, 1.0f);
    };
    auto blendChannel = [](float dst, float src, float a) -> float {
        return dst * (1.0f - a) + src * a;
    };

    const float scale = 108.0f / static_cast<float>(size);
    const float aa = std::max(0.75f * scale, 0.12f);
    constexpr int kSub = 4;
    constexpr float kInvSub = 1.0f / static_cast<float>(kSub);
    constexpr float kInvSub2 = 1.0f / static_cast<float>(kSub * kSub);

    auto sdSeg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        const float pax = px - ax;
        const float pay = py - ay;
        const float bax = bx - ax;
        const float bay = by - ay;
        const float denom = bax * bax + bay * bay;
        const float h = (denom > 0.0f) ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
        return std::hypot(pax - bax * h, pay - bay * h);
    };

    auto sdSquircle = [](float vx, float vy) -> float {
        const float nx = std::fabs(vx - 12.0f) * 0.1f;
        const float ny = std::fabs(vy - 12.0f) * 0.1f;
        if (nx + ny < 1e-4f) return -10.0f;
        constexpr float p = 4.377f;
        const float f = std::pow(nx, p) + std::pow(ny, p);
        const float val = std::pow(f, 1.0f / p);
        const float grad = (val / std::max(f, 1e-12f)) *
                           std::hypot(std::pow(nx, p - 1.0f), std::pow(ny, p - 1.0f));
        return 10.0f * (val - 1.0f) / std::max(grad, 0.25f);
    };

    const float halfBox = 54.0f - 0.5f * scale;
    const float cornerR = std::max(1.0f, 24.0f - 0.5f * scale);

    auto* base = static_cast<uint8_t*>(surf->pixels);
    for (int py = 0; py < size; ++py) {
        uint8_t* row = base + py * surf->pitch;
        for (int px = 0; px < size; ++px) {
            float accR = 0.0f, accG = 0.0f, accB = 0.0f, accA = 0.0f;
            for (int sy = 0; sy < kSub; ++sy) {
                for (int sx = 0; sx < kSub; ++sx) {
                    const float ix = (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) * kInvSub) * scale;
                    const float iy = (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) * kInvSub) * scale;

                    // Adaptive-style rounded square (#D4EDEB) in 108x108 icon space
                    const float dx = std::fabs(ix - 54.0f) - (halfBox - cornerR);
                    const float dy = std::fabs(iy - 54.0f) - (halfBox - cornerR);
                    const float dBox = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) +
                                       std::min(std::max(dx, dy), 0.0f) - cornerR;
                    const float boxCov = smoothCov(dBox, aa);
                    if (boxCov <= 0.0f) continue;

                    // Foreground mark (#1A6B68) in 24x24 space: translate(22.68, 22.68) scale(2.61)
                    const float vx = (ix - 22.68f) / 2.61f;
                    const float vy = (iy - 22.68f) / 2.61f;
                    const float dCenter = std::min({
                        sdSeg(vx, vy, 12.0f, 12.0f, 22.0f, 2.0f),
                        sdSeg(vx, vy, 12.0f, 8.0f, 12.0f, 12.0f),
                        sdSeg(vx, vy, 12.0f, 12.0f, 16.0f, 12.0f),
                        sdSeg(vx, vy, 16.6562f, 2.0f, 22.0f, 2.0f),
                        sdSeg(vx, vy, 22.0f, 2.0f, 22.0f, 7.34375f),
                    });
                    const float dArrow = dCenter - 0.75f;
                    const float dBody = std::max(sdSquircle(vx, vy), 2.25f - dCenter);
                    const float dFg = std::min(dArrow, dBody) * 2.61f;
                    const float fgCov = smoothCov(dFg, aa);

                    const float r = blendChannel(212.0f, 26.0f, fgCov);
                    const float g = blendChannel(237.0f, 107.0f, fgCov);
                    const float b = blendChannel(235.0f, 104.0f, fgCov);

                    accR += r * boxCov;
                    accG += g * boxCov;
                    accB += b * boxCov;
                    accA += boxCov;
                }
            }
            const float a = std::clamp(accA * kInvSub2, 0.0f, 1.0f);
            if (accA > 1e-6f) {
                row[px * 4 + 0] = static_cast<uint8_t>(std::clamp(std::lround(accR / accA), 0L, 255L));
                row[px * 4 + 1] = static_cast<uint8_t>(std::clamp(std::lround(accG / accA), 0L, 255L));
                row[px * 4 + 2] = static_cast<uint8_t>(std::clamp(std::lround(accB / accA), 0L, 255L));
            } else {
                row[px * 4 + 0] = 0;
                row[px * 4 + 1] = 0;
                row[px * 4 + 2] = 0;
            }
            row[px * 4 + 3] = static_cast<uint8_t>(std::clamp(std::lround(a * 255.0f), 0L, 255L));
        }
    }
    return surf;
}

} // namespace

void loadUiFonts(ImGuiIO& io, UiViewState& ui) {
    auto loadFontZeroCopy = [&](const char* path, float size, bool merge = false, int fontNo = 0) -> ImFont* {
        ImFontConfig cfg;
        cfg.MergeMode = merge;
        cfg.FontNo = static_cast<ImU32>(fontNo);
        cfg.PixelSnapH = false;
        cfg.OversampleH = merge ? 1 : 2;
        cfg.OversampleV = 1;
        cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
        cfg.RasterizerMultiply = 1.08f;
        cfg.ExtraSizeScale = FontNominalSizeScale(path, static_cast<uint32_t>(fontNo));
#ifndef _WIN32
        int fd = ::open(path, O_RDONLY);
        if (fd >= 0) {
            struct stat st{};
            if (::fstat(fd, &st) == 0 && st.st_size > 0) {
                size_t mapSz = static_cast<size_t>(st.st_size);
                void* mapped = ::mmap(nullptr, mapSz, PROT_READ, MAP_PRIVATE, fd, 0);
                ::close(fd);
                if (mapped != MAP_FAILED) {
                    ui.mappedFonts.push_back({mapped, mapSz});
                    cfg.FontDataOwnedByAtlas = false;
                    return io.Fonts->AddFontFromMemoryTTF(mapped, static_cast<int>(mapSz), size, &cfg);
                }
            } else {
                ::close(fd);
            }
        }
#endif
        return io.Fonts->AddFontFromFileTTF(path, size, &cfg);
    };

    struct CjkCandidate {
        const char* path;
        int fontNo;
    };
    const char* latinSansPaths[] = {
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/adobe-source-sans/SourceSans3-Regular.otf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/HelveticaNeue.ttc",
        "C:\\Windows\\Fonts\\segoeui.ttf",
    };
    const CjkCandidate cjkFontPaths[] = {
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc", 2},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 2},
        {"/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc", 2},
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc", 2},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 2},
        {"/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc", 0},
        {"/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc", 0},
        {"/System/Library/Fonts/PingFang.ttc", 0},
        {"/System/Library/Fonts/STHeiti Light.ttc", 0},
        {"/System/Library/Fonts/Hiragino Sans GB.ttc", 0},
        {"C:\\Windows\\Fonts\\msyh.ttc", 0},
        {"C:\\Windows\\Fonts\\simsun.ttc", 0},
    };
    CjkCandidate foundCjk = {nullptr, 0};
    for (const auto& cand : cjkFontPaths) {
        if (fs::exists(cand.path)) {
            foundCjk = cand;
            break;
        }
    }
    for (const char* path : latinSansPaths) {
        if (fs::exists(path)) {
            ui.fontSans = loadFontZeroCopy(path, 18.0f, false, 0);
            if (ui.fontSans) {
                if (foundCjk.path) {
                    loadFontZeroCopy(foundCjk.path, 18.0f, true, foundCjk.fontNo);
                }
                break;
            }
        }
    }
    if (!ui.fontSans && foundCjk.path) {
        ui.fontSans = loadFontZeroCopy(foundCjk.path, 18.0f, false, foundCjk.fontNo);
    }
    if (!ui.fontSans) ui.fontSans = io.Fonts->AddFontDefault();

    const CjkCandidate latinSansMediumPaths[] = {
        {"/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf", (5 << 16)},
        {"/usr/share/fonts/adobe-source-sans/SourceSans3-Medium.otf", 0},
        {"/usr/share/fonts/adobe-source-sans/SourceSans3-Semibold.otf", 0},
        {"/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", 0},
        {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 0},
        {"/System/Library/Fonts/SFNS.ttf", 0},
        {"/System/Library/Fonts/HelveticaNeue.ttc", 0},
        {"C:\\Windows\\Fonts\\seguisb.ttf", 0},
    };
    const CjkCandidate cjkMediumPaths[] = {
        {"/usr/share/fonts/noto-cjk/NotoSansCJK-Medium.ttc", 2},
        {"/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 2},
        {"/usr/share/fonts/google-noto-cjk/NotoSansCJK-Medium.ttc", 2},
        {"/System/Library/Fonts/PingFang.ttc", 1},
        {"/System/Library/Fonts/STHeiti Medium.ttc", 0},
        {"C:\\Windows\\Fonts\\msyhbd.ttc", 0},
    };
    CjkCandidate foundCjkMedium = foundCjk;
    for (const auto& cand : cjkMediumPaths) {
        if (fs::exists(cand.path)) {
            foundCjkMedium = cand;
            break;
        }
    }
    for (const auto& cand : latinSansMediumPaths) {
        if (fs::exists(cand.path)) {
            ui.fontSansMedium = loadFontZeroCopy(cand.path, 18.0f, false, cand.fontNo);
            if (ui.fontSansMedium) {
                if (foundCjkMedium.path) {
                    loadFontZeroCopy(foundCjkMedium.path, 18.0f, true, foundCjkMedium.fontNo);
                }
                break;
            }
        }
    }
    if (!ui.fontSansMedium) ui.fontSansMedium = ui.fontSans;

    const char* monoFontPaths[] = {
        "/usr/share/fonts/Adwaita/AdwaitaMono-Regular.ttf",
        "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/TTF/JetBrainsMono-Medium.ttf",
        "/usr/share/fonts/TTF/JetBrainsMonoNLNerdFontMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "C:\\Windows\\Fonts\\consola.ttf"
    };
    for (const char* path : monoFontPaths) {
        if (fs::exists(path)) {
            ui.fontMono = loadFontZeroCopy(path, 15.0f, false, 0);
            if (ui.fontMono) {
                if (foundCjk.path) {
                    loadFontZeroCopy(foundCjk.path, 15.0f, true, foundCjk.fontNo);
                }
                break;
            }
        }
    }
    if (!ui.fontMono) ui.fontMono = ui.fontSans;
    io.FontDefault = ui.fontSans;
}

void releaseUiFontPages(const UiViewState& ui) {
#ifndef _WIN32
    for (const auto& mf : ui.mappedFonts) {
        ::madvise(mf.ptr, mf.size, MADV_DONTNEED);
    }
#else
    (void)ui;
#endif
}

void unmapUiFonts(UiViewState& ui) {
#ifndef _WIN32
    for (const auto& mf : ui.mappedFonts) {
        ::munmap(mf.ptr, mf.size);
    }
    ui.mappedFonts.clear();
#else
    (void)ui;
#endif
}

SDL_Surface* createUpixWindowIcon() {
    SDL_Surface* base = RasterizeUpixIconSurface(32);
    if (!base) return nullptr;
    constexpr int kAltSizes[] = {48, 64, 128};
    for (int sz : kAltSizes) {
        if (SDL_Surface* alt = RasterizeUpixIconSurface(sz)) {
            SDL_AddSurfaceAlternateImage(base, alt);
            SDL_DestroySurface(alt);
        }
    }
    return base;
}

namespace {

using SetImeDataFn = void (*)(ImGuiContext* ctx, ImGuiViewport* viewport, ImGuiPlatformImeData* data);

struct SdlImeWrapperState {
    SetImeDataFn origFn = nullptr;
    SDL_Window* window = nullptr;
};

SdlImeWrapperState& imeWrapperState() {
    static SdlImeWrapperState s;
    return s;
}

void wrappedSdlSetImeData(ImGuiContext* ctx, ImGuiViewport* viewport, ImGuiPlatformImeData* data) {
    auto& st = imeWrapperState();
    if (!st.origFn) return;
    if (!data) {
        st.origFn(ctx, viewport, data);
        return;
    }

    SDL_Window* win = st.window;
    if (!win && viewport && viewport->PlatformHandle) {
        win = static_cast<SDL_Window*>(viewport->PlatformHandle);
    }
    int winW = 0, winH = 0, fbW = 0, fbH = 0;
    float scaleX = 1.0f, scaleY = 1.0f;
    getWindowPixelScale(win, winW, winH, fbW, fbH, scaleX, scaleY);

    ImGuiPlatformImeData scaled = *data;
    if (scaleX > 0.0f) {
        const float vpX = viewport ? viewport->Pos.x : 0.0f;
        scaled.InputPos.x = vpX + (data->InputPos.x - vpX) / scaleX;
    }
    if (scaleY > 0.0f) {
        const float vpY = viewport ? viewport->Pos.y : 0.0f;
        scaled.InputPos.y = vpY + (data->InputPos.y - vpY) / scaleY;
        scaled.InputLineHeight = data->InputLineHeight / scaleY;
    }
    st.origFn(ctx, viewport, &scaled);
}

} // namespace

void getWindowPixelScale(SDL_Window* window, int& outWinW, int& outWinH,
                         int& outFbW, int& outFbH, float& outScaleX, float& outScaleY) {
    outWinW = 0;
    outWinH = 0;
    outFbW = 0;
    outFbH = 0;
    outScaleX = 1.0f;
    outScaleY = 1.0f;
    if (!window) return;
    SDL_GetWindowSize(window, &outWinW, &outWinH);
    SDL_GetWindowSizeInPixels(window, &outFbW, &outFbH);
    if (outWinW > 0 && outFbW > 0) {
        outScaleX = static_cast<float>(outFbW) / static_cast<float>(outWinW);
    }
    if (outWinH > 0 && outFbH > 0) {
        outScaleY = static_cast<float>(outFbH) / static_cast<float>(outWinH);
    }
}

void installSdlImeScaleWrapper(SDL_Window* window) {
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    auto& st = imeWrapperState();
    st.window = window;
    if (pio.Platform_SetImeDataFn && pio.Platform_SetImeDataFn != wrappedSdlSetImeData) {
        st.origFn = pio.Platform_SetImeDataFn;
        pio.Platform_SetImeDataFn = wrappedSdlSetImeData;
    }
}

void syncImGuiStyleScale(float dpiScale) {
    const float targetScale = (dpiScale > 0.0f) ? dpiScale : 1.0f;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    static ImGuiContext* s_lastCtx = nullptr;
    static float s_lastScale = -1.0f;
    if (ctx == s_lastCtx && std::fabs(targetScale - s_lastScale) <= 1e-4f) {
        return;
    }
    s_lastCtx = ctx;
    s_lastScale = targetScale;

    ImGuiStyle style;
    style.Colors[ImGuiCol_NavCursor] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.Colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    style.ScaleAllSizes(targetScale);
    ImGui::GetStyle() = style;
}

void beginSdlPhysicalFrame(SDL_Window* window, bool scanAllQueuedEvents) {
    ImGuiContext* g = GImGui;
    const int sdlQueueStart = g ? g->InputEventsQueue.Size : 0;
    ImGui_ImplSDL3_NewFrame();

    int winW = 0, winH = 0, fbW = 0, fbH = 0;
    float scaleX = 1.0f, scaleY = 1.0f;
    getWindowPixelScale(window, winW, winH, fbW, fbH, scaleX, scaleY);

    if (g && (scaleX != 1.0f || scaleY != 1.0f)) {
        const int startIdx = scanAllQueuedEvents ? 0 : sdlQueueStart;
        for (int i = startIdx; i < g->InputEventsQueue.Size; ++i) {
            ImGuiInputEvent& ev = g->InputEventsQueue[i];
            if (ev.Type == ImGuiInputEventType_MousePos &&
                ev.MousePos.PosX > -FLT_MAX && ev.MousePos.PosY > -FLT_MAX) {
                ev.MousePos.PosX *= scaleX;
                ev.MousePos.PosY *= scaleY;
            }
        }
    }

    ImGuiIO& io = ImGui::GetIO();
    if (fbW > 0 && fbH > 0) {
        io.DisplaySize = ImVec2(static_cast<float>(fbW), static_cast<float>(fbH));
    }
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    const float dpiScale = (scaleX > 0.0f) ? scaleX : 1.0f;
    upix::ui::currentDpiScale() = dpiScale;
    syncImGuiStyleScale(dpiScale);
}

SDL_HitTestResult SDLCALL windowHitTestCallback(SDL_Window* win, const SDL_Point* area, void* data) {
    auto* ui = static_cast<UiViewState*>(data);
    if (!win || !area || !ui) return SDL_HITTEST_NORMAL;
    if (ui->modalBlockingHitTest) return SDL_HITTEST_NORMAL;

    int w = 0, h = 0, pw = 0, ph = 0;
    float scaleX = 1.0f, scaleY = 1.0f;
    getWindowPixelScale(win, w, h, pw, ph, scaleX, scaleY);
    const bool maximized = (SDL_GetWindowFlags(win) & SDL_WINDOW_MAXIMIZED) != 0;

    if (!maximized && w > 0 && h > 0) {
        constexpr int kResizeBorder = 6;
        const bool left = area->x < kResizeBorder;
        const bool right = area->x >= w - kResizeBorder;
        const bool top = area->y < kResizeBorder;
        const bool bottom = area->y >= h - kResizeBorder;
        if (top && left) return SDL_HITTEST_RESIZE_TOPLEFT;
        if (top && right) return SDL_HITTEST_RESIZE_TOPRIGHT;
        if (bottom && left) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
        if (bottom && right) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
        if (top) return SDL_HITTEST_RESIZE_TOP;
        if (bottom) return SDL_HITTEST_RESIZE_BOTTOM;
        if (left) return SDL_HITTEST_RESIZE_LEFT;
        if (right) return SDL_HITTEST_RESIZE_RIGHT;
    }

    const float px = static_cast<float>(area->x) * scaleX;
    const float py = static_cast<float>(area->y) * scaleY;
    if (py >= 0.0f && py < upix::ui::dp(kTopbarH) &&
        !ui->topbarBrandRect.contains(px, py) &&
        !ui->topbarTabsRect.contains(px, py) &&
        !ui->topbarRightRect.contains(px, py)) {
        return SDL_HITTEST_DRAGGABLE;
    }
    return SDL_HITTEST_NORMAL;
}

} // namespace upix::app
