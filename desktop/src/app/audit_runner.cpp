#include "app/internal.hpp"
#include "i18n.hpp"
#include "ui/controls.hpp"
#include "ui/geist.hpp"
#include "ui/motion.hpp"

#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace upix::app {

bool runAuditMotion(ImGui_ImplVulkanH_Window* wd, OffscreenTarget* ot, SDL_Window* window,
                    upix::gui::AppState& app, upix::views::UiViewState& ui,
                    std::optional<bool> themeOverride, float offscreenScale) {
    using namespace upix::ui;
    using upix::views::kTopbarH;
    using upix::views::renderTopBar;

    auto& ctx = vk();
    const char* states[] = {"empty", "default", "running", "done", "error", "models", "host", "pairing", "settings"};
    bool ok = true;

    auto beginAuditFrame = [&]() {
        if (ot) {
            ImGuiIO& io = ImGui::GetIO();
            io.DisplaySize = ImVec2(static_cast<float>(ot->width), static_cast<float>(ot->height));
            io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
            io.DeltaTime = 1.0f / 60.0f;
            currentDpiScale() = offscreenScale;
            syncImGuiStyleScale(offscreenScale);
            ImGui_ImplVulkan_NewFrame();
        } else {
            SDL_PumpEvents();
            ImGui_ImplVulkan_NewFrame();
            beginSdlPhysicalFrame(window);
        }
    };

    ImFont* medFont = ui.fontSansMedium ? ui.fontSansMedium : ui.fontSans;
    const char* kTabLabels[4] = {
        upix::i18n::tr(upix::i18n::Key::TabWorkbench),
        upix::i18n::tr(upix::i18n::Key::TabModels),
        upix::i18n::tr(upix::i18n::Key::TabHost),
        upix::i18n::tr(upix::i18n::Key::TabSettings),
    };
    float tabXs[4] = {};
    float tabWs[4] = {};
    bool tabsMeasured = false;
    auto ensureTabsMeasured = [&]() {
        if (tabsMeasured) return;
        tabsMeasured = true;
        const float kWordPx = std::max(dp(18.0f), dp(geist::type::BODY));
        const float wordW = std::ceil(calcText(medFont, kWordPx, "Upix").x);
        const float brandW = dp(18.0f) + dp(geist::space::SM) + wordW;
        const float sepX = snapPx(snapPx(dp(geist::space::XL)) + brandW + dp(geist::space::XL));
        const float tabsX = snapPx(sepX + hairlinePx() + dp(geist::space::XL));
        float curX = tabsX;
        for (int i = 0; i < 4; ++i) {
            tabWs[i] = std::ceil(calcText(medFont, dp(geist::type::BODY), kTabLabels[i]).x) + dp(8.0f);
            tabXs[i] = curX;
            curX += tabWs[i] + dp(geist::space::XL);
        }
    };

    for (const char* st : states) {
        motion::resetMotionState();
        app.applyFixture(st);
        if (themeOverride.has_value()) {
            app.setDarkMode(*themeOverride, false);
        }
        if (std::strcmp(st, "models") == 0) ui.activeTab = 1;
        else if (std::strcmp(st, "host") == 0 || std::strcmp(st, "pairing") == 0) ui.activeTab = 2;
        else if (std::strcmp(st, "settings") == 0) ui.activeTab = 3;
        else ui.activeTab = 0;

        float barX0 = 0.0f;
        for (int f = 0; f < 5; ++f) {
            beginAuditFrame();
            ImGui::NewFrame();
            ensureTabsMeasured();
            ImVec2 winSize = ImGui::GetIO().DisplaySize;
            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(winSize);
            ImGui::Begin("##audit_root", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const auto snap = app.snapshotPtr();
            geist::mode() = snap->dark_mode ? geist::Mode::Dark : geist::Mode::Light;
            renderTopBar(dl, winSize, ui, *snap);
            if (ui.requestDarkMode >= 0) {
                const bool wantDark = (ui.requestDarkMode != 0);
                app.setDarkMode(wantDark, false);
                geist::mode() = wantDark ? geist::Mode::Dark : geist::Mode::Light;
                ui.requestDarkMode = -1;
            }
            const int tabIdx = std::clamp(ui.activeTab, 0, 3);
            const float targetX = tabXs[tabIdx];
            const float curBarX = ctl::selectionSpring(ImGui::GetID("audit-nav-check"), targetX);
            if (f == 0) barX0 = curBarX;
            else if (std::fabs(curBarX - barX0) > 0.05f) {
                std::fprintf(stderr, "[audit-motion] FAIL state=%s frame=%d tab underline drifted %.2f -> %.2f\n",
                             st, f, barX0, curBarX);
                ok = false;
            }
            ImGui::End();
            ImGui::Render();
            if (ot) {
                offscreenFrameRender(ot, ImGui::GetDrawData());
            } else {
                frameRender(wd, ImGui::GetDrawData());
                framePresent(wd);
            }
            ++ctx.frameCounter;
        }
    }

    // Verify topbar tab-strip clicks across 工作台 / 模型 / 设置 inside the 52px header
    {
        motion::resetMotionState();
        app.applyFixture("empty");
        ui.activeTab = 0;
        const int clickTargets[3] = {1, 3, 0};
        for (int targetTab : clickTargets) {
            const float clickX = tabXs[targetTab] + tabWs[targetTab] * 0.5f;
            const float clickY = dp(kTopbarH) * 0.5f;
            for (int step = 0; step < 3; ++step) {
                beginAuditFrame();
                ImGuiIO& io = ImGui::GetIO();
                io.AddMousePosEvent(clickX, clickY);
                if (step == 0) io.AddMouseButtonEvent(0, true);
                else if (step == 1) io.AddMouseButtonEvent(0, false);

                ImGui::NewFrame();
                ImVec2 winSize = ImGui::GetIO().DisplaySize;
                ImGui::SetNextWindowPos(ImVec2(0, 0));
                ImGui::SetNextWindowSize(winSize);
                ImGui::Begin("##audit_root", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const auto snap = app.snapshotPtr();
                geist::mode() = snap->dark_mode ? geist::Mode::Dark : geist::Mode::Light;
                renderTopBar(dl, winSize, ui, *snap);
                ImGui::End();
                ImGui::Render();
                if (ot) {
                    offscreenFrameRender(ot, ImGui::GetDrawData());
                } else {
                    frameRender(wd, ImGui::GetDrawData());
                    framePresent(wd);
                }
                ++ctx.frameCounter;
            }
            if (ui.activeTab != targetTab) {
                std::fprintf(stderr, "[audit-motion] FAIL topbar click targetTab=%d got activeTab=%d\n",
                             targetTab, ui.activeTab);
                ok = false;
            }
        }
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        motion::resetMotionState();
    }

    // Check reduceMotion instantaneous convergence using deterministic headless ID
    motion::reduceMotion() = true;
    const float r = ctl::selectionSpring(0xA0D17001u, 240.0f);
    if (std::fabs(r - 240.0f) > 0.001f) ok = false;
    motion::reduceMotion() = false;
    std::fprintf(stdout, "[audit-motion] %s (checked %zu fixture states)\n", ok ? "PASS" : "FAIL", std::size(states));
    std::fflush(stdout);
    return ok;
}

} // namespace upix::app
