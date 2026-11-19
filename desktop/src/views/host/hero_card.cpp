// views/host/hero_card.cpp — QR & Endpoint Hero Card flex builder and renderer.
#include "views/host/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <cmath>

namespace upix::views::host_detail {
namespace {

double gCopiedUntil = -1.0;

} // namespace

HeroSlots buildHeroCard(upix::ui::flex::Container& page, float colW,
                        const upix::gui::Snapshot& snap,
                        ImFont* sansMed, ImFont* sans, ImFont* mono) {
    using namespace upix::ui;
    HeroSlots s;
    s.running = snap.host.running;
    s.curIp = snap.host.ips.empty()
                  ? std::string()
                  : snap.host.ips[static_cast<size_t>(
                        std::clamp(snap.host.selected_ip_idx, 0,
                                   static_cast<int>(snap.host.ips.size()) - 1))];
    const std::string portText = std::to_string(snap.host.port);
    s.groups = fpGroups(snap.host.fingerprint);
    s.fpDotted = dottedFp(snap.host.fingerprint);

    const float pad = dp(geist::space::XL);
    const float qrSz = dp(152.0f);
    const bool wide = (colW >= dp(560.0f));
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float spSm = dp(geist::space::SM);
    const float spMd = dp(geist::space::MD);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);

    const ImVec2 fpLblSz = calcText(sans, smallFs, upix::i18n::tr(upix::i18n::Key::HostFingerprint));
    const ImVec2 epLblSz = calcText(sans, smallFs, upix::i18n::tr(upix::i18n::Key::HostEndpoint));
    const float labelW = std::max(dp(72.0f), std::ceil(std::max(fpLblSz.x, epLblSz.x)) + dp(8.0f));

    s.stateText = s.running ? "LIVE" : "IDLE";
    const ImVec2 stateSz = calcText(mono, monoFs, s.stateText);
    s.subStatus = s.running ? (s.curIp.empty() ? portText : (s.curIp + ":" + portText))
                            : upix::i18n::tr(upix::i18n::Key::HostStopped);
    s.subFont = s.running ? mono : sans;
    s.subPx = s.running ? monoFs : smallFs;
    const ImVec2 subSz = calcText(s.subFont, s.subPx, s.subStatus.c_str());

    const char* startLbl = upix::i18n::tr(upix::i18n::Key::HostStart);
    const char* stopLbl = upix::i18n::tr(upix::i18n::Key::HostStop);
    s.btnLabel = s.running ? stopLbl : startLbl;
    const float startW = ctaWidth(sansMed, startLbl, true);
    const float stopW = ctaWidth(sansMed, stopLbl, true);
    const float runWFrac = std::clamp(
        motion::springTo(ImGui::GetID("host.service_w_t"), s.running ? 1.0f : 0.0f,
                         motion::fitted(155.0f, 0.88f), s.running ? 1.0f : 0.0f),
        0.0f, 1.0f);
    const float btnW = snapPx(startW + (stopW - startW) * runWFrac);
    const float btnH = std::max(dp(36.0f), std::ceil(calcText(sansMed, bodyFs, s.btnLabel).y) + dp(14.0f));
    const float ctrlH = dp(36.0f);
    const float portW = std::max(dp(84.0f), std::ceil(calcText(mono, monoFs, ": 65535").x) + dp(22.0f));
    const float monoH = std::ceil(calcText(mono, monoFs, "0").y);

    s.card = page.col({
        .align = flex::Align::Stretch,
        .width = flex::Grow(1.0f),
    });

    const flex::ContainerStyle bodyStyle{
        .padding = flex::Edges::all(pad),
        .gap = wide ? dp(geist::space::XXL) : dp(geist::space::LG),
        .align = wide ? flex::Align::Center : flex::Align::Stretch,
        .width = flex::Grow(1.0f),
    };
    auto body = wide ? s.card.row(bodyStyle) : s.card.col(bodyStyle);
    s.qr = body.slot(flex::Fixed(qrSz), flex::Fixed(qrSz), flex::AlignSelf::Center);

    auto infoCol = body.col({
        .gap = spMd,
        .align = flex::Align::Stretch,
        .width = wide ? flex::Grow(1.0f) : flex::Auto(),
    });

    // Row 1: Unified Fingerprint bar ([ EC61 · F2B6 · 6D4C · 25C4 | copy ])
    auto fpRow = infoCol.row({
        .gap = spMd,
        .align = flex::Align::Center,
        .height = flex::Fixed(ctrlH),
    });
    s.fpLbl = fpRow.slot(flex::Fixed(labelW), flex::Fixed(fpLblSz.y));
    s.fpBar = fpRow.row({
        .align = flex::Align::Stretch,
        .width = flex::Grow(1.0f).min(dp(200.0f)),
        .height = flex::Fixed(ctrlH),
    });
    auto fpTextWrap = s.fpBar.row({
        .padding = flex::Edges::xy(dp(12.0f), 0.0f),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f).min(dp(80.0f)),
        .height = flex::Fixed(ctrlH),
    });
    s.fpText = fpTextWrap.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(monoH));
    s.fpSep = s.fpBar.slot(flex::Fixed(hairlinePx()), flex::Fixed(ctrlH));
    s.copy = s.fpBar.slot(flex::Fixed(dp(38.0f)), flex::Fixed(ctrlH));

    // Row 2: Unified Endpoint bar ([ 192.168.0.126  LAN ▾ | : 9527 ])
    auto epRow = infoCol.row({
        .gap = spMd,
        .align = flex::Align::Center,
        .height = flex::Fixed(ctrlH),
    });
    s.epLbl = epRow.slot(flex::Fixed(labelW), flex::Fixed(epLblSz.y));

    s.epBar = epRow.row({
        .align = flex::Align::Stretch,
        .width = flex::Grow(1.0f).min(dp(200.0f)),
        .height = flex::Fixed(ctrlH),
    });

    const char* kind = ipKind(s.curIp);
    const float kindW = kind[0] ? ctl::metaChipWidth(mono, kind, false, dp(6.0f)) : 0.0f;
    s.ipTrig = s.epBar.row({
        .padding = flex::Edges::only(dp(12.0f), 0.0f, dp(10.0f), 0.0f),
        .gap = dp(8.0f),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f).min(dp(110.0f)),
        .height = flex::Fixed(ctrlH),
    });
    s.ipTrigText = s.ipTrig.slot(flex::Grow(1.0f).min(dp(32.0f)), flex::Fixed(monoH));
    s.ipTrigKind = s.ipTrig.slot(flex::Fixed(kindW), flex::Fixed(metaChipH),
                                 flex::AlignSelf::Center, {}, kind[0] != '\0');
    s.ipTrigChev = s.ipTrig.slot(flex::Fixed(dp(12.0f)), flex::Fixed(dp(12.0f)));
    s.epSep = s.epBar.slot(flex::Fixed(hairlinePx()), flex::Fixed(ctrlH));
    s.port = s.epBar.slot(flex::Fixed(portW), flex::Fixed(ctrlH));

    // Bottom full-bleed Action Bar
    s.footerDiv = s.card.slot(flex::Grow(1.0f), flex::Fixed(hairlinePx()));
    s.footerBar = s.card.row({
        .padding = flex::Edges::xy(pad, dp(12.0f)),
        .gap = spMd,
        .rowGap = spSm,
        .justify = flex::Justify::SpaceBetween,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
        .width = flex::Grow(1.0f),
    });
    auto statusGroup = s.footerBar.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .width = flex::Flex(dp(120.0f), 1.0f, 1.0f).min(dp(80.0f)),
    });
    s.statusDot = statusGroup.slot(flex::Fixed(dp(10.0f)), flex::Fixed(dp(10.0f)));
    s.state = statusGroup.slot(flex::Fixed(std::ceil(stateSz.x) + dp(2.0f)), flex::Fixed(stateSz.y));
    s.sub = statusGroup.slot(flex::Grow(1.0f, dp(20.0f)).min(dp(20.0f)), flex::Fixed(subSz.y));
    s.cta = s.footerBar.slot(flex::Fixed(btnW), flex::Fixed(btnH));

    return s;
}

void drawHeroCard(ImDrawList* dl, const upix::ui::flex::Layout& fx, const HeroSlots& s,
                  UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                  ImFont* sansMed, ImFont* sans, ImFont* mono, bool modal,
                  ImVec2& ipTrig0, ImVec2& ipTrig1, bool& ipTrigDrawn) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    const float lineT = hairlinePx();
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);

    const flex::Rect cardRect = s.card.rect();
    ctl::flatSection(dl, cardRect.p0(), cardRect.p1(), rLg, t.surface, t.outline);

    // Bottom Action Bar inset surface + top hairline rule
    const flex::Rect fd = fx.rect(s.footerDiv);
    const ImU32 footerBg = dark ? t.panelBg : t.recessed;
    dl->AddRectFilled(snapPt(cardRect.x + lineT, fd.bottom()),
                      snapPt(cardRect.right() - lineT, cardRect.bottom() - lineT),
                      footerBg, std::max(0.0f, rLg - lineT),
                      ImDrawFlags_RoundCornersBottom);
    ctl::hairlineRule(dl, cardRect.x, cardRect.right(), fd.y);

    drawQr(dl, fx.p0(s.qr), fx.p1(s.qr), snap.host.qr_payload,
           s.running && !snap.host.qr_payload.empty(), sans);

    const ImU32 barBg = dark ? t.container : t.recessed;
    const ImU32 barBorder = dark ? t.outlineStrong : t.outlineInput;
    const ImU32 barHover = dark ? t.high : t.high;
    const ImU32 sepCol = dark ? t.outlineStrong : t.outlineInput;

    // Row 1: Unified Fingerprint bar
    const flex::Rect fpLblR = fx.rect(s.fpLbl);
    drawTextCenteredY(dl, sans, smallFs, fpLblR.x, fpLblR.y, fpLblR.bottom(),
                      t.mute, upix::i18n::tr(upix::i18n::Key::HostFingerprint));
    {
        const flex::Rect fpR = s.fpBar.rect();
        const ImVec2 fp0 = snapPt(fpR.p0());
        const ImVec2 fp1 = snapPt(fpR.p1());
        dl->AddRectFilled(fp0, fp1, barBg, rMd);

        const flex::Rect ftr = fx.rect(s.fpText);
        const ImVec2 fullSz = calcText(mono, monoFs, s.fpDotted.c_str());
        if (fullSz.x <= ftr.w + 1.0f) {
            float curX = ftr.x;
            const char* dotStr = " \u00B7 ";
            const float dotW = calcText(mono, monoFs, dotStr).x;
            for (size_t i = 0; i < 4; ++i) {
                if (i > 0) {
                    drawTextCenteredY(dl, mono, monoFs, curX, fp0.y, fp1.y, t.faint, dotStr);
                    curX += dotW;
                }
                drawTextCenteredY(dl, mono, monoFs, curX, fp0.y, fp1.y, t.ink, s.groups[i].c_str());
                curX += calcText(mono, monoFs, s.groups[i].c_str()).x;
            }
        } else {
            ellipsisTextCentered(dl, mono, monoFs, ftr.x, fp0.y, fp1.y, ftr.w,
                                 t.ink, s.fpDotted.c_str());
        }

        const flex::Rect copyR = fx.rect(s.copy);
        const ImVec2 c0 = snapPt(copyR.p0());
        const ImVec2 c1 = snapPt(copyR.p1());
        const bool copied = ImGui::GetTime() < gCopiedUntil;
        const ImGuiID copyId = ImGui::GetID("host.copyfp");
        const auto copyHit = ctl::detail::hit(copyId, c0, c1, !modal && !ui.showIpPicker);
        const float copyHovT = motion::hoverFactor(ctl::detail::salt(copyId, 5),
                                                   !modal && !ui.showIpPicker && copyHit.hovered);
        if (copied) {
            dl->AddRectFilled(c0, c1, t.accentSoft, rMd, ImDrawFlags_RoundCornersRight);
            drawIcon(dl, "check", copyR.center(), dp(13.5f), t.accent, dp(1.8f));
        } else {
            if (copyHit.held || copyHovT > 0.01f) {
                const ImU32 cFill = motion::mix(barBg, barHover, copyHit.held ? 1.0f : copyHovT);
                dl->AddRectFilled(c0, c1, cFill, rMd, ImDrawFlags_RoundCornersRight);
            }
            const ImU32 iconCol = motion::mix(t.mute, t.ink, copyHit.held ? 1.0f : copyHovT);
            drawIcon(dl, "copy", copyR.center(), dp(13.5f), iconCol, dp(1.6f));
            if (copyHit.clicked) {
                SDL_SetClipboardText(snap.host.fingerprint.c_str());
                gCopiedUntil = ImGui::GetTime() + 1.5;
            }
        }
        ctl::tooltip(dl, ctl::detail::salt(copyId, 4), c0, c1,
                     copied ? upix::i18n::tr(upix::i18n::Key::HostCopied)
                            : upix::i18n::tr(upix::i18n::Key::HostCopyFp),
                     sans, copyHit.hovered, copyHit.focused);
        ctl::detail::focusRing(dl, c0, c1, rMd, copyHit.focused);

        dl->AddRect(fp0, fp1, barBorder, rMd, 0, lineT);
        const float sx = snapPx(fx.rect(s.fpSep).x);
        const float sepInset = dp(7.0f);
        dl->AddLine(ImVec2(sx, fp0.y + sepInset), ImVec2(sx, fp1.y - sepInset), sepCol, lineT);
    }

    // Row 2: Unified Endpoint bar ([ 192.168.0.126  LAN ▾ | : 9527 ])
    const flex::Rect epLblR = fx.rect(s.epLbl);
    drawTextCenteredY(dl, sans, smallFs, epLblR.x, epLblR.y, epLblR.bottom(),
                      t.mute, upix::i18n::tr(upix::i18n::Key::HostEndpoint));

    const flex::Rect epR = s.epBar.rect();
    const ImVec2 ep0 = snapPt(epR.p0());
    const ImVec2 ep1 = snapPt(epR.p1());

    bool trigFocused = false;
    {
        const flex::Rect trigR = s.ipTrig.rect();
        const ImVec2 a = snapPt(trigR.p0());
        const ImVec2 b = snapPt(trigR.p1());
        ipTrig0 = a;
        ipTrig1 = b;
        ipTrigDrawn = true;

        const bool canPick = !modal && !snap.host.ips.empty();
        ImGui::SetCursorScreenPos(a);
        if (!canPick) ImGui::BeginDisabled();
        const bool trigClicked = ImGui::InvisibleButton("##host.ip_trigger", trigR.size());
        const bool trigHov = canPick && ImGui::IsItemHovered();
        trigFocused = canPick && ImGui::IsItemFocused();
        if (!canPick) ImGui::EndDisabled();
        ctl::hoverCursor(trigHov);
        if (trigClicked && canPick) {
            ui.showIpPicker = !ui.showIpPicker;
        }

        const float trigHovT = motion::hoverFactor(ImGui::GetID("host.ip_trigger.hov"),
                                                   trigHov && !ui.showIpPicker);
        const float trigActiveT = ui.showIpPicker ? 1.0f : trigHovT;

        dl->AddRectFilled(a, b, motion::mix(barBg, barHover, trigActiveT),
                          rMd, ImDrawFlags_RoundCornersLeft);

        const char* shown = s.curIp.empty() ? "—" : s.curIp.c_str();
        const flex::Rect itr = fx.rect(s.ipTrigText);
        ellipsisTextCentered(dl, mono, monoFs, itr.x, a.y, b.y, itr.w,
                             s.curIp.empty() ? t.faint : t.ink, shown);

        if (fx.isVisible(s.ipTrigKind)) {
            const ImU32 tagFill = withAlpha(t.ink, dark ? 0.06f : 0.05f);
            ctl::metaChip(dl, mono, fx.p0(s.ipTrigKind), ipKind(s.curIp), 0, t.mute,
                          tagFill, dp(ctl::geom::META_CHIP_H), dp(6.0f));
        }

        const float ipChevT = motion::springTo(
            ImGui::GetID("host.ip_chev_anim"),
            ui.showIpPicker ? 1.0f : 0.0f,
            ui.showIpPicker ? motion::fitted(135.0f, 0.88f) : motion::fitted(95.0f, 0.96f),
            0.0f);
        constexpr float kPi = 3.14159265f;
        drawChevronRotated(dl, fx.rect(s.ipTrigChev).center(), dp(11.0f),
                           std::clamp(ipChevT, 0.0f, 1.0f) * kPi,
                           motion::mix(t.mute, t.ink, trigActiveT), dp(1.6f));
    }

    {
        int nextPort = snap.host.port;
        if (portInputField(dl, ImGui::GetID("host.port"), fx.p0(s.port), fx.p1(s.port),
                           snap.host.port, !s.running && !modal && !ui.showIpPicker,
                           s.running && !modal && !ui.showIpPicker,
                           mono, sans, nextPort, ImDrawFlags_RoundCornersRight, false)) {
            app.setHostPort(nextPort);
        }
    }

    // Outer compound frame + inset vertical separator
    dl->AddRect(ep0, ep1, barBorder, rMd, 0, lineT);
    {
        const float sx = snapPx(fx.rect(s.epSep).x);
        const float sepInset = dp(7.0f);
        dl->AddLine(ImVec2(sx, ep0.y + sepInset), ImVec2(sx, ep1.y - sepInset), sepCol, lineT);
    }

    if (trigFocused && !ui.showIpPicker) {
        ctl::detail::focusRing(dl, fx.p0(s.ipTrig), fx.p1(s.ipTrig), rMd, true);
    }

    const float runT = motion::springTo(
        ImGui::GetID("host.service_run_t"), s.running ? 1.0f : 0.0f,
        motion::fitted(155.0f, 0.88f), s.running ? 1.0f : 0.0f);
    const float clRun = std::clamp(runT, 0.0f, 1.0f);

    // Footer status + animated Start/Stop service CTA
    const ImU32 stateCol = motion::mix(t.mute, t.accent, clRun);
    const ImVec2 dotC = snapPt(fx.rect(s.statusDot).center());
    const float dotR = dp(3.0f);
    if (clRun > 0.02f) {
        dl->AddCircleFilled(dotC, dotR + dp(2.0f) * clRun, withAlpha(t.accent, 0.22f * clRun), 16);
        if (clRun < 0.99f && !motion::reduceMotion()) {
            const float rippleR = dotR + clRun * dp(9.0f);
            const float rippleA = std::sin(clRun * 3.14159265f) * 0.55f;
            dl->AddCircle(dotC, rippleR, withAlpha(t.accent, rippleA), 18, hairlinePx());
        }
        dl->AddCircleFilled(dotC, dotR, stateCol, 14);
    }
    if (clRun < 0.98f) {
        dl->AddCircle(dotC, dotR, withAlpha(t.mute, 1.0f - clRun), 14, dp(1.4f));
    }
    const flex::Rect stR = fx.rect(s.state);
    drawTextCenteredY(dl, mono, monoFs, stR.x, stR.y, stR.bottom(), stateCol, s.stateText);

    const flex::Rect subR = fx.rect(s.sub);
    if (subR.w >= dp(20.0f)) {
        ellipsisTextCentered(dl, s.subFont, s.subPx, subR.x, subR.y, subR.bottom(), subR.w,
                             motion::mix(t.mute, t.body, clRun), s.subStatus.c_str());
    }

    {
        const ImVec2 p0 = snapPt(fx.p0(s.cta));
        const ImVec2 p1 = snapPt(fx.p1(s.cta));
        const bool canAct = !modal && !ui.showIpPicker;
        const ImGuiID ctaId = ImGui::GetID("host.service_cta");
        const ctl::detail::Hit h = ctl::detail::hit(ctaId, p0, p1, canAct);
        const float hovT = motion::hoverFactor(ctl::detail::salt(ctaId, 5), canAct && h.hovered);
        const float pressT = motion::springTo(ctl::detail::salt(ctaId, 2),
                                            (canAct && h.held) ? 1.0f : 0.0f, motion::PRESS, 0.0f);
        const float pressClamp = std::clamp(pressT, 0.0f, 1.0f);
        const float scaleMix = 1.0f - 0.028f * pressT * clRun;
        const float sinkPx = snapPx(pressT * dp(1.2f) * (1.0f - clRun));
        ImVec2 q0, q1;
        ctl::detail::scaled(ImVec2(p0.x, p0.y + sinkPx), ImVec2(p1.x, p1.y + sinkPx),
                            canAct ? scaleMix : 1.0f, q0, q1);

        if (clRun < 0.90f && pressClamp < 0.85f) {
            ctl::detail::drawOuter(
                dl, q0, q1, rMd,
                ctl::shadowBlack(1.0f, 1.0f, 0.0f, (dark ? 0.30f : 0.18f) * (1.0f - clRun) * (1.0f - pressClamp)));
        }
        const ImU32 startFill = motion::mix(motion::mix(t.ink, t.inkHover, hovT), t.inkPress, pressClamp);
        const ImU32 stopRest = dark ? t.high : t.surface;
        const ImU32 stopHov = dark ? t.highest : t.container;
        const ImU32 stopPress = dark ? t.container : t.high;
        const ImU32 stopFill = motion::mix(motion::mix(stopRest, stopHov, hovT), stopPress, pressClamp);
        dl->AddRectFilled(q0, q1, motion::mix(startFill, stopFill, clRun), rMd);
        if (clRun > 0.02f) {
            const ImU32 stopBorder = dark ? t.outlineStrong : t.outlineInput;
            dl->AddRect(q0, q1, withAlpha(stopBorder, clRun), rMd, 0, lineT);
        }

        const char* startLbl = upix::i18n::tr(upix::i18n::Key::HostStart);
        const char* stopLbl = upix::i18n::tr(upix::i18n::Key::HostStop);
        const float slideSpan = dp(7.0f);
        const float iconGap = dp(8.0f);
        dl->PushClipRect(q0, q1, true);
        if (clRun < 0.99f) {
            const float a = std::clamp(1.0f - clRun * 1.45f, 0.0f, 1.0f);
            const float dy = snapPx(-clRun * slideSpan);
            drawIconLabelCentered(dl, ImVec2(q0.x, q0.y + dy), ImVec2(q1.x, q1.y + dy),
                                  sansMed, bodyFs, "play", dp(15.0f), iconGap,
                                  withAlpha(t.onInk, a), startLbl);
        }
        if (clRun > 0.01f) {
            const float a = std::clamp((clRun - 0.18f) * 1.22f, 0.0f, 1.0f);
            const float dy = snapPx((1.0f - clRun) * slideSpan);
            const ImU32 stopInk = motion::mix(t.ink, t.error, std::max(hovT, pressClamp) * 0.65f);
            drawIconLabelCentered(dl, ImVec2(q0.x, q0.y + dy), ImVec2(q1.x, q1.y + dy),
                                  sansMed, bodyFs, "stop", dp(14.0f), iconGap,
                                  withAlpha(stopInk, a), stopLbl);
        }
        dl->PopClipRect();
        ctl::detail::focusRing(dl, p0, p1, rMd, h.focused);

        if (h.clicked) {
            if (s.running) app.hostStop();
            else app.hostStart();
        }
    }
}

} // namespace upix::views::host_detail
