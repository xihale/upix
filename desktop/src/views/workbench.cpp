// views/workbench.cpp — Main Workbench shell & interactive compare stage viewport.
#include "views/workbench/internal.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace upix::views {
namespace {

void renderStageCanvas(ImDrawList* dl, const upix::ui::flex::Rect& stageWellR,
                       UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                       const upix::gui::InputItem* activeItem,
                       bool isRunning, bool isCompare, bool isError, bool activeSkipped, bool modal,
                       bool& stagePixelated) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const ImGuiIO& io = ImGui::GetIO();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;

    const ImVec2 viewMin = snapPt(stageWellR.p0());
    const ImVec2 viewMax = snapPt(stageWellR.p1());
    const float viewW = std::max(1.0f, viewMax.x - viewMin.x);
    const float viewH = std::max(1.0f, viewMax.y - viewMin.y);

    float refW = viewW;
    float refH = viewH;
    const VulkanTexture& activeBefore = ui.activeBeforeTex();
    const VulkanTexture& activeAfter = ui.activeAfterTex();
    if (isCompare && snap.job.out_w > 0 && snap.job.out_h > 0) {
        refW = static_cast<float>(snap.job.out_w);
        refH = static_cast<float>(snap.job.out_h);
    } else if (isCompare && activeAfter.valid() && activeAfter.width > 0 && activeAfter.height > 0) {
        refW = static_cast<float>(activeAfter.width);
        refH = static_cast<float>(activeAfter.height);
    } else if (activeBefore.valid() && activeBefore.width > 0 && activeBefore.height > 0) {
        refW = static_cast<float>(activeBefore.width);
        refH = static_cast<float>(activeBefore.height);
    } else if (activeItem && activeItem->width > 0 && activeItem->height > 0) {
        refW = static_cast<float>(activeItem->width);
        refH = static_cast<float>(activeItem->height);
    }
    const float kFitPad = dp(24.0f);
    const float fitW = std::max(1.0f, viewW - kFitPad * 2.0f);
    const float fitH = std::max(1.0f, viewH - kFitPad * 2.0f);
    const float fitScale = std::min(fitW / std::max(1.0f, refW), fitH / std::max(1.0f, refH));

    // Stage keyboard shortcuts (zoom presets, mode cycle, hold-to-compare, Split curtain controls)
    const bool keysAllowed = (ui.activeTab == 0 && !modal && !io.WantTextInput && !ImGui::IsAnyItemActive() &&
                              !io.KeyCtrl && !io.KeyAlt && !io.KeySuper);
    if (isCompare && !isRunning && !isError && keysAllowed) {
        ui.holdCompareKey = ImGui::IsKeyDown(ImGuiKey_B) || ImGui::IsKeyDown(ImGuiKey_Backslash);
    } else {
        ui.holdCompareKey = false;
    }
    if (!isCompare || isRunning || isError || modal) {
        ui.holdCompareBtn = false;
    }
    ui.holdCompareActive = isCompare && !isRunning && !isError && (ui.holdCompareKey || ui.holdCompareBtn);

    if (keysAllowed) {
        if (ImGui::IsKeyPressed(ImGuiKey_0) || ImGui::IsKeyPressed(ImGuiKey_Keypad0)) {
            ui.fitMode = true;
            ui.zoom = 1.0f;
            ui.pan = ImVec2(0.0f, 0.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_1) || ImGui::IsKeyPressed(ImGuiKey_Keypad1)) {
            ui.fitMode = false;
            ui.zoom = std::clamp(1.0f / std::max(0.01f, fitScale), 0.1f, 32.0f);
            ui.pan = ImVec2(0.0f, 0.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_2) || ImGui::IsKeyPressed(ImGuiKey_Keypad2)) {
            ui.fitMode = false;
            ui.zoom = std::clamp(2.0f / std::max(0.01f, fitScale), 0.1f, 32.0f);
            ui.pan = ImVec2(0.0f, 0.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_4) || ImGui::IsKeyPressed(ImGuiKey_Keypad4)) {
            ui.fitMode = false;
            ui.zoom = std::clamp(4.0f / std::max(0.01f, fitScale), 0.1f, 32.0f);
            ui.pan = ImVec2(0.0f, 0.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd)) {
            const float curZ = ui.fitMode ? 1.0f : ui.zoom;
            ui.fitMode = false;
            ui.zoom = std::clamp(curZ * 1.25f, 0.1f, 32.0f);
        } else if (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract)) {
            const float curZ = ui.fitMode ? 1.0f : ui.zoom;
            ui.fitMode = false;
            ui.zoom = std::clamp(curZ / 1.25f, 0.1f, 32.0f);
        }
        if (isCompare && !isRunning && !isError) {
            if (ImGui::IsKeyPressed(ImGuiKey_M)) {
                ui.compareMode = static_cast<CompareMode>((static_cast<int>(ui.compareMode) + 1) % 3);
            }
            if (ui.compareMode == CompareMode::Split && !ui.holdCompareActive) {
                const float step = io.KeyShift ? 0.10f : 0.02f;
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
                    ui.splitRatio = std::clamp(ui.splitRatio - step, 0.0f, 1.0f);
                } else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
                    ui.splitRatio = std::clamp(ui.splitRatio + step, 0.0f, 1.0f);
                } else if (ImGui::IsKeyPressed(ImGuiKey_Home)) {
                    ui.splitRatio = 0.0f;
                } else if (ImGui::IsKeyPressed(ImGuiKey_End)) {
                    ui.splitRatio = 1.0f;
                }
            }
        }
    }

    const bool isSideBySide = isCompare && !ui.holdCompareActive && ui.compareMode == CompareMode::SideBySide;
    const bool isLens = isCompare && !ui.holdCompareActive && ui.compareMode == CompareMode::Lens;
    const bool isSplit = isCompare && !ui.holdCompareActive && ui.compareMode == CompareMode::Split;

    const float paneW = isSideBySide ? std::max(1.0f, (viewW - hairlinePx()) * 0.5f) : viewW;
    const float paneFitW = std::max(1.0f, paneW - kFitPad * 2.0f);
    const float activeFitScale = isSideBySide
        ? std::min(paneFitW / std::max(1.0f, refW), fitH / std::max(1.0f, refH))
        : fitScale;

    const bool mouseInView = ctl::mouseIn(viewMin, viewMax);
    if (!modal && mouseInView && std::fabs(io.MouseWheel) > 0.001f) {
        const float oldZoom = ui.fitMode ? (activeFitScale / std::max(1.0e-5f, fitScale)) : ui.zoom;
        const float oldEff = fitScale * oldZoom;
        const float nextZoom = std::clamp(oldZoom * std::pow(1.15f, io.MouseWheel), 0.1f, 32.0f);
        const float nextEff = fitScale * nextZoom;
        float centerX = viewMin.x + viewW * 0.5f;
        if (isSideBySide) {
            const float midX = viewMin.x + paneW;
            centerX = (io.MousePos.x < midX)
                ? (viewMin.x + paneW * 0.5f)
                : (midX + hairlinePx() + paneW * 0.5f);
        }
        const ImVec2 viewCenter(centerX, viewMin.y + viewH * 0.5f);
        const ImVec2 rel(io.MousePos.x - (viewCenter.x + ui.pan.x),
                         io.MousePos.y - (viewCenter.y + ui.pan.y));
        const float ratio = nextEff / std::max(1.0e-5f, oldEff);
        ui.pan.x += rel.x * (1.0f - ratio);
        ui.pan.y += rel.y * (1.0f - ratio);
        ui.fitMode = false;
        ui.zoom = nextZoom;
    }

    const float animBarReserve = (ui.animTotalFrames > 1 && !isRunning && !isError) ? dp(42.0f) : 0.0f;
    const float zoomCapTopY =
        snapPx(stageWellR.bottom() - dp(detail::kZoomCapsuleMargin) - dp(detail::kZoomCapsuleH) - animBarReserve);
    const bool aboveCapsule = io.MousePos.y < (zoomCapTopY - dp(4.0f));
    const bool spacePan = ImGui::IsKeyDown(ImGuiKey_Space) && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    const bool midPan = ImGui::IsMouseDragging(ImGuiMouseButton_Middle);
    const bool freeLeftPan = !isSplit && !ui.fitMode && aboveCapsule && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    if (!modal && mouseInView && (spacePan || midPan || freeLeftPan)) {
        if (ui.fitMode) {
            ui.fitMode = false;
            ui.zoom = std::clamp(activeFitScale / std::max(1.0e-5f, fitScale), 0.1f, 32.0f);
        }
        ui.pan.x += io.MouseDelta.x;
        ui.pan.y += io.MouseDelta.y;
        ctl::requestCursor(ImGuiMouseCursor_ResizeAll);
    }

    const float effScale = ui.fitMode
        ? activeFitScale
        : (fitScale * std::clamp(ui.zoom, 0.1f, 32.0f));
    const float imgW = std::max(1.0f, refW * effScale);
    const float imgH = std::max(1.0f, refH * effScale);
    const float panEdgeMargin = dp(48.0f);
    const float maxPanX = std::max(0.0f, (imgW + paneW) * 0.5f - panEdgeMargin);
    const float maxPanY = std::max(0.0f, (imgH + viewH) * 0.5f - panEdgeMargin);
    ui.pan.x = std::clamp(ui.pan.x, -maxPanX, maxPanX);
    ui.pan.y = std::clamp(ui.pan.y, -maxPanY, maxPanY);

    const ImVec2 imgCenter(viewMin.x + viewW * 0.5f + ui.pan.x, viewMin.y + viewH * 0.5f + ui.pan.y);
    const ImVec2 img0 = snapPt(imgCenter.x - imgW * 0.5f, imgCenter.y - imgH * 0.5f);
    const ImVec2 img1 = snapPt(imgCenter.x + imgW * 0.5f, imgCenter.y + imgH * 0.5f);

    const float cTop = std::max(viewMin.y, img0.y);
    const float cBot = std::min(viewMax.y, img1.y);
    const float cLeft = std::max(viewMin.x, img0.x);
    const float cRight = std::min(viewMax.x, img1.x);
    const float splitSpanW = (cRight > cLeft) ? (cRight - cLeft) : viewW;
    const float splitBaseX = (cRight > cLeft) ? cLeft : viewMin.x;
    float splitX = snapPx(splitBaseX + splitSpanW * std::clamp(ui.splitRatio, 0.0f, 1.0f));

    bool splitDragHov = false;
    bool splitDragging = false;
    if (isSplit && !isRunning && !isError && !modal) {
        const float capGap = dp(4.0f);
        if (ui.fitMode && !ImGui::IsKeyDown(ImGuiKey_Space)) {
            const float stageDragH = std::max(1.0f, zoomCapTopY - capGap - viewMin.y);
            ImGui::SetCursorScreenPos(viewMin);
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##stage_split_anywhere", ImVec2(viewW, stageDragH));
            if (ImGui::IsItemActive()) {
                splitDragging = true;
                ui.splitRatio = std::clamp((io.MousePos.x - splitBaseX) / splitSpanW, 0.0f, 1.0f);
                splitX = snapPx(splitBaseX + splitSpanW * ui.splitRatio);
            }
        }
        if (cBot > cTop) {
            const float dragTop = cTop;
            const float dragBot = std::max(dragTop + 1.0f, std::min(cBot, zoomCapTopY - capGap));
            const float dragHalfW = dp(16.0f);
            ImGui::SetCursorScreenPos(ImVec2(splitX - dragHalfW, dragTop));
            ImGui::InvisibleButton("##split_drag", ImVec2(dragHalfW * 2.0f, std::max(1.0f, dragBot - dragTop)));
            splitDragHov = ImGui::IsItemHovered();
            if (ImGui::IsItemActive()) {
                splitDragging = true;
                ui.splitRatio = std::clamp((io.MousePos.x - splitBaseX) / splitSpanW, 0.0f, 1.0f);
                splitX = snapPx(splitBaseX + splitSpanW * ui.splitRatio);
            }
        }
        if (splitDragHov || splitDragging) {
            ctl::requestCursor(ImGuiMouseCursor_ResizeEW);
        }
    }

    dl->PushClipRect(viewMin, viewMax, true);

    const float checkerCell = dp(10.0f);
    const float rMd = dp(geist::radius::MD);
    const float rSm = dp(geist::radius::SM);

    int cmpInW = 0;
    int cmpInH = 0;
    int cmpOutW = 0;
    int cmpOutH = 0;
    char cmpScaleLbl[24] = {};
    if (isCompare) {
        cmpInW = (activeItem && activeItem->width > 0) ? activeItem->width : snap.job.in_w;
        cmpInH = (activeItem && activeItem->height > 0) ? activeItem->height : snap.job.in_h;
        if ((cmpInW <= 0 || cmpInH <= 0) && ui.beforeTex.valid()) {
            cmpInW = ui.beforeTex.width;
            cmpInH = ui.beforeTex.height;
        }
        cmpOutW = snap.job.out_w;
        cmpOutH = snap.job.out_h;
        if ((cmpOutW <= 0 || cmpOutH <= 0) && ui.afterTex.valid()) {
            cmpOutW = ui.afterTex.width;
            cmpOutH = ui.afterTex.height;
        }
        const double effScaleBadge = detail::effectiveScaleFor(snap, cmpInW, cmpInH, cmpOutW, cmpOutH);
        detail::formatScaleBadge(cmpScaleLbl, effScaleBadge);
    }

    if (isCompare && ui.holdCompareActive) {
        drawCheckerboard(dl, img0, img1, checkerCell, &ui);
        drawStageArtwork(dl, img0, img1, false, ui, stagePixelated);
    } else if (isSplit) {
        dl->PushClipRect(viewMin, ImVec2(splitX, viewMax.y), true);
        drawCheckerboard(dl, img0, img1, checkerCell, &ui);
        drawStageArtwork(dl, img0, img1, false, ui, stagePixelated);
        dl->PopClipRect();

        dl->PushClipRect(ImVec2(splitX, viewMin.y), viewMax, true);
        drawCheckerboard(dl, img0, img1, checkerCell, &ui);
        drawStageArtwork(dl, img0, img1, true, ui, stagePixelated);
        dl->PopClipRect();

        // Vertical curtain line + halo clamped to visible image bounds [cTop, cBot]
        if (cBot > cTop) {
            const float curtainHovT = motion::hoverFactor(
                ImGui::GetID("##curtain_hov"),
                !spacePan && !midPan && (splitDragging || splitDragHov));

            const float lineT = hairlinePx();
            const ImU32 haloCol = withAlpha(t.bg, t.curtainHaloAlpha * (0.6f + 0.3f * curtainHovT));
            dl->AddRectFilled(ImVec2(splitX - lineT, cTop), ImVec2(splitX, cBot), haloCol);
            dl->AddRectFilled(ImVec2(splitX + lineT, cTop), ImVec2(splitX + lineT * 2.0f, cBot), haloCol);
            dl->AddRectFilled(ImVec2(splitX, cTop), ImVec2(splitX + lineT, cBot), t.ink);

            // Floating pill handle with centered 2dp t.accent bar inside
            float handleY = std::min((cTop + cBot) * 0.5f, zoomCapTopY - dp(26.0f));
            const float edgeClamp = dp(20.0f);
            if (cBot - cTop >= dp(40.0f)) {
                handleY = std::clamp(handleY, cTop + edgeClamp, cBot - edgeClamp);
            } else {
                handleY = (cTop + cBot) * 0.5f;
            }
            const ImVec2 hC = snapPt(splitX, handleY);
            const float halfW = snapPx(dp(9.0f) + dp(1.0f) * curtainHovT);
            const float halfH = snapPx(dp(18.0f) + dp(1.0f) * curtainHovT);
            const float barH = snapPx(dp(16.0f) + dp(2.0f) * curtainHovT);
            const flex::Rect handleBounds{hC.x - halfW, hC.y - halfH, halfW * 2.0f, halfH * 2.0f};

            static flex::Context curtainCtx;
            flex::Layout hfx(curtainCtx);
            auto hBox = hfx.row({
                .justify = flex::Justify::Center,
                .align = flex::Align::Center,
            });
            const flex::Slot barSlot = hBox.slot(flex::Fixed(dp(2.0f)), flex::Fixed(barH));
            hfx.solve(handleBounds);
            const flex::Rect hR = hBox.rect();
            const flex::Rect barR = hfx.rect(barSlot);

            const bool dark = (geist::mode() == geist::Mode::Dark);
            const ImU32 handleRestBg = dark ? hex(0x18181B) : t.surface;
            const ImU32 handleHovBg = dark ? t.highest : t.container;
            const ImU32 handleBg = motion::mix(handleRestBg, handleHovBg, curtainHovT);
            const ImU32 handleBorder = motion::mix(t.outlineStrong, t.ink, curtainHovT * 0.65f);
            const ImU32 barCol = motion::mix(t.accent, t.accentHover, curtainHovT);

            if (curtainHovT > 0.01f) {
                const float ringOut = dp(2.0f);
                dl->AddRect(ImVec2(hR.x - ringOut, hR.y - ringOut),
                            ImVec2(hR.right() + ringOut, hR.bottom() + ringOut),
                            withAlpha(t.accent, 0.24f * curtainHovT),
                            rMd + ringOut, 0, hairlinePx());
            }
            ctl::finish(dl, hR.p0(), hR.p1(), ctl::Finish::Whisper, rMd);
            dl->AddRectFilled(hR.p0(), hR.p1(), handleBg, rMd);
            dl->AddRect(hR.p0(), hR.p1(), handleBorder, rMd, 0, hairlinePx());
            dl->AddRectFilled(barR.p0(), barR.p1(), barCol, dp(1.0f));
        }
    } else if (isSideBySide) {
        const float divW = hairlinePx();
        const float midX = snapPx(viewMin.x + paneW);
        const ImVec2 leftMin = viewMin;
        const ImVec2 leftMax(midX, viewMax.y);
        const ImVec2 rightMin(midX + divW, viewMin.y);
        const ImVec2 rightMax = viewMax;

        const ImVec2 lCenter(leftMin.x + (leftMax.x - leftMin.x) * 0.5f + ui.pan.x,
                             viewMin.y + viewH * 0.5f + ui.pan.y);
        const ImVec2 lImg0 = snapPt(lCenter.x - imgW * 0.5f, lCenter.y - imgH * 0.5f);
        const ImVec2 lImg1 = snapPt(lCenter.x + imgW * 0.5f, lCenter.y + imgH * 0.5f);

        const ImVec2 rCenter(rightMin.x + (rightMax.x - rightMin.x) * 0.5f + ui.pan.x,
                             viewMin.y + viewH * 0.5f + ui.pan.y);
        const ImVec2 rImg0 = snapPt(rCenter.x - imgW * 0.5f, rCenter.y - imgH * 0.5f);
        const ImVec2 rImg1 = snapPt(rCenter.x + imgW * 0.5f, rCenter.y + imgH * 0.5f);

        dl->PushClipRect(leftMin, leftMax, true);
        drawCheckerboard(dl, lImg0, lImg1, checkerCell, &ui);
        drawStageArtwork(dl, lImg0, lImg1, false, ui, stagePixelated);
        dl->PopClipRect();

        dl->PushClipRect(rightMin, rightMax, true);
        drawCheckerboard(dl, rImg0, rImg1, checkerCell, &ui);
        drawStageArtwork(dl, rImg0, rImg1, true, ui, stagePixelated);
        dl->PopClipRect();

        ctl::vHairline(dl, midX, viewMin.y, viewMax.y, t.outlineStrong);
    } else if (isLens) {
        drawCheckerboard(dl, img0, img1, checkerCell, &ui);
        drawStageArtwork(dl, img0, img1, true, ui, stagePixelated);

        if (!modal && mouseInView && aboveCapsule && !spacePan && !midPan) {
            ui.lensPos = ImVec2(
                std::clamp((io.MousePos.x - viewMin.x) / viewW, 0.0f, 1.0f),
                std::clamp((io.MousePos.y - viewMin.y) / viewH, 0.0f, 1.0f));
            ui.lensHasPos = true;
        }
        const ImVec2 ptr = ui.lensHasPos
            ? ImVec2(viewMin.x + ui.lensPos.x * viewW, viewMin.y + ui.lensPos.y * viewH)
            : imgCenter;

        const float pad = dp(8.0f);
        const float loupeW = std::min(dp(208.0f), std::max(dp(120.0f), viewW - pad * 2.0f));
        const float loupeH = std::min(dp(188.0f), std::max(dp(108.0f), (zoomCapTopY - viewMin.y) - pad * 2.0f));
        const float loupeMaxY = std::max(viewMin.y + pad, zoomCapTopY - pad - loupeH);
        const float lx0 = snapPx(std::clamp(ptr.x - loupeW * 0.5f, viewMin.x + pad, std::max(viewMin.x + pad, viewMax.x - pad - loupeW)));
        const float ly0 = snapPx(std::clamp(ptr.y - loupeH * 0.5f, viewMin.y + pad, loupeMaxY));
        const ImVec2 l0(lx0, ly0);
        const ImVec2 l1(snapPx(lx0 + loupeW), snapPx(ly0 + loupeH));
        const float lMidX = snapPx((l0.x + l1.x) * 0.5f);
        const float halfW = std::max(1.0f, lMidX - l0.x);
        const float loupeR = dp(14.0f);

        // Coordinate-aligned UV crop around pointer (exact across display scales)
        const float u = (ptr.x - img0.x) / std::max(1.0f, imgW);
        const float v = (ptr.y - img0.y) / std::max(1.0f, imgH);
        const float loupeMag = 2.0f;
        const float du = (halfW * 0.5f) / std::max(1.0f, imgW * loupeMag);
        const float dv = (loupeH * 0.5f) / std::max(1.0f, imgH * loupeMag);
        const float uvX0 = u - du;
        const float uvX1 = u + du;
        const float uvY0 = v - dv;
        const float uvY1 = v + dv;

        auto drawLoupeHalf = [&](ImVec2 h0, ImVec2 h1, bool highRes) {
            dl->PushClipRect(h0, h1, true);
            drawCheckerboard(dl, h0, h1, checkerCell * 0.75f, &ui);
            const VulkanTexture& afterTexRef = ui.activeAfterTex();
            const VulkanTexture& beforeTexRef = ui.activeBeforeTex();
            const VulkanTexture& tex = (highRes && afterTexRef.valid()) ? afterTexRef : beforeTexRef;
            if (tex.valid()) {
                const float cU0 = std::clamp(uvX0, 0.0f, 1.0f);
                const float cU1 = std::clamp(uvX1, 0.0f, 1.0f);
                const float cV0 = std::clamp(uvY0, 0.0f, 1.0f);
                const float cV1 = std::clamp(uvY1, 0.0f, 1.0f);
                if (cU1 > cU0 && cV1 > cV0) {
                    const float invDU = 1.0f / std::max(1.0e-6f, uvX1 - uvX0);
                    const float invDV = 1.0f / std::max(1.0e-6f, uvY1 - uvY0);
                    const float hw = h1.x - h0.x;
                    const float hh = h1.y - h0.y;
                    const ImVec2 d0(h0.x + (cU0 - uvX0) * invDU * hw, h0.y + (cV0 - uvY0) * invDV * hh);
                    const ImVec2 d1(h0.x + (cU1 - uvX0) * invDU * hw, h0.y + (cV1 - uvY0) * invDV * hh);
                    dl->AddImage((ImTextureID)(intptr_t)tex.descriptor(stagePixelated),
                                 d0, d1, ImVec2(cU0, cV0), ImVec2(cU1, cV1), IM_COL32_WHITE);
                }
            }
            dl->PopClipRect();
        };

        ctl::finish(dl, l0, l1, ctl::Finish::Menu, loupeR);
        drawLoupeHalf(l0, ImVec2(lMidX, l1.y), false);
        drawLoupeHalf(ImVec2(lMidX, l0.y), l1, true);

        // Center divider + crisp outer border
        dl->AddLine(ImVec2(lMidX, l0.y), ImVec2(lMidX, l1.y), t.surface, dp(1.5f));
        dl->AddRect(l0, l1, t.surface, loupeR, 0, dp(2.0f));
        dl->AddRect(ImVec2(l0.x - hairlinePx(), l0.y - hairlinePx()),
                    ImVec2(l1.x + hairlinePx(), l1.y + hairlinePx()),
                    withAlpha(t.ink, 0.65f), loupeR + hairlinePx(), 0, hairlinePx());

        // Bottom corner badges inside loupe ("Original" / effective scale)
        const float monoFs = dp(geist::type::MONO);
        const char* origLbl = upix::i18n::tr(upix::i18n::Key::WbCompareOrig);
        const char* scaleLbl = cmpScaleLbl;
        const ImVec2 origSz = calcText(monoFont, monoFs, origLbl);
        const ImVec2 scaleSz = calcText(monoFont, monoFs, scaleLbl);
        const float bPadX = dp(5.0f);
        const float bPadY = dp(2.0f);
        const float bInset = dp(6.0f);

        const ImVec2 ob0 = snapPt(l0.x + bInset, l1.y - bInset - origSz.y - bPadY * 2.0f);
        const ImVec2 ob1 = snapPt(ob0.x + origSz.x + bPadX * 2.0f, l1.y - bInset);
        dl->AddRectFilled(ob0, ob1, withAlpha(t.ink, 0.78f), rSm);
        drawTextCentered(dl, monoFont, monoFs, ob0, ob1, t.bg, origLbl);

        const ImVec2 sb1 = snapPt(l1.x - bInset, l1.y - bInset);
        const ImVec2 sb0 = snapPt(sb1.x - scaleSz.x - bPadX * 2.0f, sb1.y - scaleSz.y - bPadY * 2.0f);
        dl->AddRectFilled(sb0, sb1, withAlpha(t.surface, 0.92f), rSm);
        dl->AddRect(sb0, sb1, t.outline, rSm, 0, hairlinePx());
        drawTextCentered(dl, monoFont, monoFs, sb0, sb1, t.ink, scaleLbl);
    } else {
        drawCheckerboard(dl, img0, img1, checkerCell, &ui);
        drawStageArtwork(dl, img0, img1, false, ui, stagePixelated);
        if (isRunning) {
            dl->AddRectFilled(viewMin, viewMax, withAlpha(t.bg, t.veilAlpha));
        }
    }

    if (isRunning) {
        detail::renderRunningTelemetryPill(dl, stageWellR, ui, snap);
    } else if (isError) {
        detail::renderErrorVeilCard(dl, stageWellR, ui, app, snap, activeItem);
    } else {
        if (isCompare) {
            char beforeTag[48] = {};
            if (cmpInW > 0 && cmpInH > 0) {
                detail::formatKeyInto(beforeTag, upix::i18n::Key::WbCompareOrigDims, cmpInW, cmpInH);
            } else {
                detail::formatInto(beforeTag, "{}", upix::i18n::tr(upix::i18n::Key::WbCompareOrig));
            }

            char afterTag[48] = {};
            if (cmpOutW > 0 && cmpOutH > 0) {
                detail::formatInto(afterTag, "{} {}×{}", cmpScaleLbl, cmpOutW, cmpOutH);
            } else {
                detail::formatInto(afterTag, "{}", cmpScaleLbl);
            }

            const float monoFs = dp(geist::type::MONO);
            const ImVec2 bSz = calcText(monoFont, monoFs, beforeTag);
            const ImVec2 aSz = calcText(monoFont, monoFs, afterTag);
            const float kTagPadX = dp(8.0f);
            const float kTagPadY = dp(3.0f);
            const float bW = std::ceil(bSz.x) + kTagPadX * 2.0f;
            const float bH = std::ceil(bSz.y) + kTagPadY * 2.0f;
            const float aW = std::ceil(aSz.x) + kTagPadX * 2.0f;
            const float aH = std::ceil(aSz.y) + kTagPadY * 2.0f;

            static flex::Context tagCtx;
            flex::Layout tagFx(tagCtx);
            const float tagPad = dp(12.0f);
            auto tagRow = tagFx.row({
                .padding = flex::Edges::xy(tagPad, tagPad),
                .justify = flex::Justify::SpaceBetween,
                .align = flex::Align::Start,
            });
            const flex::Slot bSlot = tagRow.slot(flex::Fixed(bW), flex::Fixed(bH));
            const flex::Slot aSlot = tagRow.slot(flex::Fixed(aW), flex::Fixed(aH));
            tagFx.solve(flex::Rect{viewMin.x, viewMin.y, viewW, viewH});

            const flex::Rect bTagR = tagFx.rect(bSlot);
            const flex::Rect aTagR = tagFx.rect(aSlot);

            if (activeItem && activeItem->is_animated) {
                detail::renderAnimatedMetadataPill(dl, stageWellR, ui, snap, activeItem);
            } else {
                ctl::finish(dl, bTagR.p0(), bTagR.p1(), ctl::Finish::Whisper, rSm);
                drawTextCentered(dl, monoFont, monoFs, bTagR.p0(), bTagR.p1(), t.body, beforeTag);
            }

            if (!ui.holdCompareActive) {
                ctl::finish(dl, aTagR.p0(), aTagR.p1(), ctl::Finish::Whisper, rSm);
                drawTextCentered(dl, monoFont, monoFs, aTagR.p0(), aTagR.p1(), t.body, afterTag);
            }
        } else {
            if (activeItem && activeItem->is_animated) {
                detail::renderAnimatedMetadataPill(dl, stageWellR, ui, snap, activeItem);
            }
            if (activeSkipped) {
                detail::renderSkippedNoticePill(dl, stageWellR, ui, app, snap, activeItem, modal);
            }
        }

        if (activeItem && activeItem->wrote_static_fallback) {
            detail::renderStaticFallbackBanner(dl, stageWellR, ui, activeItem);
        }

        flex::Rect zoomCapR;
        detail::renderFloatingZoomCapsule(dl, stageWellR, ui, fitScale, effScale,
                                          isCompare, modal, stagePixelated, zoomCapR);
        if (ui.animTotalFrames > 1) {
            detail::renderAnimPlaybackBar(dl, stageWellR, zoomCapR, ui, modal);
        }
    }

    dl->PopClipRect();
}

} // namespace

void renderWorkbench(ImDrawList* dl, ImVec2 winSize, UiViewState& ui, upix::gui::AppState& app,
                     const upix::gui::Snapshot& snap, SDL_Window* window,
                     DialogBridge* dlgFiles, DialogBridge* dlgFolder, DialogBridge* dlgOutDir) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool modal = ui.showModelPicker;

    static detail::FilmstripState filmstripState;
    static detail::ModelPickerState pickerState;
    static detail::InspectorState inspectorState;
    static int lastActiveIdx = -1;
    static std::string lastActivePath;
    static bool stagePixelated = false;
    static bool wasPickerOpen = false;

    const bool pickerJustOpened = modal && !wasPickerOpen;
    wasPickerOpen = modal;

    if (snap.active_input != lastActiveIdx ||
        (!snap.inputs.empty() &&
         snap.inputs[static_cast<size_t>(std::clamp(snap.active_input, 0, static_cast<int>(snap.inputs.size()) - 1))].path != lastActivePath)) {
        lastActiveIdx = snap.active_input;
        lastActivePath = snap.inputs.empty()
            ? std::string{}
            : snap.inputs[static_cast<size_t>(std::clamp(snap.active_input, 0, static_cast<int>(snap.inputs.size()) - 1))].path;
        ui.fitMode = true;
        ui.zoom = 1.0f;
        ui.pan = ImVec2(0.0f, 0.0f);
    }

    const ImVec2 wsMin(0.0f, dp(kTopbarH));
    const ImVec2 wsMax = winSize;
    const float wsW = std::max(0.0f, wsMax.x - wsMin.x);
    const float wsH = std::max(0.0f, wsMax.y - wsMin.y);
    dl->AddRectFilled(wsMin, wsMax, t.wellBg);

    const upix::gui::InputItem* activeItem = nullptr;
    if (!snap.inputs.empty()) {
        const int idx = std::clamp(snap.active_input, 0, static_cast<int>(snap.inputs.size()) - 1);
        activeItem = &snap.inputs[static_cast<size_t>(idx)];
    }

    const bool hasInputs = !snap.inputs.empty() || snap.job.phase != upix::gui::JobPhase::Idle;
    const bool isRunning = (snap.job.phase == upix::gui::JobPhase::Running ||
                            snap.job.phase == upix::gui::JobPhase::Cancelling);
    const bool activeSkipped = activeItem && activeItem->skipped;
    const bool activeHasOutput = activeItem
        ? (!activeItem->output_path.empty() || (activeItem->is_dir && !snap.job.outputs.empty()))
        : !snap.job.outputs.empty();
    const bool isError = activeItem
        ? (activeItem->status_kind == 3)
        : (snap.job.phase == upix::gui::JobPhase::Error);
    const bool isPartialFailure = (snap.job.phase == upix::gui::JobPhase::PartialFailure);
    const bool isCompare = !isRunning &&
                           !isError &&
                           !activeSkipped &&
                           activeHasOutput &&
                           (activeItem
                                ? (activeItem->status_kind == 2)
                                : (snap.job.phase == upix::gui::JobPhase::Done || isPartialFailure));
    const bool hasDock = hasInputs;

    if (ui.requestOpenFiles) {
        ui.requestOpenFiles = false;
        if (!modal && !isRunning) {
            SDL_ShowOpenFileDialog(onFileDialog, dlgFiles, window, nullptr, 0, nullptr, true);
        }
    }

    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;
    const float dockH = std::max(dp(70.0f), std::ceil(calcText(monoFont, dp(geist::type::MONO), "0/0").y) + dp(28.0f));
    const float targetInspW = (wsW < dp(920.0f)) ? std::clamp(wsW * 0.38f, dp(288.0f), dp(368.0f)) : dp(368.0f);

    static flex::Context shellCtx;
    flex::Layout fx(shellCtx);
    auto root = fx.row({
        .padding = flex::Edges::all(0.0f),
        .gap = 0.0f,
        .align = flex::Align::Stretch,
    });
    auto stageCol = root.col({
        .gap = 0.0f,
        .align = flex::Align::Stretch,
        .width = flex::Grow(1.0f).min(dp(240.0f)),
    });
    const flex::Slot stageWellSlot = stageCol.slot(flex::Auto(), flex::Grow(1.0f).min(dp(120.0f)));
    const flex::Slot dockSlot = stageCol.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(dockH),
        .visible = hasDock,
    });
    const flex::Slot vDivSlot = root.slot(flex::Fixed(hairlinePx()), flex::Fraction(1.0f));
    const flex::Slot inspSlot = root.slot(flex::Shrink(targetInspW, 1.0f).min(dp(280.0f)), flex::Fraction(1.0f));

    fx.solve(flex::Rect{wsMin.x, wsMin.y, wsW, wsH});

    const flex::Rect stageWellR = fx.rect(stageWellSlot);
    const flex::Rect dockRect = fx.rect(dockSlot);
    const bool dockVisible = fx.isVisible(dockSlot);
    const flex::Rect vDivR = fx.rect(vDivSlot);
    const flex::Rect inspRect = fx.rect(inspSlot);

    // Suppress background hits while centered model picker modal is open.
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 savedMousePos = io.MousePos;
    if (modal) {
        io.MousePos = ImVec2(-1.0e6f, -1.0e6f);
    }

    dl->AddRectFilled(stageWellR.p0(), stageWellR.p1(), t.wellBg);
    if (!hasInputs) {
        detail::renderEmptyDropzone(dl, stageWellR, ui, app, snap, window, dlgFiles, dlgFolder, modal);
    } else {
        renderStageCanvas(dl, stageWellR, ui, app, snap, activeItem,
                          isRunning, isCompare, isError, activeSkipped, modal, stagePixelated);
    }

    if (dockVisible) {
        detail::renderFilmstripDock(dl, dockRect, ui, app, snap, window, dlgFiles, isRunning, modal,
                                    filmstripState);
    } else {
        ui.filmstripFirstVis = 0;
        ui.filmstripLastVis = -1;
    }

    ctl::vHairline(dl, vDivR.x, vDivR.y, vDivR.bottom(), t.outline);

    detail::renderInspectorPane(dl, inspRect, ui, app, snap, activeItem, window, dlgOutDir,
                                isRunning, isCompare, isError, modal, savedMousePos,
                                inspectorState, pickerState);

    if (modal) {
        io.MousePos = savedMousePos;
    }
    const float pickerAnimT = motion::springTo(
        ImGui::GetID("wb.model_picker_anim"),
        modal ? 1.0f : 0.0f,
        modal ? motion::fitted(165.0f, 0.88f) : motion::fitted(115.0f, 0.96f),
        0.0f);
    ui.modelPickerAnimT = pickerAnimT;
    if (modal || (!motion::reduceMotion() && pickerAnimT > 0.005f)) {
        detail::renderModelPickerModal(winSize, ui, app, snap, pickerState, pickerJustOpened);
    }
}

} // namespace upix::views
