// ui/controls/buttons.hpp — Geist action buttons: ghost, chip, primary CTA,
// secondary, quiet, icon-only, and two-step destructive confirm buttons.
#pragma once

#include "ui/controls/chips.hpp"
#include "ui/controls/surfaces.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>

namespace upix::ui::ctl {

namespace detail {

struct ConfirmState {
    bool armed = false;
    float remainingSec = 0.0f;
};

inline std::unordered_map<ImGuiID, ConfirmState>& confirmStore() {
    static std::unordered_map<ImGuiID, ConfirmState> store;
    return store;
}

} // namespace detail

inline bool isConfirmArmed(ImGuiID id) {
    const auto& store = detail::confirmStore();
    const auto it = store.find(id);
    return it != store.end() && it->second.armed;
}

inline void disarmConfirm(ImGuiID id) {
    auto& store = detail::confirmStore();
    const auto it = store.find(id);
    if (it != store.end()) {
        it->second.armed = false;
        it->second.remainingSec = 0.0f;
    }
}

// ---------------------------------------------------------------------------
// Quiet ghost chip (h24, px8, radius 6): no fill until hover (container),
// muted 11px label. Press spring 0.97. Disabled: faint text, no press.
// ---------------------------------------------------------------------------
inline bool ghostButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                        ImVec2 p0, float alignW = 0.0f, bool enabled = true) {
    const auto& t = geist::tokens();
    const char* safeLabel = label ? label : "";
    const float fs = dp(geom::LABEL);
    const float r = dp(geist::radius::MD);
    const ImVec2 ts = calcText(font, fs, safeLabel);
    p0 = snapPt(p0);

    static flex::Context ctx;
    flex::Layout fx(ctx);
    auto row = fx.row({
        .padding = flex::Edges::xy(dp(geom::GHOST_PX), 0.0f),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = (alignW > 0.0f) ? flex::Fixed(alignW) : flex::Auto(),
        .height = flex::Fixed(dp(geom::GHOST_H)),
    });
    const flex::Slot lblSlot = row.slot(flex::Shrink(std::ceil(ts.x), 1.0f).min(0.0f), flex::Fixed(ts.y));
    const flex::Rect box = fx.solveAuto(p0);
    const flex::Rect lr = fx.rect(lblSlot);

    const detail::Hit h = detail::hit(id, box.p0(), box.p1(), enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 5), enabled && h.hovered);
    const float press = motion::pressScale(id, h.held, motion::PRESS_SCALE);
    ImVec2 q0, q1;
    detail::scaled(box.p0(), box.p1(), enabled ? press : 1.0f, q0, q1);
    if (dl) {
        if (enabled && (h.held || hovT > 0.01f)) {
            hoverWashAlpha(dl, q0, q1, r, h.held ? 1.0f : hovT, h.held ? 0.13f : 0.09f);
        }
        const ImU32 ink = enabled ? motion::mix(t.mute, t.ink, h.held ? 1.0f : hovT) : t.faint;
        if (ts.x > lr.w) {
            const std::string fitted = fitTextEllipsis(font, fs, safeLabel, lr.w);
            drawTextCentered(dl, font, fs, q0, q1, ink, fitted.c_str());
        } else {
            drawTextCentered(dl, font, fs, q0, q1, ink, safeLabel);
        }
        detail::focusRing(dl, box.p0(), box.p1(), r, h.focused);
    }
    return h.clicked;
}

// Chip button (h24, px8, radius 6): container fill + hairline, 11px ink.
// Hover eases toward `high`. Press spring 0.97.
inline bool chipButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                       ImVec2 p0, float alignW = 0.0f, bool enabled = true) {
    const auto& t = geist::tokens();
    const char* safeLabel = label ? label : "";
    const float fs = dp(geom::LABEL);
    const float r = dp(geist::radius::MD);
    const ImVec2 ts = calcText(font, fs, safeLabel);
    p0 = snapPt(p0);

    static flex::Context ctx;
    flex::Layout fx(ctx);
    auto row = fx.row({
        .padding = flex::Edges::xy(dp(geom::GHOST_PX), 0.0f),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = (alignW > 0.0f) ? flex::Fixed(alignW) : flex::Auto(),
        .height = flex::Fixed(dp(geom::GHOST_H)),
    });
    const flex::Slot lblSlot = row.slot(flex::Shrink(std::ceil(ts.x), 1.0f).min(0.0f), flex::Fixed(ts.y));
    const flex::Rect box = fx.solveAuto(p0);
    const flex::Rect lr = fx.rect(lblSlot);

    const detail::Hit h = detail::hit(id, box.p0(), box.p1(), enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 5), enabled && h.hovered);
    const float press = motion::pressScale(detail::salt(id, 1), h.held, motion::PRESS_SCALE);
    ImVec2 q0, q1;
    detail::scaled(box.p0(), box.p1(), enabled ? press : 1.0f, q0, q1);
    if (dl) {
        if (!enabled) {
            finish(dl, q0, q1, Finish::Raised, r);
            dl->AddRect(q0, q1, t.outline, r, 0, hairlinePx());
        } else {
            const ImU32 activeBg = (geist::mode() == geist::Mode::Dark) ? t.highest : t.high;
            const ImU32 bg = h.held ? activeBg : motion::mix(t.container, t.high, hovT);
            dl->AddRectFilled(q0, q1, bg, r);
            dl->AddRect(q0, q1, motion::mix(t.outline, t.outlineStrong, h.held ? 1.0f : hovT), r, 0, hairlinePx());
        }
        const ImU32 ink = enabled ? t.ink : t.mute;
        if (ts.x > lr.w) {
            const std::string fitted = fitTextEllipsis(font, fs, safeLabel, lr.w);
            drawTextCentered(dl, font, fs, q0, q1, ink, fitted.c_str());
        } else {
            drawTextCentered(dl, font, fs, q0, q1, ink, safeLabel);
        }
        detail::focusRing(dl, box.p0(), box.p1(), r, h.focused);
    }
    return h.clicked;
}

// Main CTA. Solid ink, NO scale (§2.2) — PRESS spring sinks 1 physical pixel
// and the fill steps Primary → PrimaryHover → PrimaryPress. Disabled: flat
// ctaDisabledBg + 1px outline (NO shadow), ctaDisabledFg label, no press.
inline bool primaryCta(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                       ImVec2 p0, ImVec2 p1, bool enabled = true, const char* icon = nullptr) {
    const auto& t = geist::tokens();
    const float r = dp(geist::radius::MD);
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    const detail::Hit h = detail::hit(id, p0, p1, enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 5), enabled && h.hovered);
    const float sinkT = motion::springTo(detail::salt(id, 2), (enabled && h.held) ? 1.0f : 0.0f, motion::PRESS, 0.0f);
    const float dy = snapPx(sinkT * dp(1.5f));
    ImVec2 q0(p0.x, p0.y + dy);
    ImVec2 q1(p1.x, p1.y + dy);
    if (dl) {
        if (!enabled) {
            dl->AddRectFilled(q0, q1, t.ctaDisabledBg, r);
            dl->AddRect(q0, q1, t.outline, r, 0, hairlinePx());
        } else {
            if (sinkT < 0.85f) {
                finish(dl, q0, q1, Finish::Primary, r);
            }
            const ImU32 hoverFill = motion::mix(t.ink, t.inkHover, hovT);
            const ImU32 finalFill = motion::mix(hoverFill, t.inkPress, std::clamp(sinkT, 0.0f, 1.0f));
            dl->AddRectFilled(q0, q1, finalFill, r);
        }
        const ImU32 ink = enabled ? t.onInk : t.ctaDisabledFg;
        drawIconLabelCentered(dl, q0, q1, font, dp(geist::type::BODY), icon, dp(15.0f), dp(8.0f), ink, label);
        detail::focusRing(dl, p0, p1, r, h.focused);
    }
    return h.clicked;
}

inline bool primaryButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                          ImVec2 p0, ImVec2 p1, bool enabled = true, const char* icon = nullptr) {
    return primaryCta(dl, id, label, font, p0, p1, enabled, icon);
}

// Secondary / destructive action button (flat hairline surface, NO drop shadow, press scale 0.97).
// When destructive=true: borderless t.dangerBg + t.error text (hover t.dangerBgHover + t.errorHover, press t.dangerBgPress).
inline bool secondaryButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                            ImVec2 p0, ImVec2 p1, const char* icon = nullptr,
                            bool enabled = true, bool destructive = false,
                            float fontSize = dp(geist::type::BODY)) {
    const auto& t = geist::tokens();
    const float r = dp(geist::radius::MD);
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    const detail::Hit h = detail::hit(id, p0, p1, enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 8), enabled && h.hovered);
    const float press = motion::pressScale(detail::salt(id, 7), h.held, motion::PRESS_SCALE);
    ImVec2 q0, q1;
    detail::scaled(p0, p1, enabled ? press : 1.0f, q0, q1);

    if (dl) {
        ImU32 ink = t.ink;
        if (destructive) {
            if (!enabled) {
                dl->AddRectFilled(q0, q1, t.ctaDisabledBg, r);
                dl->AddRect(q0, q1, t.outline, r, 0, hairlinePx());
                ink = t.faint;
            } else {
                const ImU32 bg = h.held ? t.dangerBgPress : motion::mix(t.dangerBg, t.dangerBgHover, hovT);
                dl->AddRectFilled(q0, q1, bg, r);
                ink = motion::mix(t.error, t.errorHover, h.held ? 1.0f : hovT);
            }
        } else {
            detail::drawRaisedFace(dl, q0, q1, r, enabled, hovT, true, h.held);
            ink = enabled ? t.ink : t.faint;
        }

        drawIconLabelCentered(dl, q0, q1, font, fontSize, icon, dp(14.0f), dp(8.0f), ink, label);
        detail::focusRing(dl, p0, p1, r, h.focused);
    }
    return h.clicked;
}

// Quiet text/icon button: transparent & borderless at rest.
// When destructive=true: t.error text at rest, t.dangerBgHover + t.errorHover on hover, t.dangerBgPress on press.
inline bool quietButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                        ImVec2 p0, ImVec2 p1, const char* icon = nullptr,
                        bool enabled = true, bool destructive = false,
                        float fontSize = dp(geist::type::BODY_SMALL)) {
    const auto& t = geist::tokens();
    const float r = dp(geist::radius::MD);
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    const detail::Hit h = detail::hit(id, p0, p1, enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 5), enabled && h.hovered);
    const float press = motion::pressScale(detail::salt(id, 7), h.held, motion::PRESS_SCALE);
    ImVec2 q0, q1;
    detail::scaled(p0, p1, enabled ? press : 1.0f, q0, q1);

    if (dl) {
        if (enabled) {
            if (destructive) {
                if (h.held) dl->AddRectFilled(q0, q1, t.dangerBgPress, r);
                else if (hovT > 0.01f) dl->AddRectFilled(q0, q1, upix::ui::withAlpha(t.dangerBgHover, hovT), r);
            } else if (h.held || hovT > 0.01f) {
                hoverWashAlpha(dl, q0, q1, r, h.held ? 1.0f : hovT, h.held ? 0.13f : 0.09f);
            }
        }

        const ImU32 ink = !enabled
            ? t.faint
            : (destructive
                ? motion::mix(t.error, t.errorHover, h.held ? 1.0f : hovT)
                : motion::mix(t.body, t.ink, h.held ? 1.0f : hovT));

        drawIconLabelCentered(dl, q0, q1, font, fontSize, icon, dp(14.0f), dp(6.0f), ink, label ? label : "");
        detail::focusRing(dl, p0, p1, r, h.focused);
    }
    return h.clicked;
}

inline bool dangerQuietButton(ImDrawList* dl, ImGuiID id, const char* label, ImFont* font,
                              ImVec2 p0, ImVec2 p1, const char* icon = nullptr,
                              bool enabled = true, float fontSize = dp(geist::type::BODY_SMALL)) {
    return quietButton(dl, id, label, font, p0, p1, icon, enabled, true, fontSize);
}

// Pure-icon control. Default borderless (.icon-btn): transparent at rest,
// t.container on hover. Pass bordered=true for Raised face + hairline.
// Press spring 0.94, tooltip from `tip` (500ms / focus immediate / Esc).
inline bool iconAction(ImDrawList* dl, ImGuiID id, ImVec2 p0, float box, const char* icon,
                       const char* tip, ImFont* font, float iconPx = dp(geom::ICON),
                       float radius = dp(geist::radius::MD), bool enabled = true,
                       bool bordered = false, bool destructive = false) {
    p0 = snapPt(p0);
    const ImVec2 p1 = snapPt(p0.x + box, p0.y + box);
    const detail::Hit h = detail::hit(id, p0, p1, enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 5), enabled && h.hovered);
    const float press = motion::pressScale(detail::salt(id, 3), h.held, motion::PRESS_SCALE_ICON);
    ImVec2 q0, q1;
    detail::scaled(p0, p1, enabled ? press : 1.0f, q0, q1);
    const auto& t = geist::tokens();

    static flex::Context ctx;
    flex::Layout fx(ctx);
    auto row = fx.row({
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    const flex::Slot iconSlot = row.slot(flex::Fixed(iconPx), flex::Fixed(iconPx));
    fx.solve(flex::Rect{q0.x, q0.y, std::max(0.0f, q1.x - q0.x), std::max(0.0f, q1.y - q0.y)});

    if (dl) {
        if (bordered) {
            detail::drawRaisedFace(dl, q0, q1, radius, enabled, hovT, false, h.held);
        } else if (enabled && (h.held || hovT > 0.01f)) {
            if (destructive) {
                dl->AddRectFilled(q0, q1,
                                  h.held ? t.dangerBgPress : detail::withAlpha(t.dangerBgHover, hovT),
                                  radius);
            } else {
                hoverWashAlpha(dl, q0, q1, radius, h.held ? 1.0f : hovT, h.held ? 0.14f : 0.09f);
            }
        }
        const ImU32 hoverInk = destructive ? (h.held ? t.errorHover : t.error) : t.ink;
        const ImU32 ink = enabled ? motion::mix(t.mute, hoverInk, h.held ? 1.0f : hovT) : t.faint;
        drawIcon(dl, icon, fx.rect(iconSlot).center(), iconPx, ink);
        detail::focusRing(dl, p0, p1, radius, h.focused);
    }
    if (enabled) tooltip(dl, detail::salt(id, 4), p0, p1, tip, font, h.hovered, h.focused);
    return h.clicked;
}

inline bool iconButton(ImDrawList* dl, ImGuiID id, ImVec2 p0, float box, const char* icon,
                       const char* tip, ImFont* font, float iconPx = dp(geom::ICON),
                       float radius = dp(geist::radius::MD), bool enabled = true,
                       bool bordered = false) {
    return iconAction(dl, id, p0, box, icon, tip, font, iconPx, radius, enabled, bordered);
}

// Two-step inline confirmation for destructive actions.
// Click 1 arms the control; click 2 fires and returns true. Clicking outside,
// pressing Esc, or waiting `disarmSeconds` disarms automatically.
// Pass `restLabel = nullptr` with an `icon` for an `.icon-btn` that expands into
// a danger pill when armed. Default `quietRest = true, destructiveRest = true`
// renders transparent & borderless at rest with `t.error` text (`t.dangerBgHover`
// on hover) and borderless `t.dangerBg` + `t.error` pill when armed.
inline bool confirmButton(ImDrawList* dl, ImGuiID id, const char* restLabel, const char* confirmLabel,
                          ImFont* font, ImVec2 p0, ImVec2 p1, bool enabled = true,
                          const char* icon = nullptr, const char* tip = nullptr,
                          float iconPx = dp(14.0f), float disarmSeconds = 3.0f,
                          bool quietRest = true, bool destructiveRest = true) {
    const auto& t = geist::tokens();
    const float r = dp(geist::radius::MD);
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    auto& st = detail::confirmStore()[id];

    if (!enabled) {
        st.armed = false;
        st.remainingSec = 0.0f;
    } else if (st.armed) {
        const float dt = ImGui::GetCurrentContext() ? ImGui::GetIO().DeltaTime : 0.0f;
        st.remainingSec -= dt;
        if (st.remainingSec <= 0.0f || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            st.armed = false;
            st.remainingSec = 0.0f;
        }
    }

    const char* armText = (confirmLabel && confirmLabel[0])
        ? confirmLabel
        : upix::i18n::tr(upix::i18n::Key::CommonConfirmQ);
    ImVec2 r0 = p0;
    ImVec2 r1 = p1;
    const bool iconOnlyRest = (!restLabel || !restLabel[0]) && icon && icon[0];
    const float restW = p1.x - p0.x;
    float targetArmW = restW;
    if (st.armed && iconOnlyRest) {
        const ImVec2 armTs = calcText(font, smallFs, armText);
        static flex::Context armCtx;
        flex::Layout armFx(armCtx);
        auto armRow = armFx.row({
            .padding = flex::Edges::xy(dp(8.0f), 0.0f),
            .justify = flex::Justify::Center,
            .align = flex::Align::Center,
        });
        armRow.slot(flex::Fixed(std::ceil(armTs.x)), flex::Fixed(armTs.y));
        const flex::Rect armBox = armFx.solveAuto(p0);
        if (armBox.w > restW) {
            targetArmW = armBox.w;
            r0.x = snapPx(p1.x - targetArmW);
        }
    }

    if (st.armed && !mouseIn(r0, r1) &&
        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        st.armed = false;
        st.remainingSec = 0.0f;
        r0 = p0;
        r1 = p1;
        targetArmW = restW;
    }

    const detail::Hit h = detail::hit(id, r0, r1, enabled);
    const float hovT = motion::hoverFactor(detail::salt(id, 6), enabled && h.hovered);
    const float armT = motion::springTo(detail::salt(id, 11), st.armed ? 1.0f : 0.0f,
                                        motion::fitted(110.0f, 0.86f), st.armed ? 1.0f : 0.0f);
    const float drawW = iconOnlyRest
        ? motion::springTo(detail::salt(id, 12), targetArmW, motion::fitted(115.0f, 0.86f), targetArmW)
        : restW;
    const ImVec2 drawR0(iconOnlyRest ? snapPx(p1.x - std::max(restW, drawW)) : r0.x, r0.y);
    const float press = motion::pressScale(detail::salt(id, 7), h.held,
                                           (iconOnlyRest && !st.armed) ? motion::PRESS_SCALE_ICON : motion::PRESS_SCALE);
    ImVec2 q0, q1;
    detail::scaled(drawR0, r1, enabled ? press : 1.0f, q0, q1);

    if (dl) {
        if (st.armed || (iconOnlyRest && armT > 0.05f)) {
            const float aMix = std::clamp(armT, 0.0f, 1.0f);
            const ImU32 bgBase = h.held ? t.dangerBgPress : motion::mix(t.dangerBg, t.dangerBgHover, hovT);
            const ImU32 bg = withAlpha(bgBase, aMix * static_cast<float>((bgBase >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f);
            const ImU32 fg = motion::mix(t.mute, motion::mix(t.error, t.errorHover, h.held ? 1.0f : hovT), aMix);
            if ((bg >> IM_COL32_A_SHIFT) > 0) dl->AddRectFilled(q0, q1, bg, r);
            if (st.armed || aMix > 0.35f) {
                const float fs = iconOnlyRest ? smallFs : bodyFs;
                drawIconLabelCentered(dl, q0, q1, font, fs, nullptr, 0.0f, 0.0f, withAlpha(fg, aMix), armText);
            } else if (iconOnlyRest) {
                drawIconLabelCentered(dl, q0, q1, font, smallFs, icon, iconPx, 0.0f,
                                      withAlpha(t.mute, 1.0f - aMix), "");
            }
        } else if (iconOnlyRest) {
            if (enabled) {
                if (h.held) dl->AddRectFilled(q0, q1, t.dangerBgPress, r);
                else if (hovT > 0.01f) dl->AddRectFilled(q0, q1, upix::ui::withAlpha(t.dangerBgHover, hovT), r);
            }
            const ImU32 ink = enabled ? motion::mix(t.mute, t.error, h.held ? 1.0f : hovT) : upix::ui::withAlpha(t.faint, 0.55f);
            drawIconLabelCentered(dl, q0, q1, font, smallFs, icon, iconPx, 0.0f, ink, "");
        } else if (quietRest) {
            if (enabled) {
                if (destructiveRest) {
                    if (h.held) dl->AddRectFilled(q0, q1, t.dangerBgPress, r);
                    else if (hovT > 0.01f) dl->AddRectFilled(q0, q1, upix::ui::withAlpha(t.dangerBgHover, hovT), r);
                } else if (h.held || hovT > 0.01f) {
                    hoverWashAlpha(dl, q0, q1, r, h.held ? 1.0f : hovT, h.held ? 0.13f : 0.09f);
                }
            }
            const ImU32 ink = !enabled
                ? t.faint
                : (destructiveRest
                    ? motion::mix(t.error, t.errorHover, h.held ? 1.0f : hovT)
                    : motion::mix(t.body, t.ink, h.held ? 1.0f : hovT));
            drawIconLabelCentered(dl, q0, q1, font, smallFs, icon, iconPx, dp(6.0f),
                                  ink, restLabel ? restLabel : "");
        } else {
            detail::drawRaisedFace(dl, q0, q1, r, enabled, hovT, true, h.held);
            const ImU32 ink = enabled ? motion::mix(t.body, t.ink, hovT) : t.faint;
            drawIconLabelCentered(dl, q0, q1, font, bodyFs, icon, iconPx, dp(6.0f),
                                  ink, restLabel ? restLabel : "");
        }
        detail::focusRing(dl, r0, r1, r, h.focused);
    }

    if (!st.armed && iconOnlyRest && enabled && tip && tip[0]) {
        tooltip(dl, detail::salt(id, 4), r0, r1, tip, font, h.hovered, h.focused);
    }

    if (h.clicked && enabled) {
        if (!st.armed) {
            st.armed = true;
            st.remainingSec = disarmSeconds;
            return false;
        }
        st.armed = false;
        st.remainingSec = 0.0f;
        return true;
    }
    return false;
}

} // namespace upix::ui::ctl
