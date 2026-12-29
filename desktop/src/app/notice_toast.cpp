// app/notice_toast.cpp — global auto-dismissing toast notification overlay.
#include "app/event_wait_policy.hpp"
#include "app/internal.hpp"
#include "app/idle_wait.hpp"
#include "i18n.hpp"
#include "ui/controls.hpp"
#include "ui/geist.hpp"
#include "ui/icons.hpp"
#include "ui/motion.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>

namespace upix::app {

void renderNoticeToast(ImDrawList* rootDl, ImVec2 winSize, upix::views::UiViewState& ui,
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
        ui.noticeToastElapsedSec += clampNoticeToastDt(dt);
    }
    ui.noticeToastLastTick = now;

    float alpha = 1.0f;
    if (autoDismiss) {
        if (ui.noticeToastHovered) {
            ui.noticeToastElapsedSec = std::min(ui.noticeToastElapsedSec, kNoticeAutoDismissSec - 0.05);
            ui.noticeToastFading = false;
            ui.noticeToastTimerActive = false;
        } else if (ui.noticeToastElapsedSec >= kNoticeAutoDismissSec) {
            if (reduce) {
                app.clearNotice();
                ui.noticeToastVisible = false;
                ui.noticeToastTimerActive = false;
                ui.noticeToastFading = false;
                requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
                return;
            }
            const double fadeElapsed = ui.noticeToastElapsedSec - kNoticeAutoDismissSec;
            if (fadeElapsed >= kNoticeFadeOutSec) {
                app.clearNotice();
                ui.noticeToastVisible = false;
                ui.noticeToastTimerActive = false;
                ui.noticeToastFading = false;
                requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
                return;
            }
            alpha = std::clamp(1.0f - static_cast<float>(fadeElapsed / kNoticeFadeOutSec), 0.0f, 1.0f);
            ui.noticeToastFading = true;
            ui.noticeToastTimerActive = true;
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

    ImDrawList* dl = pairingOpen ? rootDl : ImGui::GetForegroundDrawList();
    if (!dl) return;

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
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
    } else if (pairingOpen) {
        drawIcon(dl, "x", ImVec2(closePos.x + closeSz * 0.5f, closePos.y + closeSz * 0.5f),
                 dp(12.0f), withAlpha(t.mute, alpha));
    }
}

} // namespace upix::app
