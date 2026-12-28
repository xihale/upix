#include "app/clipboard.hpp"
#include "app/event_wait_policy.hpp"
#include "app/idle_wait.hpp"
#include "app/internal.hpp"
#include "app/texture_upload_helpers.hpp"
#include "app_state.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/serve/daemon_control.hpp"
#include "i18n.hpp"
#include "utils/image.hpp"
#include "utils/logger.hpp"
#include "views/common.hpp"

#include "imgui.h"
#include "imgui_internal.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_vulkan.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#ifndef _WIN32
#include <sys/resource.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

using upix::views::DialogBridge;
using upix::views::UiViewState;
using upix::views::kTopbarH;
using upix::views::renderModelsPage;
using upix::views::renderPairingModal;
using upix::views::renderRemotePage;
using upix::views::renderSettingsPage;
using upix::views::renderTopBar;
using upix::views::renderWorkbench;

namespace {

bool ParseSizeArg(const char* s, int& outW, int& outH) {
    if (!s) return false;
    const char* sep = std::strchr(s, 'x');
    if (!sep) sep = std::strchr(s, 'X');
    if (!sep || sep == s || *(sep + 1) == '\0') return false;
    char* endW = nullptr;
    long w = std::strtol(s, &endW, 10);
    if (endW != sep) return false;
    char* endH = nullptr;
    long h = std::strtol(sep + 1, &endH, 10);
    if (!endH || *endH != '\0') return false;
    if (w < 320 || h < 240 || w > 8192 || h > 8192) return false;
    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

struct WindowVisibilityFlags {
    bool minimized = false;
    bool occluded = false;
    bool hidden = false;

    bool isNonVisible() const { return minimized || occluded || hidden; }
};

WindowVisibilityFlags queryWindowVisibility(SDL_Window* window) {
    if (!window) return {};
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    return {
        .minimized = (flags & SDL_WINDOW_MINIMIZED) != 0,
        .occluded = (flags & SDL_WINDOW_OCCLUDED) != 0,
        .hidden = (flags & SDL_WINDOW_HIDDEN) != 0,
    };
}

constexpr double kNoticeAutoDismissSec = upix::app::kNoticeAutoDismissSec;
constexpr double kNoticeFadeOutSec = upix::app::kNoticeFadeOutSec;

void renderNoticeToast(ImDrawList* rootDl, ImVec2 winSize, UiViewState& ui,
                       upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                       int& redrawFrames) {
    using namespace upix::ui;
    const auto now = std::chrono::steady_clock::now();

    if (snap.notice.empty()) {
        ui.noticeToastVisible = false;
        ui.noticeToastHovered = false;
        ui.noticeToastTimerActive = false;
        ui.noticeToastFading = false;
        ui.noticeToastElapsedSec = 0.0;
        return;
    }

    if (snap.notice_seq != ui.noticeToastSeq || !ui.noticeToastVisible) {
        ui.noticeToastSeq = snap.notice_seq;
        ui.noticeToastVisible = true;
        ui.noticeToastElapsedSec = 0.0;
        ui.noticeToastFading = false;
        ui.noticeToastLastTick = now;
    }

    const bool pairingOpen = !snap.host.pending_device.empty();
    const bool autoDismiss = (snap.notice_severity != upix::gui::NoticeSeverity::Error);
    const bool reduce = motion::reduceMotion();

    if (autoDismiss && !ui.noticeToastHovered && !pairingOpen) {
        const double dt = std::chrono::duration<double>(now - ui.noticeToastLastTick).count();
        ui.noticeToastElapsedSec += upix::app::clampNoticeToastDt(dt);
    }
    ui.noticeToastLastTick = now;

    float alpha = 1.0f;
    if (autoDismiss) {
        if (ui.noticeToastHovered) {
            // Hover pauses countdown and holds full opacity if hovered during fade-out.
            ui.noticeToastElapsedSec = std::min(ui.noticeToastElapsedSec, kNoticeAutoDismissSec - 0.05);
            ui.noticeToastFading = false;
            ui.noticeToastTimerActive = false;
        } else if (ui.noticeToastElapsedSec >= kNoticeAutoDismissSec) {
            if (reduce) {
                app.clearNotice();
                ui.noticeToastVisible = false;
                ui.noticeToastTimerActive = false;
                ui.noticeToastFading = false;
                redrawFrames = std::max(redrawFrames, 2);
                return;
            }
            const double fadeElapsed = ui.noticeToastElapsedSec - kNoticeAutoDismissSec;
            if (fadeElapsed >= kNoticeFadeOutSec) {
                app.clearNotice();
                ui.noticeToastVisible = false;
                ui.noticeToastTimerActive = false;
                ui.noticeToastFading = false;
                redrawFrames = std::max(redrawFrames, 2);
                return;
            }
            alpha = std::clamp(1.0f - static_cast<float>(fadeElapsed / kNoticeFadeOutSec), 0.0f, 1.0f);
            ui.noticeToastFading = true;
            ui.noticeToastTimerActive = true;
            redrawFrames = std::max(redrawFrames, 2);
        } else {
            ui.noticeToastFading = false;
            ui.noticeToastTimerActive = !pairingOpen;
        }
    } else {
        ui.noticeToastFading = false;
        ui.noticeToastTimerActive = false;
    }

    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    ImFont* sans = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    const float bodyFs = dp(geist::type::BODY_SMALL);
    const float snappedFs = snapFontPx(bodyFs);
    const float inset = dp(24.0f);
    const float padX = dp(14.0f);
    const float padY = dp(10.0f);
    const float gap = dp(10.0f);
    const float iconSz = dp(16.0f);
    const float closeSz = dp(24.0f);
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);

    const float maxToastW = std::min(dp(460.0f), std::max(dp(220.0f), winSize.x - inset * 2.0f));
    const float chromeW = padX * 2.0f + iconSz + gap + closeSz + gap;
    const float maxTextW = std::max(dp(80.0f), maxToastW - chromeW);
    const ImVec2 rawTextSz = sans
        ? sans->CalcTextSizeA(snappedFs, FLT_MAX, maxTextW, snap.notice.c_str())
        : ImVec2(dp(120.0f), snappedFs);
    const float textW = std::min(maxTextW, std::ceil(rawTextSz.x) + dp(2.0f));
    const float textH = std::max(snappedFs, std::ceil(rawTextSz.y) + dp(1.0f));

    const float toastW = std::min(maxToastW, std::ceil(chromeW + textW));
    const float toastH = std::max(dp(44.0f), std::ceil(std::max(textH, closeSz) + padY * 2.0f));
    const ImVec2 p1 = snapPt(winSize.x - inset, winSize.y - inset);
    const ImVec2 p0 = snapPt(p1.x - toastW, p1.y - toastH);

    ui.noticeToastHovered = !pairingOpen && ctl::mouseIn(p0, p1);

    // Render on the foreground draw list normally; fall back to root window draw list
    // when the pairing modal is active so the toast always renders below the pairing modal.
    ImDrawList* dl = pairingOpen ? rootDl : ImGui::GetForegroundDrawList();
    if (!dl) return;

    // Surface + shadow matching Geist Menu finish with fade alpha support.
    if (dark) {
        ctl::detail::drawOuter(dl, p0, p1, rLg, ctl::shadowBlack(4.0f, 12.0f, 0.0f, 0.50f * alpha));
        ctl::detail::drawOuter(dl, p0, p1, rLg, ctl::shadowBlack(12.0f, 32.0f, -4.0f, 0.72f * alpha));
    } else {
        ctl::detail::drawOuter(dl, p0, p1, rLg, ctl::shadowBlack(2.0f, 2.0f, 0.0f, 0.03f * alpha));
        ctl::detail::drawOuter(dl, p0, p1, rLg, ctl::shadowBlack(8.0f, 16.0f, -4.0f, 0.14f * alpha));
    }

    const ImU32 fillCol = withAlpha(t.popupBg, alpha);
    const ImU32 borderBase = (snap.notice_severity == upix::gui::NoticeSeverity::Error)
        ? t.errorBorder
        : t.outlineStrong;
    const ImU32 borderCol = withAlpha(borderBase, alpha);
    dl->AddRectFilled(p0, p1, fillCol, rLg);
    dl->AddRect(p0, p1, borderCol, rLg, 0, hairlinePx());

    const char* iconName = "info";
    ImU32 iconCol = t.accent;
    if (snap.notice_severity == upix::gui::NoticeSeverity::Warning) {
        iconName = "alert-circle";
        iconCol = t.warning;
    } else if (snap.notice_severity == upix::gui::NoticeSeverity::Error) {
        iconName = "alert-circle";
        iconCol = t.error;
    }
    const float midY = (p0.y + p1.y) * 0.5f;
    const ImVec2 iconCenter = snapPt(p0.x + padX + iconSz * 0.5f, midY);
    drawIcon(dl, iconName, iconCenter, iconSz, withAlpha(iconCol, alpha), dp(1.6f));

    const float textX = p0.x + padX + iconSz + gap;
    const float textY = (rawTextSz.y <= snappedFs * 1.45f)
        ? drawTextPosYCentered(sans, snappedFs, p0.y, p1.y, snap.notice.c_str())
        : snapPx(p0.y + (toastH - textH) * 0.5f);
    if (sans) {
        dl->AddText(sans, snappedFs, snapPt(textX, textY), withAlpha(t.ink, alpha),
                    snap.notice.c_str(), nullptr, maxTextW);
    }

    const ImVec2 closePos = snapPt(p1.x - padX - closeSz, midY - closeSz * 0.5f);
    if (!pairingOpen && ctl::iconAction(dl, ImGui::GetID("global.notice_toast.dismiss"),
                                        closePos, closeSz, "x",
                                        upix::i18n::tr(upix::i18n::Key::ToastDismissTip),
                                        sans, dp(12.0f), rMd, true, false)) {
        app.clearNotice();
        ui.noticeToastVisible = false;
        ui.noticeToastHovered = false;
        ui.noticeToastTimerActive = false;
        ui.noticeToastFading = false;
        redrawFrames = std::max(redrawFrames, 2);
    } else if (pairingOpen) {
        drawIcon(dl, "x", ImVec2(closePos.x + closeSz * 0.5f, closePos.y + closeSz * 0.5f),
                 dp(12.0f), withAlpha(t.mute, alpha));
    }
}

} // namespace

int main(int argc, char** argv) {
    if (auto rc = upix::maybe_run_internal_serve_daemon(argc, argv)) {
        return *rc;
    }
    std::string fixtureState;
    std::string shotPath;
    int benchFrames = 0;
    bool auditMotion = false;
    bool forceOffscreen = false;
    std::optional<bool> themeOverride;
    int targetW = 1280;
    int targetH = 840;
    float offscreenScale = 1.0f;
    bool customSize = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--version") == 0 || std::strcmp(argv[i], "-v") == 0) {
            std::fputs("upix " UPIX_VERSION "\n", stdout);
            return 0;
        } else if (std::strcmp(argv[i], "--serve-daemon") == 0) {
            upix::ServeDaemonOptions opts;
            opts.models_dir = upix::default_models_dir();
            for (int j = i + 1; j < argc; ++j) {
                std::string_view arg = argv[j];
                if (arg.starts_with("--idle-seconds=")) {
                    opts.idle_timeout_s = std::max(1, std::atoi(std::string(arg.substr(15)).c_str()));
                }
            }
            return upix::run_serve_daemon(opts);
        } else if (std::strcmp(argv[i], "--state") == 0 && i + 1 < argc) {
            fixtureState = argv[++i];
        } else if (std::strcmp(argv[i], "--shot") == 0 && i + 1 < argc) {
            shotPath = argv[++i];
        } else if (std::strcmp(argv[i], "--bench") == 0 && i + 1 < argc) {
            benchFrames = std::max(1, std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--audit-motion") == 0) {
            auditMotion = true;
        } else if (std::strcmp(argv[i], "--offscreen") == 0) {
            forceOffscreen = true;
        } else if (std::strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            offscreenScale = std::clamp(std::strtof(argv[++i], nullptr), 0.5f, 4.0f);
        } else if (std::strcmp(argv[i], "--theme") == 0 && i + 1 < argc) {
            const char* tv = argv[++i];
            if (std::strcmp(tv, "dark") == 0) themeOverride = true;
            else if (std::strcmp(tv, "light") == 0) themeOverride = false;
            else {
                std::fprintf(stderr, "Unknown --theme value '%s' (expected 'dark' or 'light')\n", tv);
                return 1;
            }
        } else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            const char* sv = argv[++i];
            if (!ParseSizeArg(sv, targetW, targetH)) {
                std::fprintf(stderr, "Invalid --size value '%s' (expected WxH, e.g. 1280x840)\n", sv);
                return 1;
            }
            customSize = true;
        }
    }

    auto& ctx = upix::app::vk();
    const bool offscreen = forceOffscreen || !shotPath.empty() || benchFrames > 0 || auditMotion;
    ctx.offscreenMode = offscreen;

    // Initialize the desktop rotating diagnostic log file before SDL/Vulkan init
    // so early startup failures are captured on disk and in the in-memory ring buffer.
    if (!offscreen) {
        const fs::path logsDir = upix::gui::defaultLogsDir();
        upix::Logger::instance().set_log_file(logsDir / "desktop.log");
    }

    // Temporarily scope VK_LOADER_DRIVERS_SELECT ONLY during GUI Vulkan device init so
    // in-process ncnn discrete-GPU compute inference still sees all Vulkan drivers!
#ifndef _WIN32
    const char* prevDriversEnv = std::getenv("VK_LOADER_DRIVERS_SELECT");
    std::optional<std::string> savedDrivers = prevDriversEnv ? std::optional<std::string>(prevDriversEnv) : std::nullopt;
    setenv("VK_LOADER_LAYERS_DISABLE", "~all~", 0);
    bool scopedIntel = false;
    if (!savedDrivers.has_value() &&
        (fs::exists("/usr/share/vulkan/icd.d/intel_icd.x86_64.json") ||
         fs::exists("/usr/share/vulkan/icd.d/intel_icd.json"))) {
        setenv("VK_LOADER_DRIVERS_SELECT", "intel*", 1);
        scopedIntel = true;
    }
#endif

    SDL_Window* window = nullptr;
    ImGui_ImplVulkanH_Window* wd = &ctx.mainWindowData;
    VkImageUsageFlags extraUsage = 0;

    if (offscreen) {
        upix::app::setupVulkan({}, false);
        const uint32_t fbW = static_cast<uint32_t>(
            std::max<long>(1, std::lround(static_cast<float>(targetW) * offscreenScale)));
        const uint32_t fbH = static_cast<uint32_t>(
            std::max<long>(1, std::lround(static_cast<float>(targetH) * offscreenScale)));
        upix::app::createOffscreenTarget(&ctx.offscreen, fbW, fbH);
    } else {
        SDL_SetAppMetadata("Upix", UPIX_VERSION, "io.upix");
#if defined(__linux__) && !defined(__ANDROID__)
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
#endif
        SDL_SetHint(SDL_HINT_IME_IMPLEMENTED_UI, "0");

        if (!SDL_Init(SDL_INIT_VIDEO)) {
            LOG_ERROR("SDL", "SDL_Init failed: {}", SDL_GetError());
            return 1;
        }

        if (!customSize) {
            SDL_Rect ub{};
            const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
            if (primary != 0 && SDL_GetDisplayUsableBounds(primary, &ub) && ub.w > 0 && ub.h > 0) {
                targetW = std::min(targetW, std::max(1040, ub.w - 48));
                targetH = std::min(targetH, std::max(680, ub.h - 48));
            }
        }

        SDL_WindowFlags windowFlags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE |
                                      SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS;
        window = SDL_CreateWindow("Upix", targetW, targetH, windowFlags);
        if (!window) {
            LOG_ERROR("SDL", "SDL_CreateWindow failed: {}", SDL_GetError());
            return 1;
        }
        SDL_SetWindowMinimumSize(window, 1040, 680);
        if (SDL_Surface* icon = upix::app::createUpixWindowIcon()) {
            if (!SDL_SetWindowIcon(window, icon)) {
                LOG_ERROR("SDL", "SDL_SetWindowIcon failed: {}", SDL_GetError());
            }
            SDL_DestroySurface(icon);
        }

        uint32_t sdlExtCount = 0;
        const char* const* sdlExts = SDL_Vulkan_GetInstanceExtensions(&sdlExtCount);
        std::vector<const char*> extensions(sdlExts, sdlExts + sdlExtCount);
        upix::app::setupVulkan(extensions, true);

        VkSurfaceKHR surface = VK_NULL_HANDLE;
        if (!SDL_Vulkan_CreateSurface(window, ctx.instance, ctx.allocator, &surface)) {
            LOG_ERROR("SDL", "SDL_Vulkan_CreateSurface failed: {}", SDL_GetError());
            return 1;
        }

        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        upix::app::setupVulkanWindow(wd, surface, w, h, extraUsage);
    }

#ifndef _WIN32
    if (scopedIntel) {
        if (savedDrivers.has_value()) setenv("VK_LOADER_DRIVERS_SELECT", savedDrivers->c_str(), 1);
        else unsetenv("VK_LOADER_DRIVERS_SELECT");
    }
#endif

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    {
        ImGuiStyle& style = ImGui::GetStyle();
        style.Colors[ImGuiCol_NavCursor] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        style.Colors[ImGuiCol_NavWindowingHighlight] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    }

    UiViewState ui;
    ui.showWindowControls = !offscreen || !shotPath.empty();
    if (!offscreen && window) {
        if (!SDL_SetWindowHitTest(window, upix::app::windowHitTestCallback, &ui)) {
            LOG_ERROR("SDL", "SDL_SetWindowHitTest failed: {}", SDL_GetError());
        }
    }
    upix::app::loadUiFonts(io, ui);

    if (!offscreen) {
        ImGui_ImplSDL3_InitForVulkan(window);
        upix::app::installSdlImeScaleWrapper(window);
    }
    ImGui_ImplVulkan_InitInfo initInfo = {};
    initInfo.Instance = ctx.instance;
    initInfo.PhysicalDevice = ctx.physicalDevice;
    initInfo.Device = ctx.device;
    initInfo.QueueFamily = ctx.queueFamily;
    initInfo.Queue = ctx.queue;
    initInfo.PipelineCache = ctx.pipelineCache;
    initInfo.DescriptorPoolSize = 512;
    initInfo.MinImageCount = offscreen ? 2u : ctx.minImageCount;
    initInfo.ImageCount = offscreen ? 2u : wd->ImageCount;
    initInfo.Allocator = ctx.allocator;
    initInfo.PipelineInfoMain.RenderPass = offscreen ? ctx.offscreen.renderPass : wd->RenderPass;
    initInfo.PipelineInfoMain.Subpass = 0;
    initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    initInfo.CheckVkResultFn = upix::app::checkVkResult;
    ImGui_ImplVulkan_Init(&initInfo);

    if ((!fixtureState.empty() || auditMotion) && !std::getenv("UPIX_FAKE")) {
#ifdef _WIN32
        _putenv_s("UPIX_FAKE", "1");
#else
        setenv("UPIX_FAKE", "1", 1);
#endif
    }
    upix::gui::AppState app;
    const Uint32 wakeupEventType = offscreen ? 0u : SDL_RegisterEvents(1);
    auto pushWakeup = [wakeupEventType]() {
        if (wakeupEventType != 0u) {
            SDL_Event ev{};
            ev.type = wakeupEventType;
            SDL_PushEvent(&ev);
        }
    };
    if (!offscreen && wakeupEventType != 0u) {
        app.setWakeupCallback(pushWakeup);
        upix::app::setTextureWakeupCallback(pushWakeup);
    }

    if (!fixtureState.empty()) {
        std::string resolvedState = fixtureState;
        if (resolvedState.rfind("light_", 0) == 0) {
            resolvedState = resolvedState.substr(6);
            if (!themeOverride.has_value()) themeOverride = false;
        }
        app.applyFixture(resolvedState);
        if (resolvedState == "models" || resolvedState == "models-error" || resolvedState == "models_error" ||
            resolvedState == "models-error-banner" || resolvedState == "models_error_banner") ui.activeTab = 1;
        else if (resolvedState == "host" || resolvedState == "host-idle" || resolvedState == "host_idle" || resolvedState == "pairing") ui.activeTab = 2;
        else if (resolvedState == "settings") ui.activeTab = 3;
        else if (resolvedState == "picker") ui.showModelPicker = true;
    }
    if (themeOverride.has_value()) {
        app.setDarkMode(*themeOverride, false);
    }
    {
        auto initSnap = app.snapshot();
        upix::i18n::set_preference(initSnap.language);
        upix::ui::geist::mode() = initSnap.dark_mode ? upix::ui::geist::Mode::Dark : upix::ui::geist::Mode::Light;
        upix::ui::motion::reduceMotion() = initSnap.reduce_motion;
    }

    if (auditMotion) {
        bool pass = upix::app::runAuditMotion(
            wd, offscreen ? &ctx.offscreen : nullptr, window, app, ui, themeOverride, offscreenScale);
        vkDeviceWaitIdle(ctx.device);
        upix::app::flushDestroyQueue(true);
        ImGui_ImplVulkan_Shutdown();
        if (!offscreen) ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        if (offscreen) upix::app::destroyOffscreenTarget(&ctx.offscreen);
        else upix::app::cleanupVulkanWindow();
        upix::app::cleanupVulkan();
        if (!offscreen) {
            SDL_DestroyWindow(window);
            SDL_Quit();
        }
        upix::app::unmapUiFonts(ui);
        return pass ? 0 : 1;
    }

    auto dlgAlive = std::make_shared<std::atomic<bool>>(true);
    DialogBridge dlgFiles{&app, 0, dlgAlive, false};
    DialogBridge dlgFolder{&app, 1, dlgAlive, false};
    DialogBridge dlgOutDir{&app, 2, dlgAlive, false};
    DialogBridge dlgImport{&app, 3, dlgAlive, false};

    if (offscreen) {
        LOG_INFO("Vulkan", "Offscreen Vulkan initialized ({}x{})", targetW, targetH);
    } else {
        const char* driver = SDL_GetCurrentVideoDriver();
        LOG_INFO("Vulkan", "SDL3 driver: {} | Vulkan device initialized", driver ? driver : "unknown");
    }

    bool done = false;
    bool shotOk = true;
    bool wasNonVisible = false;
    int redrawFrames = 4;
    int renderedCount = 0;
    const int benchWarmup = 10;
    std::vector<double> benchFrameMs;
    std::chrono::steady_clock::time_point benchT0;
#ifndef _WIN32
    double benchCpuMs0 = 0.0;
#endif
    double benchPrevMs = 0.0;
    if (benchFrames > 0) redrawFrames = 1 << 30;

    // Deep-idle reaper: once local jobs and the coordinator have both been
    // quiet for UPIX_GPU_DEEP_IDLE_SECS (default 300s, 0 disables), release
    // the process-global Vulkan stack — driver user-space + pipeline caches,
    // ~130 MB RSS that engine teardowns never touch. The next job pays the
    // full re-init on its own thread, so the UI never blocks on it.
    auto gpuDeepIdleReaper = upix::GpuDeepIdleReaper::acquire();

    while (!done) {
        bool stateChanged = app.pollEvents();
        if (stateChanged) redrawFrames = std::max(redrawFrames, 2);

        if (!offscreen) {
            SDL_Event event;
            bool gotEvent = false;
            const auto visibilityBeforeWait = queryWindowVisibility(window);
            const bool nonVisibleBeforeWait = visibilityBeforeWait.isNonVisible();
            double sinceLastTick = 0.0;
            double toastRemainingSec = 0.0;
            if (!nonVisibleBeforeWait && ui.noticeToastTimerActive) {
                sinceLastTick =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - ui.noticeToastLastTick).count();
                toastRemainingSec = std::max(0.0, kNoticeAutoDismissSec - (ui.noticeToastElapsedSec + sinceLastTick));
            }
            const auto waitDecision = upix::app::decideEventWait({
                .redrawFrames = redrawFrames,
                .hasShotPath = !shotPath.empty(),
                .minimized = visibilityBeforeWait.minimized,
                .occluded = visibilityBeforeWait.occluded,
                .hidden = visibilityBeforeWait.hidden,
                .noticeToastTimerActive = ui.noticeToastTimerActive,
                .noticeToastRemainingSec = toastRemainingSec,
            });
            const auto stagingTrimWaitMs =
                !nonVisibleBeforeWait ? upix::app::computeStagingTrimWaitMs(
                                            upix::app::hasOversizedStagingBuffers() && ctx.pendingUploads.empty(),
                                            ctx.lastStagingUploadAt, std::chrono::steady_clock::now())
                                      : std::nullopt;
            const bool animActive =
                !nonVisibleBeforeWait && ui.activeTab == 0 && ui.animPlaying && ui.animTotalFrames > 1;
            Sint32 animWaitMs = -1;
            if (animActive) {
                const double sinceAnimMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ui.animLastTick)
                        .count();
                const double remainingMs =
                    static_cast<double>(ui.currentAnimDelayMs()) - (ui.animAccumMs + std::max(0.0, sinceAnimMs));
                animWaitMs = remainingMs <= 1.0 ? 0 : static_cast<Sint32>(std::ceil(remainingMs));
            }
            if (waitDecision.mode == upix::app::EventWaitMode::Poll) {
                gotEvent = SDL_PollEvent(&event);
            } else if (animWaitMs >= 0) {
                Sint32 waitMs = animWaitMs;
                if (!nonVisibleBeforeWait && ui.noticeToastTimerActive) {
                    waitMs = std::min(waitMs, upix::app::computeNoticeToastWaitMs(ui.noticeToastElapsedSec,
                                                                                  sinceLastTick, ui.noticeToastFading));
                }
                if (stagingTrimWaitMs.has_value()) {
                    waitMs = std::min(waitMs, static_cast<Sint32>(*stagingTrimWaitMs));
                }
                gotEvent = (waitMs > 0) ? SDL_WaitEventTimeout(&event, waitMs) : SDL_PollEvent(&event);
            } else if (!nonVisibleBeforeWait && ui.noticeToastTimerActive) {
                Sint32 waitMs =
                    upix::app::computeNoticeToastWaitMs(ui.noticeToastElapsedSec, sinceLastTick, ui.noticeToastFading);
                if (stagingTrimWaitMs.has_value()) {
                    waitMs = std::min(waitMs, static_cast<Sint32>(*stagingTrimWaitMs));
                }
                gotEvent = (waitMs > 0) ? SDL_WaitEventTimeout(&event, waitMs) : SDL_PollEvent(&event);
            } else if (stagingTrimWaitMs.has_value()) {
                Sint32 waitMs = static_cast<Sint32>(*stagingTrimWaitMs);
                if (wakeupEventType == 0u) {
                    waitMs = std::min(waitMs, static_cast<Sint32>(waitDecision.timeoutMs));
                }
                gotEvent = (waitMs > 0) ? SDL_WaitEventTimeout(&event, waitMs) : SDL_PollEvent(&event);
            } else if (wakeupEventType != 0u) {
                gotEvent = SDL_WaitEvent(&event);
            } else {
                gotEvent = SDL_WaitEventTimeout(&event, waitDecision.timeoutMs);
            }

            std::vector<std::string> droppedPaths;
            while (gotEvent) {
                if (wakeupEventType != 0u && event.type == wakeupEventType) {
                    redrawFrames = std::max(redrawFrames, 2);
                    gotEvent = SDL_PollEvent(&event);
                    continue;
                }
                ImGui_ImplSDL3_ProcessEvent(&event);
                redrawFrames = std::max(redrawFrames, 2);

                if (event.type == SDL_EVENT_QUIT)
                    done = true;
                if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window))
                    done = true;
                if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) {
                    droppedPaths.emplace_back(event.drop.data);
                }
                if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && window &&
                    event.button.windowID == SDL_GetWindowID(window) && !ui.modalBlockingHitTest) {
                    int winW = 0, winH = 0, fbW = 0, fbH = 0;
                    float scaleX = 1.0f, scaleY = 1.0f;
                    upix::app::getWindowPixelScale(window, winW, winH, fbW, fbH, scaleX, scaleY);
                    const float mx = event.button.x * scaleX;
                    const float my = event.button.y * scaleY;
                    const bool inDragBar = (my >= 0.0f && my < upix::ui::dp(kTopbarH) &&
                                            !ui.topbarBrandRect.contains(mx, my) &&
                                            !ui.topbarTabsRect.contains(mx, my) &&
                                            !ui.topbarRightRect.contains(mx, my));
                    if (inDragBar) {
                        if (event.button.button == SDL_BUTTON_RIGHT) {
                            SDL_ShowWindowSystemMenu(window,
                                                     static_cast<int>(event.button.x),
                                                     static_cast<int>(event.button.y));
                        } else if (event.button.button == SDL_BUTTON_LEFT && event.button.clicks == 2) {
                            ui.requestWindowAction = 2;
                        }
                    }
                }
                if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST && window &&
                    event.window.windowID == SDL_GetWindowID(window)) {
                    ui.holdCompareKey = false;
                    ui.holdCompareBtn = false;
                    ui.holdCompareActive = false;
                }
                if (event.type == SDL_EVENT_KEY_DOWN) {
#ifdef __APPLE__
                    const bool ctrl = (event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
#else
                    const bool ctrl = (event.key.mod & SDL_KMOD_CTRL) != 0;
#endif
                    const bool alt = (event.key.mod & SDL_KMOD_ALT) != 0;
                    const bool noMods = !ctrl && !alt && ((event.key.mod & SDL_KMOD_GUI) == 0);
                    const bool modalOpen = ui.showModelPicker || ui.showIpPicker;
                    if (ctrl && event.key.key == SDLK_PERIOD) {
                        app.cancelJob();
                    } else if (ctrl && !alt &&
                               (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) &&
                               ui.activeTab == 0 && !modalOpen && !io.WantTextInput) {
                        auto cur = app.snapshot();
                        const bool jobActive = (cur.job.phase == upix::gui::JobPhase::Running ||
                                                cur.job.phase == upix::gui::JobPhase::Cancelling);
                        if (!cur.inputs.empty() && !jobActive) {
                            app.startJob();
                        }
                    } else if (noMods &&
                               (event.key.key == SDLK_LEFTBRACKET || event.key.key == SDLK_RIGHTBRACKET) &&
                               ui.activeTab == 0 && !modalOpen && !io.WantTextInput && !ImGui::IsAnyItemActive()) {
                        auto cur = app.snapshot();
                        const int nInputs = static_cast<int>(cur.inputs.size());
                        if (nInputs > 1) {
                            const int curIdx = std::clamp(cur.active_input, 0, nInputs - 1);
                            const int delta = (event.key.key == SDLK_LEFTBRACKET) ? -1 : 1;
                            const int nextIdx = std::clamp(curIdx + delta, 0, nInputs - 1);
                            if (nextIdx != curIdx) {
                                app.setActiveInput(nextIdx);
                                ui.scrollFilmstripToActive = true;
                            }
                        }
                    } else if (ctrl && event.key.key == SDLK_O && !io.WantTextInput && ui.activeTab == 0) {
                        ui.requestOpenFiles = true;
                    } else if (ctrl && event.key.key == SDLK_C && !io.WantTextInput && ui.activeTab == 0) {
                        const auto cur = app.snapshot();
                        std::string outPath;
                        if (cur.active_input >= 0 &&
                            static_cast<size_t>(cur.active_input) < cur.inputs.size()) {
                            const auto& activeItem = cur.inputs[static_cast<size_t>(cur.active_input)];
                            if (!activeItem.is_dir) {
                                outPath = activeItem.output_path;
                            } else if (!cur.job.outputs.empty()) {
                                outPath = cur.job.outputs.back();
                            }
                        }
                        if (!outPath.empty()) {
                            upix::app::copyImageFileToClipboard(outPath, app);
                        }
                    } else if (ctrl && event.key.key == SDLK_V && !io.WantTextInput) {
                        bool pasted = false;
                        if (SDL_HasClipboardText()) {
                            char* clip = SDL_GetClipboardText();
                            if (clip) {
                                pasted = app.addFromClipboardText(clip);
                                SDL_free(clip);
                            }
                        }
                        if (!pasted) {
                            pasted = upix::app::pasteImageFromClipboard(app);
                        }
                        if (!pasted) {
                            app.setNotice(upix::i18n::tr(upix::i18n::Key::NoticeClipboardEmpty),
                                          upix::gui::NoticeSeverity::Warning);
                        }
                    } else if (event.key.key == SDLK_ESCAPE) {
                        auto cur = app.snapshot();
                        if (!cur.host.pending_device.empty()) {
                            app.hostDecide(false);
                        } else if (ui.showModelPicker) {
                            ui.showModelPicker = false;
                        } else if (ui.showIpPicker) {
                            ui.showIpPicker = false;
                        } else if (cur.job.phase == upix::gui::JobPhase::Running) {
                            app.cancelJob();
                        } else if (ui.noticeToastVisible && !cur.notice.empty()) {
                            app.clearNotice();
                            ui.noticeToastVisible = false;
                            ui.noticeToastHovered = false;
                            ui.noticeToastTimerActive = false;
                            ui.noticeToastFading = false;
                        }
                    } else if (ctrl && event.key.key == SDLK_1) {
                        ui.activeTab = 0;
                    } else if (ctrl && event.key.key == SDLK_2) {
                        ui.activeTab = 1;
                    } else if (ctrl && event.key.key == SDLK_3) {
                        ui.activeTab = 2;
                    } else if (ctrl && event.key.key == SDLK_4) {
                        ui.activeTab = 3;
                    }
                }
                gotEvent = SDL_PollEvent(&event);
            }
            if (!droppedPaths.empty()) {
                app.addPathsAsync(droppedPaths);
            }
            if (app.pollEvents()) {
                redrawFrames = std::max(redrawFrames, 2);
            }

            if (done) break;

            const bool wasNonVisibleBefore = wasNonVisible;
            const bool isNonVisible = queryWindowVisibility(window).isNonVisible();
            if (upix::app::updateWindowVisibilityState(isNonVisible, wasNonVisible, redrawFrames)) {
                if (!wasNonVisibleBefore) {
                    upix::app::reclaimStagingBuffersOnNonVisible();
                }
                continue;
            }

            if (upix::app::hasOversizedStagingBuffers() && ctx.pendingUploads.empty()) {
                const auto trimWait = upix::app::computeStagingTrimWaitMs(true, ctx.lastStagingUploadAt,
                                                                          std::chrono::steady_clock::now());
                if (trimWait.has_value() && *trimWait == 0) {
                    upix::app::reclaimStagingBuffersForIdle();
                }
            }

            if (ui.noticeToastTimerActive) {
                const double elapsed = ui.noticeToastElapsedSec +
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - ui.noticeToastLastTick).count();
                if (ui.noticeToastFading || elapsed >= kNoticeAutoDismissSec) {
                    redrawFrames = std::max(redrawFrames, 2);
                }
            }

            if (ui.activeTab == 0 && ui.animPlaying && ui.animTotalFrames > 1) {
                const auto nowAnim = std::chrono::steady_clock::now();
                const double dtMs = std::clamp(
                    std::chrono::duration<double, std::milli>(nowAnim - ui.animLastTick).count(), 0.0, 250.0);
                ui.animLastTick = nowAnim;
                ui.animAccumMs += dtMs;
                int guard = 0;
                bool frameChanged = false;
                while (ui.animAccumMs >= static_cast<double>(ui.currentAnimDelayMs()) && guard++ < 8) {
                    ui.animAccumMs -= static_cast<double>(ui.currentAnimDelayMs());
                    if (ui.animFrameIdx + 1 < ui.animTotalFrames) {
                        ++ui.animFrameIdx;
                        frameChanged = true;
                    } else if (ui.animLoop) {
                        ui.animFrameIdx = 0;
                        frameChanged = true;
                    } else {
                        ui.animPlaying = false;
                        ui.animAccumMs = 0.0;
                        frameChanged = true;
                        break;
                    }
                }
                if (frameChanged) {
                    redrawFrames = std::max(redrawFrames, 2);
                }
            }

            if (shotPath.empty() && redrawFrames <= 0) {
                continue;
            }

            int fbWidth = 0, fbHeight = 0;
            SDL_GetWindowSizeInPixels(window, &fbWidth, &fbHeight);
            if (fbWidth > 0 && fbHeight > 0 &&
                (ctx.swapChainRebuild || wd->Width != fbWidth || wd->Height != fbHeight)) {
                ImGui_ImplVulkan_SetMinImageCount(ctx.minImageCount);
                ImGui_ImplVulkanH_CreateOrResizeWindow(
                    ctx.instance, ctx.physicalDevice, ctx.device, wd, ctx.queueFamily,
                    ctx.allocator, fbWidth, fbHeight, ctx.minImageCount, extraUsage);
                wd->FrameIndex = 0;
                ctx.swapChainRebuild = false;
            }
        } else {
            io.DisplaySize = ImVec2(static_cast<float>(ctx.offscreen.width),
                                    static_cast<float>(ctx.offscreen.height));
            io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
            io.DeltaTime = 1.0f / 60.0f;
            upix::ui::currentDpiScale() = offscreenScale;
            upix::app::syncImGuiStyleScale(offscreenScale);
        }

        upix::app::flushDestroyQueue(false);

        ImGui_ImplVulkan_NewFrame();
        if (!offscreen) {
            upix::app::beginSdlPhysicalFrame(window);
        }

        if (benchFrames > 0 && renderedCount == benchWarmup) {
            benchT0 = std::chrono::steady_clock::now();
#ifndef _WIN32
            struct rusage ru{};
            getrusage(RUSAGE_SELF, &ru);
            benchCpuMs0 = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000.0 +
                          static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000.0;
#endif
        }

        auto snapPtr = app.snapshotPtr();
        const auto& snap = *snapPtr;
        upix::ui::geist::mode() = snap.dark_mode ? upix::ui::geist::Mode::Dark : upix::ui::geist::Mode::Light;
        upix::ui::motion::reduceMotion() = snap.reduce_motion || !shotPath.empty();
        upix::ui::motion::beginMotionFrame();
        dlgFolder.recursive.store(snap.recursive, std::memory_order_release);

        ImGui::NewFrame();

        ImVec2 winSize = io.DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(winSize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##upix_root", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoBackground);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const auto& gt = upix::ui::geist::tokens();
        dl->AddRectFilled(ImVec2(0, 0), winSize, gt.bg);

        if (upix::app::ensureStageTextures(ui, snap, offscreen || !shotPath.empty())) {
            redrawFrames = std::max(redrawFrames, 2);
        }

        ui.windowMaximized = !offscreen && window &&
                             ((SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0);
        renderTopBar(dl, winSize, ui, snap);
        if (!offscreen && window && ui.requestWindowAction != 0) {
            if (ui.requestWindowAction == 1) {
                SDL_MinimizeWindow(window);
            } else if (ui.requestWindowAction == 2) {
                if (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) {
                    SDL_RestoreWindow(window);
                } else {
                    SDL_MaximizeWindow(window);
                }
            } else if (ui.requestWindowAction == 3) {
                done = true;
            }
            ui.requestWindowAction = 0;
            redrawFrames = std::max(redrawFrames, 2);
        }
        if (ui.prevRenderedTab < 0) {
            ui.prevRenderedTab = ui.activeTab;
        } else if (ui.prevRenderedTab != ui.activeTab) {
            if (!upix::ui::motion::reduceMotion()) {
                ui.tabTransitionActive = true;
                ui.tabTransitionStartSec = ImGui::GetTime();
            }
            ui.prevRenderedTab = ui.activeTab;
        }
        if (ui.activeTab == 0) {
            renderWorkbench(dl, winSize, ui, app, snap, window, &dlgFiles, &dlgFolder, &dlgOutDir);
        } else if (ui.activeTab == 1) {
            renderModelsPage(dl, winSize, ui, app, snap, window, &dlgImport);
        } else if (ui.activeTab == 2) {
            renderRemotePage(dl, winSize, ui, app, snap);
        } else if (ui.activeTab == 3) {
            renderSettingsPage(dl, winSize, ui, app, snap);
        }
        if (ui.tabTransitionActive) {
            constexpr double kTabDurSec = 0.12;
            const double elapsed = ImGui::GetTime() - ui.tabTransitionStartSec;
            if (upix::ui::motion::reduceMotion() || elapsed >= kTabDurSec) {
                ui.tabTransitionActive = false;
            } else {
                const float p = std::clamp(static_cast<float>(elapsed / kTabDurSec), 0.0f, 1.0f);
                const float inv = 1.0f - p;
                const float ease = 1.0f - inv * inv * inv;
                const ImVec2 paneMin(0.0f, upix::ui::dp(upix::views::kTopbarH));
                ImDrawList* fdl = ImGui::GetForegroundDrawList();
                fdl->AddRectFilled(paneMin, winSize, upix::ui::withAlpha(gt.bg, (1.0f - ease) * 0.58f));
                redrawFrames = std::max(redrawFrames, 2);
            }
        }
        renderNoticeToast(dl, winSize, ui, app, snap, redrawFrames);
        renderPairingModal(dl, winSize, ui, app, snap);

        if (ui.themeRevealActive) {
            const int curFbW = offscreen ? static_cast<int>(ctx.offscreen.width) : wd->Width;
            const int curFbH = offscreen ? static_cast<int>(ctx.offscreen.height) : wd->Height;
            constexpr double kThemeRevealSec = 0.42;
            const double elapsed = ImGui::GetTime() - ui.themeRevealStartSec;
            const double progress = std::clamp(elapsed / kThemeRevealSec, 0.0, 1.0);
            if (!ui.themeRevealTex.valid() || ui.themeRevealFbW != curFbW || ui.themeRevealFbH != curFbH ||
                winSize.x <= 1.0f || winSize.y <= 1.0f || progress >= 1.0) {
                ui.themeRevealActive = false;
                upix::app::queueDestroyVulkanTexture(ui.themeRevealTex);
                redrawFrames = std::max(redrawFrames, 4);
            } else {
                const float inv = 1.0f - static_cast<float>(progress);
                const float eased = 1.0f - inv * inv * inv;
                const ImVec2 origin = (ui.themeOrigin.x > 0.0f || ui.themeOrigin.y > 0.0f)
                    ? ui.themeOrigin
                    : ImVec2(winSize.x * 0.5f, winSize.y * 0.5f);
                const float maxR = std::hypot(std::max(origin.x, winSize.x - origin.x),
                                              std::max(origin.y, winSize.y - origin.y));
                const float r = maxR * eased;
                const float outerR = maxR + upix::ui::dp(32.0f);
                constexpr int kSegs = 96;
                ImDrawList* fdl = ImGui::GetForegroundDrawList();
                fdl->PushClipRect(ImVec2(0.0f, 0.0f), winSize, false);
                fdl->PushTexture(ImTextureRef(reinterpret_cast<ImTextureID>(ui.themeRevealTex.desc)));
                fdl->PrimReserve(kSegs * 6, (kSegs + 1) * 2);
                const ImDrawIdx baseIdx = static_cast<ImDrawIdx>(fdl->_VtxCurrentIdx);
                constexpr float kTwoPi = 6.28318530718f;
                for (int i = 0; i <= kSegs; ++i) {
                    const float ang = kTwoPi * (static_cast<float>(i) / static_cast<float>(kSegs));
                    const float dx = std::cos(ang);
                    const float dy = std::sin(ang);
                    const ImVec2 pIn(origin.x + r * dx, origin.y + r * dy);
                    const ImVec2 pOut(origin.x + outerR * dx, origin.y + outerR * dy);
                    const ImVec2 uvIn(pIn.x / winSize.x, pIn.y / winSize.y);
                    const ImVec2 uvOut(pOut.x / winSize.x, pOut.y / winSize.y);
                    fdl->PrimWriteVtx(pIn, uvIn, IM_COL32_WHITE);
                    fdl->PrimWriteVtx(pOut, uvOut, IM_COL32_WHITE);
                }
                for (int i = 0; i < kSegs; ++i) {
                    const ImDrawIdx a = static_cast<ImDrawIdx>(baseIdx + i * 2);
                    const ImDrawIdx b = static_cast<ImDrawIdx>(a + 1);
                    const ImDrawIdx c = static_cast<ImDrawIdx>(a + 2);
                    const ImDrawIdx d = static_cast<ImDrawIdx>(a + 3);
                    fdl->PrimWriteIdx(a); fdl->PrimWriteIdx(b); fdl->PrimWriteIdx(d);
                    fdl->PrimWriteIdx(a); fdl->PrimWriteIdx(d); fdl->PrimWriteIdx(c);
                }
                fdl->PopTexture();
                const float edgeAlpha = (1.0f - static_cast<float>(progress)) * 0.35f;
                if (r > 1.0f && edgeAlpha > 0.01f) {
                    fdl->AddCircle(origin, r, upix::ui::withAlpha(gt.outlineStrong, edgeAlpha), kSegs,
                                   upix::ui::hairlinePx());
                }
                fdl->PopClipRect();
                redrawFrames = std::max(redrawFrames, 2);
            }
        }

        if (ui.showWindowControls && !ui.windowMaximized) {
            ImGui::GetForegroundDrawList()->AddRect(
                ImVec2(0.0f, 0.0f), winSize, gt.outlineStrong, 0.0f, 0, upix::ui::hairlinePx());
        }

        ImGui::End();
        ImGui::PopStyleVar(2);

        ImGui::Render();
        ImDrawData* drawData = ImGui::GetDrawData();
        const ImVec4 clearVec = ImGui::ColorConvertU32ToFloat4(gt.bg);
        if (ui.requestDarkMode >= 0) {
            const bool wantDark = (ui.requestDarkMode != 0);
            ui.requestDarkMode = -1;
            if (wantDark != snap.dark_mode) {
                if (!upix::ui::motion::reduceMotion() && !offscreen && shotPath.empty() &&
                    wd->Width > 0 && wd->Height > 0) {
                    VkClearValue snapClear{};
                    snapClear.color.float32[0] = clearVec.x;
                    snapClear.color.float32[1] = clearVec.y;
                    snapClear.color.float32[2] = clearVec.z;
                    snapClear.color.float32[3] = 1.0f;
                    if (upix::app::captureDrawDataToTexture(
                            drawData, static_cast<uint32_t>(wd->Width), static_cast<uint32_t>(wd->Height),
                            wd->SurfaceFormat.format, snapClear, ui.themeRevealTex)) {
                        ui.themeRevealActive = true;
                        ui.themeRevealStartSec = ImGui::GetTime();
                        ui.themeRevealFbW = wd->Width;
                        ui.themeRevealFbH = wd->Height;
                    }
                }
                app.setDarkMode(wantDark);
                upix::ui::geist::mode() = wantDark ? upix::ui::geist::Mode::Dark : upix::ui::geist::Mode::Light;
                redrawFrames = std::max(redrawFrames, 2);
            }
        }
        if (offscreen) {
            ctx.offscreen.clearValue.color.float32[0] = clearVec.x;
            ctx.offscreen.clearValue.color.float32[1] = clearVec.y;
            ctx.offscreen.clearValue.color.float32[2] = clearVec.z;
            ctx.offscreen.clearValue.color.float32[3] = 1.0f;
            upix::app::offscreenFrameRender(&ctx.offscreen, drawData);
        } else {
            wd->ClearValue.color.float32[0] = clearVec.x;
            wd->ClearValue.color.float32[1] = clearVec.y;
            wd->ClearValue.color.float32[2] = clearVec.z;
            wd->ClearValue.color.float32[3] = 1.0f;
            upix::app::frameRender(wd, drawData);
        }
        ++ctx.frameCounter;

        if (renderedCount == 2) {
            upix::app::releaseUiFontPages(ui);
        }

        ++renderedCount;
        if (!shotPath.empty() && renderedCount >= 3) {
            if (offscreen) {
                shotOk = upix::app::captureOffscreenToPng(&ctx.offscreen, shotPath);
            } else {
                shotOk = upix::app::captureSwapchainToPng(wd, shotPath);
                upix::app::framePresent(wd);
            }
            if (!shotOk) {
                std::fprintf(stderr, "[upix] Failed to save screenshot to '%s'\n", shotPath.c_str());
            }
            break;
        }

        if (!offscreen) {
            upix::app::framePresent(wd);
        }
        if (benchFrames > 0 && renderedCount >= benchWarmup) {
            double totalMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - benchT0).count();
            benchFrameMs.push_back(totalMs - benchPrevMs);
            benchPrevMs = totalMs;
            if (static_cast<int>(benchFrameMs.size()) >= benchFrames) {
                std::vector<double> kept;
                kept.reserve(benchFrameMs.size());
                size_t dropped = 0;
                for (double v : benchFrameMs) {
                    if (v < 0.0 || v > 1000.0) ++dropped;
                    else kept.push_back(v);
                }
                std::sort(kept.begin(), kept.end());
                double sum = 0.0;
                for (double v : kept) sum += v;
                const size_t n = std::max<size_t>(1, kept.size());
                auto pct = [&](double q) {
                    return kept.empty()
                               ? 0.0
                               : kept[std::min(static_cast<size_t>(q * static_cast<double>(n - 1)), n - 1)];
                };
                double cpuMs = 0.0;
#ifndef _WIN32
                struct rusage ru{};
                getrusage(RUSAGE_SELF, &ru);
                double cpuMs1 = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000.0 +
                                static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000.0;
                cpuMs = (cpuMs1 - benchCpuMs0) / static_cast<double>(n);
#endif
                std::fprintf(stdout,
                             "[bench] frames=%zu (dropped %zu) wall ms min/avg/p95/max = %.2f/%.2f/%.2f/%.2f | total %.1f s | cpu %.2f ms/frame | fps %.1f\n",
                             benchFrameMs.size(), dropped, kept.empty() ? 0.0 : kept.front(),
                             sum / static_cast<double>(n), pct(0.95), kept.empty() ? 0.0 : kept.back(),
                             totalMs / 1000.0, cpuMs, 1000.0 / std::max(0.001, sum / static_cast<double>(n)));
                std::fflush(stdout);
                done = true;
            }
        }
        if (redrawFrames > 0) --redrawFrames;
        if (upix::ui::motion::hasActiveMotion()) {
            redrawFrames = std::max(redrawFrames, 2);
        }
    }

    dlgAlive->store(false, std::memory_order_release);
    app.setWakeupCallback({});
    upix::app::shutdownAsyncTextureWorker();
    gpuDeepIdleReaper.reset();
    vkDeviceWaitIdle(ctx.device);
    upix::app::destroyVulkanTextureImmediate(ui.beforeTex);
    for (auto& ft : ui.beforeAnimFrames) {
        upix::app::destroyVulkanTextureImmediate(ft);
    }
    ui.beforeAnimFrames.clear();
    upix::app::destroyVulkanTextureImmediate(ui.afterTex);
    for (auto& ft : ui.afterAnimFrames) {
        upix::app::destroyVulkanTextureImmediate(ft);
    }
    ui.afterAnimFrames.clear();
    upix::app::destroyVulkanTextureImmediate(ui.checkerTex);
    upix::app::destroyVulkanTextureImmediate(ui.themeRevealTex);
    for (auto& [_, t] : ui.thumbCache) {
        upix::app::destroyVulkanTextureImmediate(t);
    }
    ui.thumbCache.clear();
    upix::app::flushDestroyQueue(true);

    ImGui_ImplVulkan_Shutdown();
    if (!offscreen) {
        ImGui_ImplSDL3_Shutdown();
    }
    ImGui::DestroyContext();

    if (offscreen) {
        upix::app::destroyOffscreenTarget(&ctx.offscreen);
    } else {
        upix::app::cleanupVulkanWindow();
    }
    upix::app::cleanupVulkan();
    if (!offscreen) {
        SDL_DestroyWindow(window);
        SDL_Quit();
    }

    upix::app::unmapUiFonts(ui);
    return shotOk ? 0 : 1;
}
