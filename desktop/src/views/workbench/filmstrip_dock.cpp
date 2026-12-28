// views/workbench/filmstrip_dock.cpp — Bottom image queue dock.
#include "views/workbench/internal.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

namespace {

std::string formatErrorPreview(std::string_view raw, size_t maxBytes = 84) {
    std::string clean;
    clean.reserve(std::min(raw.size(), maxBytes + 4));
    bool prevSpace = false;
    for (char ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (!clean.empty() && !prevSpace) {
                clean.push_back(' ');
                prevSpace = true;
            }
            continue;
        }
        if (ch == ' ') {
            if (clean.empty() || prevSpace) continue;
            prevSpace = true;
        } else {
            prevSpace = false;
        }
        clean.push_back(ch);
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.size() <= maxBytes) return clean;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    while (cut > 0 && clean[cut - 1] == ' ') --cut;
    clean.resize(cut);
    clean += "…";
    return clean;
}

} // namespace

void renderFilmstripDock(ImDrawList* dl, const upix::ui::flex::Rect& dockRect, UiViewState& ui,
                         upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                         SDL_Window* window, DialogBridge* dlgFiles, bool isRunning, bool modal,
                         FilmstripState& state) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;

    dl->AddRectFilled(dockRect.p0(), dockRect.p1(), t.panelBg);
    ctl::hHairline(dl, dockRect.x, dockRect.right(), dockRect.y, t.outline);

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float rMd = dp(geist::radius::MD);
    const float rSm = dp(geist::radius::SM);

    using upix::i18n::Key;
    using upix::i18n::tr;
    const size_t doneCnt = snap.done_count;
    const size_t failCnt = snap.failed_count;
    char cntBuf[64] = {};
    const char* cntText = (failCnt > 0)
        ? formatKeyInto(cntBuf, Key::DockSummaryFailedFmt, doneCnt, snap.inputs.size(), failCnt)
        : formatInto(cntBuf, "{}/{}", doneCnt, snap.inputs.size());
    const ImVec2 cntSz = calcText(monoFont, monoFs, cntText);

    const ImGuiIO& io = ImGui::GetIO();
    const ImGuiID clearId = ImGui::GetID("##dock_clear");
    const bool clearArmed = ctl::isConfirmArmed(clearId);
    const char* clearLabel = tr(clearArmed ? Key::CommonConfirmClearQ : Key::CommonClear);
    const float clearFs = clearArmed ? bodyFs : smallFs;
    const float clearW = std::max(dp(52.0f), std::ceil(calcText(sansFont, clearFs, clearLabel).x) + dp(20.0f));
    const float actBtnH = std::max(dp(32.0f), std::ceil(calcText(sansFont, bodyFs, tr(Key::CommonConfirmQ)).y) + dp(10.0f));

    const float kCardW = dp(76.0f);
    const float kCardH = dp(54.0f);
    const float kCardGap = dp(8.0f);
    const float kAddTileW = dp(48.0f);

    // 1. Compute intrinsic filmstrip width in O(1) arithmetic (hysteresis-free overflow check).
    const size_t nInputs = snap.inputs.size();
    const float stride = kCardW + kCardGap;
    const float stripContentW = static_cast<float>(nInputs) * stride + kAddTileW;

    const bool showNavHint = snap.inputs.size() > 1;
    const char* navHintText = "[ ]";
    const ImVec2 navHintSz = calcText(monoFont, monoFs, navHintText);
    const float navHintW = std::ceil(navHintSz.x) + dp(10.0f);
    const float navHintH = std::ceil(navHintSz.y) + dp(6.0f);

    // 2. Solve outer dock row (first check strip width without persistent '+' to prevent frame oscillation).
    static flex::Context dockBarCtx;
    auto solveDockBar = [&](bool withPersistentAdd, flex::Rect& outStripR, flex::Rect& outAddR,
                            bool& outAddVis, flex::Rect& outCntR, flex::Rect& outNavHintR,
                            bool& outNavHintVis, flex::Rect& outClearR, bool snapDpi) {
        flex::Layout fx(dockBarCtx);
        auto row = fx.row({
            .padding = flex::Edges::xy(dp(geist::space::LG), dp(8.0f)),
            .gap = dp(geist::space::MD),
            .align = flex::Align::Center,
        });
        const flex::Slot stripSlot = row.slot({
            .width = flex::Grow(1.0f),
            .height = flex::Fraction(1.0f),
            .margin = flex::Edges::only(0.0f, 0.0f, dp(12.0f), 0.0f),
        });
        auto acts = row.row({
            .gap = dp(geist::space::SM),
            .align = flex::Align::Center,
        });
        const flex::Slot addActSlot = acts.slot({
            .width = flex::Fixed(actBtnH),
            .height = flex::Fixed(actBtnH),
            .visible = withPersistentAdd,
        });
        const flex::Slot cntSlot = acts.slot(flex::Fixed(textBasis(cntSz.x)), flex::Fixed(cntSz.y));
        const flex::Slot navHintSlot = acts.slot({
            .width = flex::Fixed(navHintW),
            .height = flex::Fixed(navHintH),
            .visible = showNavHint,
        });
        const flex::Slot clearSlot = acts.slot(flex::Fixed(clearW), flex::Fixed(actBtnH));

        fx.solve(dockRect, snapDpi);
        outStripR = fx.rect(stripSlot);
        outAddR = fx.rect(addActSlot);
        outAddVis = fx.isVisible(addActSlot);
        outCntR = fx.rect(cntSlot);
        outNavHintR = fx.rect(navHintSlot);
        outNavHintVis = fx.isVisible(navHintSlot);
        outClearR = fx.rect(clearSlot);
    };

    flex::Rect stripR, addActR, cntR, navHintR, clearR;
    bool addActVis = false;
    bool navHintVis = false;
    solveDockBar(false, stripR, addActR, addActVis, cntR, navHintR, navHintVis, clearR, false);
    const bool showPersistentAdd = (stripContentW > stripR.w);
    solveDockBar(showPersistentAdd, stripR, addActR, addActVis, cntR, navHintR, navHintVis, clearR, true);

    if (addActVis) {
        if (ctl::iconAction(dl, ImGui::GetID("##dock_add_persistent"), addActR.p0(), addActR.w, "plus",
                            tr(Key::DockAddImage), sansFont, dp(15.0f), rMd, !isRunning, false)) {
            SDL_ShowOpenFileDialog(onFileDialog, dlgFiles, window, nullptr, 0, nullptr, true);
        }
    }
    drawTextCenteredY(dl, monoFont, monoFs, cntR.x, cntR.y, cntR.bottom(), failCnt > 0 ? t.error : t.mute, cntText);
    if (navHintVis) {
        const ImVec2 h0 = snapPt(navHintR.p0());
        const ImVec2 h1 = snapPt(navHintR.p1());
        dl->AddRectFilled(h0, h1, t.container, rSm);
        dl->AddRect(h0, h1, t.outline, rSm, 0, hairlinePx());
        drawTextCentered(dl, monoFont, monoFs, h0, h1, t.mute, navHintText);
        if (!modal) {
            ctl::tooltip(dl, ImGui::GetID("##dock_nav_hint_tip"), h0, h1,
                         tr(Key::DockNavHintTip), sansFont, ctl::mouseIn(h0, h1), false);
        }
    }
    if (ctl::confirmButton(dl, clearId, tr(Key::CommonClear), tr(Key::CommonConfirmClearQ), sansFont,
                           clearR.p0(), clearR.p1(), !isRunning,
                           nullptr, nullptr, dp(15.0f), 3.0f, true, false)) {
        app.clearInputs();
    }

    const float maxDockScroll = std::max(0.0f, stripContentW - stripR.w);
    if (ui.scrollFilmstripToActive) {
        ui.scrollFilmstripToActive = false;
        if (nInputs > 0 && maxDockScroll > 0.0f) {
            const int actIdx = std::clamp(snap.active_input, 0, static_cast<int>(nInputs) - 1);
            const float itemLeft = static_cast<float>(actIdx) * stride;
            const float itemRight = itemLeft + kCardW;
            if (itemLeft < state.scrollTarget) {
                state.scrollTarget = itemLeft;
            } else if (itemRight > state.scrollTarget + stripR.w) {
                state.scrollTarget = itemRight - stripR.w;
            }
        }
    }
    if (!modal && ctl::mouseIn(stripR.p0(), stripR.p1()) && std::fabs(io.MouseWheel) > 0.001f && maxDockScroll > 0.0f) {
        state.scrollTarget -= io.MouseWheel * dp(48.0f);
    }
    state.scrollTarget = std::clamp(state.scrollTarget, 0.0f, maxDockScroll);
    state.scroll = std::clamp(motion::smoothScroll(ImGui::GetID("wb.dock_scroll"), state.scrollTarget), 0.0f, maxDockScroll);

    int firstIdx = 0;
    int lastIdx = -1;
    if (nInputs > 0 && stripR.w > 0.0f && stride > 0.0f) {
        firstIdx = std::clamp(static_cast<int>(std::floor(state.scroll / stride)), 0, static_cast<int>(nInputs) - 1);
        lastIdx = std::clamp(static_cast<int>(std::ceil((state.scroll + stripR.w) / stride)), 0, static_cast<int>(nInputs) - 1);
    }
    ui.filmstripFirstVis = firstIdx;
    ui.filmstripLastVis = lastIdx;
    const float cardY = snapPx(stripR.y + (stripR.h - kCardH) * 0.5f);

    dl->PushClipRect(stripR.p0(), stripR.p1(), true);
    const bool dark = (geist::mode() == geist::Mode::Dark);
    const float thumbSz = dp(42.0f);
    const float actColW = dp(20.0f);
    static flex::Context cardCtx;
    for (int idx = firstIdx; idx <= lastIdx; ++idx) {
        const size_t i = static_cast<size_t>(idx);
        const auto& item = snap.inputs[i];
        const flex::Rect cardR{snapPx(stripR.x - state.scroll + static_cast<float>(i) * stride), cardY, kCardW, kCardH};
        const ImVec2 c0 = cardR.p0();
        const ImVec2 c1 = cardR.p1();
        if (c1.x < stripR.x || c0.x > stripR.right()) continue;

        const bool isActive = (static_cast<int>(i) == snap.active_input);

        flex::Layout cardFx(cardCtx);
        auto card = cardFx.row({
            .padding = flex::Edges::only(dp(6.0f), dp(6.0f), dp(4.0f), dp(6.0f)),
            .gap = dp(4.0f),
            .align = flex::Align::Center,
            .width = flex::Fixed(kCardW),
            .height = flex::Fixed(kCardH),
        });
        const flex::Slot thumbSlot = card.slot(flex::Fixed(thumbSz), flex::Fixed(thumbSz));
        auto actionCol = card.col({
            .justify = flex::Justify::SpaceBetween,
            .align = flex::Align::Center,
            .width = flex::Fixed(actColW),
            .height = flex::Fixed(thumbSz),
        });
        const flex::Slot rmSlot = actionCol.slot(flex::Fixed(actColW), flex::Fixed(actColW));
        const flex::Slot dotSlot = actionCol.slot(flex::Fixed(dp(12.0f)), flex::Fixed(dp(14.0f)));
        cardFx.solve(cardR);

        const flex::Rect thumbR = cardFx.rect(thumbSlot);
        const flex::Rect rmR = cardFx.rect(rmSlot);
        const flex::Rect dotR = cardFx.rect(dotSlot);

        ImU32 dotCol = t.mute;
        char pctTextBuf[16] = {};
        const char* stStr = tr(Key::DockQueued);
        if (item.status_kind == 1) {
            dotCol = t.accent;
            stStr = formatInto(pctTextBuf, "{}%", snap.job.percent);
        } else if (item.skipped) {
            dotCol = t.warning;
            stStr = tr(Key::StatusSkipped);
        } else if (item.status_kind == 2 && item.wrote_static_fallback) {
            dotCol = t.warning;
            stStr = tr(Key::StatusStaticFallback);
        } else if (item.status_kind == 2) {
            dotCol = t.accent;
            stStr = tr(Key::DockDone);
        } else if (item.status_kind == 3) {
            dotCol = t.error;
            stStr = item.status_text.empty() ? tr(Key::DockFailed) : item.status_text.c_str();
        }
        char tipBuf[320] = {};
        const char* tipText = stStr;
        if (item.status_kind == 3 && !item.error_detail.empty()) {
            const std::string errPreview = formatErrorPreview(item.error_detail);
            if (!errPreview.empty()) {
                tipText = item.name.empty()
                    ? formatInto(tipBuf, "{}: {}", stStr, errPreview)
                    : formatInto(tipBuf, "{} · {}: {}", item.name, stStr, errPreview);
            } else if (!item.name.empty()) {
                tipText = formatInto(tipBuf, "{} · {}", item.name, stStr);
            }
        } else if (!item.name.empty()) {
            tipText = formatInto(tipBuf, "{} · {}", item.name, stStr);
        }

        const bool inStripClip = ctl::mouseIn(stripR.p0(), stripR.p1());
        const bool overRm = !modal && !isRunning && inStripClip && ctl::mouseIn(rmR.p0(), rmR.p1());

        bool hov = false;
        bool held = false;
        bool clicked = false;
        bool focused = false;
        bool rmClicked = false;
        ImGuiID cardHovId = 0;
        if (!modal) {
            ImGui::PushID(static_cast<int>(i));
            cardHovId = ImGui::GetID("##film_card_hov");
            ImGui::SetCursorScreenPos(c0);
            ImGui::SetNextItemAllowOverlap();
            clicked = ImGui::InvisibleButton("##film_card", cardR.size());
            hov = inStripClip && ImGui::IsItemHovered() && !overRm;
            held = ImGui::IsItemActive() && !overRm;
            focused = ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
            ctl::hoverCursor(hov);
            ctl::tooltip(dl, ImGui::GetID("##film_tip"), c0, c1, tipText,
                         sansFont, hov, false);
            ImGui::PopID();
        } else {
            cardHovId = ctl::detail::salt(ImGui::GetID("##film_card_hov_m"), static_cast<int>(i));
        }

        const float cardPress = motion::pressScale(
            ctl::detail::salt(cardHovId, 2), held, motion::PRESS_SCALE);
        ImVec2 dc0, dc1;
        ctl::detail::scaled(c0, c1, cardPress, dc0, dc1);

        const float cardHovT = motion::hoverFactor(cardHovId, hov);
        const float cardActT = motion::approach(
            ctl::detail::salt(cardHovId, 3), isActive ? 1.0f : 0.0f, motion::FAST, isActive ? 1.0f : 0.0f);
        const ImU32 cardRestBg = dark ? motion::mix(t.surface, t.container, cardActT) : t.surface;
        const ImU32 cardHovBg = dark ? t.high : t.container;
        dl->AddRectFilled(dc0, dc1, motion::mix(cardRestBg, cardHovBg, cardHovT), rMd);

        drawMiniThumb(dl, snapPt(thumbR.p0()), snapPt(thumbR.p1()), ui, rSm, i, item.path);
        if (item.is_animated) {
            const char* fmtLbl = inferInputFormatLabel(&item);
            if (!fmtLbl || fmtLbl[0] == '\0') fmtLbl = "GIF";
            const float bFs = dp(9.0f);
            const float bPadX = dp(3.0f);
            const float maxBadgeW = thumbR.w - dp(4.0f);
            char badgeBuf[24] = {};
            const char* badgeTxt =
                item.frame_count > 1 ? formatInto(badgeBuf, "{} · {}f", fmtLbl, item.frame_count) : fmtLbl;
            ImVec2 bSz = calcText(monoFont, bFs, badgeTxt);
            if (item.frame_count > 1 && std::ceil(bSz.x) + bPadX * 2.0f > maxBadgeW) {
                badgeTxt = formatInto(badgeBuf, "{}f", item.frame_count);
                bSz = calcText(monoFont, bFs, badgeTxt);
            }
            const float bH = std::ceil(bSz.y) + dp(2.0f);
            const float bW = std::min(maxBadgeW, std::ceil(bSz.x) + bPadX * 2.0f);
            const ImVec2 bp0 = snapPt(thumbR.x + dp(2.0f), thumbR.bottom() - bH - dp(2.0f));
            const ImVec2 bp1 = snapPt(bp0.x + bW, bp0.y + bH);
            dl->AddRectFilled(bp0, bp1, withAlpha(hex(0x09090B), 0.82f), dp(2.5f));
            drawTextFitCentered(dl, monoFont, bFs,
                                flex::Rect{bp0.x + dp(1.0f), bp0.y, std::max(1.0f, bW - dp(2.0f)), bH}, hex(0xF4F4F5),
                                badgeTxt, bSz.x);
        }

        const ImVec2 dotC = snapPt(dotR.center());
        if (item.status_kind == 1) {
            dl->AddCircleFilled(dotC, dp(6.0f), t.accentSoft, 16);
        }
        dl->AddCircleFilled(dotC, dp(3.5f), dotCol, 16);

        const ImU32 restBorder = motion::mix(t.outline, t.outlineStrong, cardHovT);
        const ImU32 cardBorder = motion::mix(restBorder, t.ink, cardActT);
        dl->AddRect(dc0, dc1, cardBorder, rMd, 0, hairlinePx());
        ctl::detail::focusRing(dl, c0, c1, rMd, focused);

        if (!modal) {
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 savedPos = ImGui::GetIO().MousePos;
            if (!inStripClip) ImGui::GetIO().MousePos = ImVec2(-1.0e6f, -1.0e6f);
            rmClicked = ctl::iconAction(dl, ImGui::GetID("##film_rm"), rmR.p0(), rmR.w, "x",
                                        tr(Key::DockRemoveImage), sansFont, dp(12.5f), rSm, !isRunning, false);
            if (!inStripClip) ImGui::GetIO().MousePos = savedPos;
            ImGui::PopID();
        }

        if (rmClicked) {
            app.removeInput(item.path);
        } else if (clicked && !isActive) {
            app.setActiveInput(static_cast<int>(i));
        }
    }

    // Inline dashed .q-add tile
    {
        const flex::Rect addTileR{snapPx(stripR.x - state.scroll + static_cast<float>(nInputs) * stride),
                                  cardY, kAddTileW, kCardH};
        const ImVec2 a0 = addTileR.p0();
        const ImVec2 a1 = addTileR.p1();
        if (a1.x >= stripR.x && a0.x <= stripR.right()) {
            const bool inStripClip = ctl::mouseIn(stripR.p0(), stripR.p1());
            bool addHov = false;
            bool addHeld = false;
            bool addClicked = false;
            bool addFocused = false;
            if (!modal) {
                ImGui::SetCursorScreenPos(a0);
                addClicked = ImGui::InvisibleButton("##dock_add_tile", addTileR.size()) && inStripClip;
                addHov = !isRunning && inStripClip && ImGui::IsItemHovered();
                addHeld = !isRunning && inStripClip && ImGui::IsItemActive();
                addFocused = !isRunning && ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
                ctl::hoverCursor(addHov);
                if (!isRunning) {
                    ctl::tooltip(dl, ImGui::GetID("##dock_add_tip"), a0, a1, tr(Key::DockAddImage), sansFont, addHov, false);
                }
            }
            const float hovT = motion::hoverFactor(ImGui::GetID("##dock_add_hov"), addHov);
            const float press = motion::pressScale(ImGui::GetID("##dock_add_press"), addHeld, motion::PRESS_SCALE);
            ImVec2 qa0 = a0, qa1 = a1;
            ctl::detail::scaled(a0, a1, press, qa0, qa1);
            const float liftT = addHeld ? 1.0f : hovT;
            if (!isRunning && liftT > 0.01f) {
                dl->AddRectFilled(qa0, qa1, withAlpha(dark ? t.high : t.container, liftT), rMd);
            }
            const ImU32 dashCol = isRunning ? t.outline : motion::mix(t.outlineStrong, t.ink, liftT * 0.65f);
            const ImU32 iconCol = isRunning ? t.faint : motion::mix(t.mute, t.ink, liftT);
            drawDashedRoundedRect(dl, qa0, qa1, rMd, dashCol, hairlinePx(), dp(5.0f), dp(3.0f));
            drawIcon(dl, "plus", ImVec2((qa0.x + qa1.x) * 0.5f, (qa0.y + qa1.y) * 0.5f), dp(16.0f), iconCol);
            ctl::detail::focusRing(dl, a0, a1, rMd, addFocused);
            if (addClicked && !isRunning) {
                SDL_ShowOpenFileDialog(onFileDialog, dlgFiles, window, nullptr, 0, nullptr, true);
            }
        }
    }

    // Subtle 14dp horizontal fade gradients into t.panelBg when filmstrip overflows
    {
        const ImU32 fadeOpaque = t.panelBg;
        const ImU32 fadeClear = withAlpha(t.panelBg, 0.0f);
        const float fadeW = std::min(dp(14.0f), stripR.w * 0.25f);
        if (fadeW > 1.0f) {
            if (state.scroll > 1.0f) {
                dl->AddRectFilledMultiColor(
                    snapPt(stripR.x, stripR.y),
                    snapPt(stripR.x + fadeW, stripR.bottom()),
                    fadeOpaque, fadeClear, fadeClear, fadeOpaque);
            }
            if (state.scroll < maxDockScroll - 1.0f) {
                dl->AddRectFilledMultiColor(
                    snapPt(stripR.right() - fadeW, stripR.y),
                    snapPt(stripR.right(), stripR.bottom()),
                    fadeClear, fadeOpaque, fadeOpaque, fadeClear);
            }
        }
    }

    dl->PopClipRect();
}

} // namespace wb
} // namespace upix::views::detail
