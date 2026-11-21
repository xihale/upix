// ui/controls/primitives.hpp — Low-level drawing, optical text alignment,
// geometry tokens, hit testing, hover washes, hairlines, and motion springs.
#pragma once

#include "i18n.hpp"
#include "ui/flex.hpp"
#include "ui/geist.hpp"
#include "ui/icons.hpp"
#include "ui/motion.hpp"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace upix::ui {

inline void drawBox(ImDrawList* dl, ImVec2 p0, ImVec2 p1, ImU32 fill, ImU32 border,
                    float radius = dp(8.0f), ImDrawFlags flags = 0) {
    if (!dl) return;
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    if ((fill >> IM_COL32_A_SHIFT) > 0) {
        dl->AddRectFilled(p0, p1, fill, radius, flags);
    }
    if ((border >> IM_COL32_A_SHIFT) > 0) {
        dl->AddRect(p0, p1, border, radius, flags, hairlinePx());
    }
}

inline void drawRegistrationMarks(ImDrawList* dl, ImVec2 boxMin, ImVec2 boxMax,
                                  float inset, float armLen, float thickness, ImU32 color) {
    if (!dl) return;
    boxMin = snapPt(boxMin);
    boxMax = snapPt(boxMax);
    inset = snapPx(inset);
    armLen = snapPx(armLen);
    thickness = std::max(hairlinePx(), snapPx(thickness));
    dl->AddRectFilled(ImVec2(boxMin.x + inset, boxMin.y + inset),
                      ImVec2(boxMin.x + inset + armLen, boxMin.y + inset + thickness), color);
    dl->AddRectFilled(ImVec2(boxMin.x + inset, boxMin.y + inset),
                      ImVec2(boxMin.x + inset + thickness, boxMin.y + inset + armLen), color);
    dl->AddRectFilled(ImVec2(boxMax.x - inset - armLen, boxMin.y + inset),
                      ImVec2(boxMax.x - inset, boxMin.y + inset + thickness), color);
    dl->AddRectFilled(ImVec2(boxMax.x - inset - thickness, boxMin.y + inset),
                      ImVec2(boxMax.x - inset, boxMin.y + inset + armLen), color);
    dl->AddRectFilled(ImVec2(boxMin.x + inset, boxMax.y - inset - thickness),
                      ImVec2(boxMin.x + inset + armLen, boxMax.y - inset), color);
    dl->AddRectFilled(ImVec2(boxMin.x + inset, boxMax.y - inset - armLen),
                      ImVec2(boxMin.x + inset + thickness, boxMax.y - inset), color);
    dl->AddRectFilled(ImVec2(boxMax.x - inset - armLen, boxMax.y - inset - thickness),
                      ImVec2(boxMax.x - inset, boxMax.y - inset), color);
    dl->AddRectFilled(ImVec2(boxMax.x - inset - thickness, boxMax.y - inset - armLen),
                      ImVec2(boxMax.x - inset, boxMax.y - inset), color);
}

inline ImVec2 calcText(ImFont* font, float size, const char* text) {
    size = snapFontPx(size);
    if (!font || size <= 0.0f || !text) return ImVec2(0, 0);
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
}

inline unsigned int decodeUtf8(const char*& p) {
    if (!p || !*p) return 0;
    const unsigned char c0 = static_cast<unsigned char>(*p++);
    if (c0 < 0x80u) return c0;
    unsigned int cp = 0;
    int extra = 0;
    if ((c0 & 0xE0u) == 0xC0u) { cp = c0 & 0x1Fu; extra = 1; }
    else if ((c0 & 0xF0u) == 0xE0u) { cp = c0 & 0x0Fu; extra = 2; }
    else if ((c0 & 0xF8u) == 0xF0u) { cp = c0 & 0x07u; extra = 3; }
    else return 0xFFFDu;
    for (int i = 0; i < extra; ++i) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if ((c & 0xC0u) != 0x80u) return 0xFFFDu;
        ++p;
        cp = (cp << 6) | (c & 0x3Fu);
    }
    return cp;
}

// Distance from DrawText origin.y to the optical vertical center of `text` at `size`.
// Uses baked glyph ink bounds [Y0..Y1] so Latin caps, digits, and CJK full-width glyphs center
// identically inside pills, chips, buttons, and mixed-font flex rows.
inline float textOpticalMidOffset(ImFont* font, float size, const char* text) {
    size = snapFontPx(size);
    if (!font || size <= 0.0f || !font->IsLoaded()) return size * 0.5f;
    return detail::textOpticalMidWithBaked(font->GetFontBaked(size), size, text);
}

inline float drawTextPosYCentered(ImFont* font, float size, float rectMinY, float rectMaxY, const char* text) {
    size = snapFontPx(size);
    ImFontBaked* baked = (font && size > 0.0f && font->IsLoaded()) ? font->GetFontBaked(size) : nullptr;
    const float mid = baked ? detail::textOpticalMidWithBaked(baked, size, text) : (size * 0.5f);
    const float rawY = (rectMinY + rectMaxY) * 0.5f - mid;
    return snapTextPtWithBaked(baked, ImVec2(0.0f, rawY)).y;
}

namespace detail {
inline void drawTrackedText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos,
                            ImU32 col, const char* text, float trackingPx) {
    size = snapFontPx(size);
    if (!dl || !font || size <= 0.0f || !text || !text[0] || (col & IM_COL32_A_MASK) == 0) return;
    const ImVec2 aligned = snapTextPt(font, size, pos);
    if (std::fabs(trackingPx) < 0.01f) {
        dl->AddText(font, size, aligned, col, text);
        return;
    }
    float x = aligned.x;
    const float y = aligned.y;
    const char* p = text;
    while (*p) {
        const char* prev = p;
        (void)decodeUtf8(p);
        dl->AddText(font, size, ImVec2(snapPx(x), y), col, prev, p);
        x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, prev, p).x + trackingPx;
    }
}
} // namespace detail

inline void drawText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* text) {
    size = snapFontPx(size);
    if (!dl || !font || size <= 0.0f || !text || !text[0]) return;
    dl->AddText(font, size, snapTextPt(font, size, pos), col, text);
}

inline void drawTextCenteredY(ImDrawList* dl, ImFont* font, float size,
                              float x, float rectMinY, float rectMaxY, ImU32 col, const char* text) {
    size = snapFontPx(size);
    if (!dl || !font || size <= 0.0f || !text || !text[0]) return;
    ImFontBaked* baked = font->IsLoaded() ? font->GetFontBaked(size) : nullptr;
    const float mid = baked ? detail::textOpticalMidWithBaked(baked, size, text) : (size * 0.5f);
    const float rawY = (rectMinY + rectMaxY) * 0.5f - mid;
    const ImVec2 pos = snapTextPtWithBaked(baked, ImVec2(x, rawY));
    dl->AddText(font, size, pos, col, text);
}

inline void drawTextCentered(ImDrawList* dl, ImFont* font, float size,
                             ImVec2 rectMin, ImVec2 rectMax, ImU32 col, const char* text) {
    size = snapFontPx(size);
    if (!dl || !font || size <= 0.0f || !text || !text[0]) return;
    const ImVec2 sz = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    ImFontBaked* baked = font->IsLoaded() ? font->GetFontBaked(size) : nullptr;
    const float mid = baked ? detail::textOpticalMidWithBaked(baked, size, text) : (size * 0.5f);
    const float rawY = (rectMin.y + rectMax.y) * 0.5f - mid;
    const ImVec2 pos = snapTextPtWithBaked(baked, ImVec2(rectMin.x + (rectMax.x - rectMin.x - sz.x) * 0.5f, rawY));
    dl->AddText(font, size, pos, col, text);
}

// Clip text gracefully with "..." when width exceeds `maxWidth`.
inline std::string fitTextEllipsis(ImFont* font, float size, const char* text, float maxWidth) {
    if (!text || !text[0]) return {};
    size = snapFontPx(size);
    if (!font || size <= 0.0f || maxWidth <= dp(8.0f)) return std::string(text);
    if (font->CalcTextSizeA(size, FLT_MAX, 0.0f, text).x <= maxWidth + 0.5f) return std::string(text);
    const float dotsW = font->CalcTextSizeA(size, FLT_MAX, 0.0f, "...").x;
    if (dotsW >= maxWidth) return "...";
    const float budget = maxWidth - dotsW;
    ImFontBaked* baked = font->IsLoaded() ? font->GetFontBaked(size) : nullptr;
    if (baked) {
        const float scale = (baked->Size > 0.0f) ? (size / baked->Size) : 1.0f;
        const char* p = text;
        const char* cut = text;
        float accW = 0.0f;
        while (*p) {
            const unsigned int cp = decodeUtf8(p);
            const ImFontGlyph* g = baked->FindGlyphNoFallback(static_cast<ImWchar>(cp));
            if (!g) g = baked->FindGlyph(static_cast<ImWchar>(cp));
            const float adv = g ? (g->AdvanceX * scale) : 0.0f;
            if (accW + adv > budget + 0.01f) break;
            accW += adv;
            cut = p;
        }
        std::string out;
        out.reserve(static_cast<size_t>(cut - text) + 3);
        out.append(text, static_cast<size_t>(cut - text));
        out.append("...");
        // Guard against subtle rounding differences between glyph advance sum and CalcTextSizeA
        while (out.size() > 3 && font->CalcTextSizeA(size, FLT_MAX, 0.0f, out.c_str()).x > maxWidth) {
            out.erase(out.size() - 3);
            while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) {
                out.pop_back();
            }
            if (!out.empty()) out.pop_back();
            out.append("...");
        }
        return out;
    }
    std::string s(text);
    while (!s.empty()) {
        while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) {
            s.pop_back();
        }
        if (!s.empty()) s.pop_back();
        if (s.empty()) break;
        s.append("...");
        if (font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).x <= maxWidth) return s;
        s.resize(s.size() - 3);
    }
    return "...";
}

inline void ellipsisText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos,
                         float maxWidth, ImU32 col, const char* text) {
    if (!dl || !font || !text || !text[0]) return;
    const float fs = snapFontPx(size);
    if (fs <= 0.0f) return;
    if (maxWidth <= dp(8.0f) || font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text).x <= maxWidth + 0.5f) {
        drawText(dl, font, fs, pos, col, text);
        return;
    }
    std::string fitted = fitTextEllipsis(font, fs, text, maxWidth);
    drawText(dl, font, fs, pos, col, fitted.c_str());
}

inline void ellipsisTextCentered(ImDrawList* dl, ImFont* font, float size,
                                 float x, float rectMinY, float rectMaxY,
                                 float maxWidth, ImU32 col, const char* text) {
    if (!dl || !font || !text || !text[0]) return;
    const float fs = snapFontPx(size);
    if (fs <= 0.0f) return;
    if (maxWidth <= dp(8.0f) || font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text).x <= maxWidth + 0.5f) {
        drawTextCenteredY(dl, font, fs, x, rectMinY, rectMaxY, col, text);
        return;
    }
    std::string fitted = fitTextEllipsis(font, fs, text, maxWidth);
    drawTextCenteredY(dl, font, fs, x, rectMinY, rectMaxY, col, fitted.c_str());
}

inline void drawIconLabelCentered(ImDrawList* dl, ImVec2 q0, ImVec2 q1, ImFont* font, float fontSize,
                                  const char* icon, float iconSize, float gap, ImU32 col, const char* label) {
    const char* safeLabel = label ? label : "";
    const bool hasIcon = icon && icon[0] != '\0';
    const bool hasLabel = safeLabel[0] != '\0';
    if (!hasIcon && !hasLabel) return;

    const ImVec2 ts = hasLabel ? calcText(font, fontSize, safeLabel) : ImVec2(0.0f, 0.0f);
    const float availW = std::max(0.0f, q1.x - q0.x);
    const float needW = (hasIcon ? iconSize + (hasLabel ? gap : 0.0f) : 0.0f) + ts.x;
    const bool fitsFull = hasLabel && (availW + 0.5f >= needW);

    static flex::Context ctx;
    flex::Layout fx(ctx);
    auto row = fx.row({
        .gap = (hasIcon && hasLabel) ? gap : 0.0f,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    const flex::Slot iconSlot = row.slot(flex::Fixed(iconSize), flex::Fixed(iconSize),
                                         flex::AlignSelf::Center, {}, hasIcon);
    const flex::Slot textSlot = row.slot(flex::Shrink(ts.x, 1.0f).min(0.0f), flex::Fixed(ts.y),
                                         flex::AlignSelf::Center, {}, hasLabel);
    fx.solve(flex::Rect{q0.x, q0.y, availW, std::max(0.0f, q1.y - q0.y)}, false);

    if (fx.isVisible(iconSlot)) {
        drawIcon(dl, icon, fx.rect(iconSlot).center(), iconSize, col);
    }
    if (fx.isVisible(textSlot)) {
        const flex::Rect tr = fx.rect(textSlot);
        if (fitsFull) {
            drawTextCenteredY(dl, font, fontSize, tr.x, q0.y, q1.y, col, safeLabel);
        } else {
            ellipsisTextCentered(dl, font, fontSize, tr.x, q0.y, q1.y, tr.w, col, safeLabel);
        }
    }
}

inline bool hasNonAsciiUtf8(const char* s) {
    if (!s) return false;
    for (const char* p = s; *p; ++p) {
        if ((static_cast<unsigned char>(*p) & 0x80u) != 0) return true;
    }
    return false;
}

struct SegmentOption {
    const char* label;
    const char* value;
};

namespace ctl {

using upix::ui::hasNonAsciiUtf8;

// Geometry from ui.rs / web theme.css. Draw hairlines with hairlinePx(), not the literal 1.
namespace geom {
inline constexpr float GHOST_H = 28.0f;
inline constexpr float GHOST_PX = 10.0f;
inline constexpr float CHIP_R = 6.0f;
inline constexpr float LABEL = geist::type::LABEL;
inline constexpr float ROW_MIN_H = 52.0f;
inline constexpr float ROW_PX = 16.0f;
inline constexpr float ROW_PY = 10.0f;
inline constexpr float ROW_GAP = 12.0f;
inline constexpr float ROW_SUB = geist::type::BODY_SMALL;
inline constexpr float ICON = 20.0f;
inline constexpr float KBD_H = 26.0f;
inline constexpr float KBD_PX = 8.0f;
inline constexpr float KBD_R = 4.0f;
inline constexpr float TOGGLE_W = 32.0f;
inline constexpr float TOGGLE_H = 18.0f;
inline constexpr float TOGGLE_KNOB = 14.0f;
inline constexpr float TOGGLE_TRAVEL = 14.0f; // PLACE spring, px
inline constexpr float SEG_H = 42.0f;
inline constexpr float SEG_H_COMPACT = 38.0f;
inline constexpr float SEG_PAD = 4.0f;
inline constexpr float SEG_TRACK_R = 8.0f;
inline constexpr float SEG_PILL_R = 4.0f;
inline constexpr float SEG_DIV_H = 12.0f;
inline constexpr float TOPBAR_H = 52.0f;
inline constexpr float SLIDER_H = 18.0f;
inline constexpr float SLIDER_TRACK = 4.0f;
inline constexpr float SLIDER_KNOB = 14.0f;
inline constexpr float BTN_H = 36.0f;
inline constexpr float INPUT_H = 34.0f;
inline constexpr float CTA_H = 46.0f;
inline constexpr float PROGRESS_H = 4.0f;
inline constexpr float CARD_R = 12.0f;
inline constexpr float META_CHIP_H = 24.0f;
inline constexpr float HOVER_WASH = 0.08f;    // nav / rows (§2.1)
inline constexpr float SEG_WASH = 0.06f;      // segmented (§2.2)
inline constexpr float SNAP_FRAC = 0.022f;    // quality slider magnet
} // namespace geom

// Hover-target semantics for the cursor decision (§① one decision point).
enum class HitKind {
    click, // pressable geometry → hand cursor
    text,  // text entry → I-beam cursor
};

// The single cursor decision point of the control library: every mouse-cursor
// request in the app resolves here.
//   disabled → Arrow, expressed as no request (Arrow is ImGui's default and
//              inert controls never hover, so callers make no call)
//   locked   → NotAllowed, so the reason is visible
//   click    → Hand
//   text     → TextInput
inline ImGuiMouseCursor cursorFor(HitKind kind, bool enabled, bool locked) {
    if (!enabled) return ImGuiMouseCursor_Arrow;
    if (locked) return ImGuiMouseCursor_NotAllowed;
    return kind == HitKind::text ? ImGuiMouseCursor_TextInput : ImGuiMouseCursor_Hand;
}

// True while an ImGui popup layer is up (ui-layer dropdown menus open on
// ImGui popup windows). Content in the windows underneath goes inert so the
// open menu behaves as a layer instead of compositing with the page: no hover
// washes, no wheel scrolling, no click-through — including the click that
// dismisses the menu. Hits drawn inside the popup itself opt back in via
// detail::hit's allowWhileMenuOpen.
inline bool menuLayerActive() {
    return ImGui::GetCurrentContext() != nullptr &&
           ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
}

namespace detail {

inline ImU32 withAlpha(ImU32 c, float a) {
    return upix::ui::withAlpha(c, std::clamp(a, 0.0f, 1.0f));
}

inline ImU32 shade(bool white, float a) {
    return upix::ui::withAlpha(white ? IM_COL32_WHITE : IM_COL32_BLACK, std::clamp(a, 0.0f, 1.0f));
}

// Overlay wash: white on dark, black on light. `coverage` is 0..1 (0.08 = 8%).
inline ImU32 washOverlay(float coverage) {
    return shade(geist::mode() == geist::Mode::Dark, coverage);
}

inline ImGuiID salt(ImGuiID id, int n) {
    uint32_t x = static_cast<uint32_t>(id) + 0x9E3779B9u * static_cast<uint32_t>(n + 1);
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline void focusRing(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius, bool focused,
                      float offset = 0.0f, float thickness = dp(2.0f)) {
    (void)dl;
    (void)p0;
    (void)p1;
    (void)radius;
    (void)focused;
    (void)offset;
    (void)thickness;
}

inline void inputFocusHalo(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius,
                           bool focused, bool invalid = false) {
    if (!dl || !focused) return;
    const auto& t = geist::tokens();
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    const float outPad = dp(1.5f);
    const float borderTh = std::max(hairlinePx(), dp(1.5f));
    if (invalid) {
        dl->AddRect(ImVec2(p0.x - outPad, p0.y - outPad), ImVec2(p1.x + outPad, p1.y + outPad),
                    t.errorSoft, radius + outPad, 0, dp(3.0f));
        dl->AddRect(p0, p1, t.error, radius, 0, borderTh);
    } else {
        dl->AddRect(p0, p1, t.outlineStrong, radius, 0, borderTh);
    }
}

struct Hit {
    bool hovered = false;
    bool held = false;
    bool clicked = false;
    bool focused = false;
};

// Item-sized hit target so keyboard focus, hand cursor and click-release
// match ImGui buttons. `id` is mixed into the item id.
//
// Interaction states, in order of precedence:
//   enabled=false → inert, no cursor request (a plain disabled control)
//   locked=true   → inert, but the rect asks for the not-allowed cursor so
//                   the reason the control is unavailable is visible
//   otherwise     → hovered/held/clicked/focused, hover cursor for `kind`
// `locked` trails `allowWhileMenuOpen` so existing positional calls keep
// their meaning, and `kind` trails both (default click), so every existing
// call site keeps its exact behavior. The decision itself lives only in
// cursorFor().
inline Hit hit(ImGuiID id, ImVec2 p0, ImVec2 p1, bool enabled,
               bool allowWhileMenuOpen = false, bool locked = false,
               HitKind kind = HitKind::click) {
    if (!allowWhileMenuOpen && menuLayerActive()) return Hit{};
    Hit h;
    const ImVec2 sz(std::max(0.0f, p1.x - p0.x), std::max(0.0f, p1.y - p0.y));
    ImGui::SetCursorScreenPos(p0);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "##ctl%08x", static_cast<unsigned>(id));
    const bool interactive = enabled && !locked;
    if (!interactive) ImGui::BeginDisabled();
    const bool released = ImGui::InvisibleButton(buf, sz);
    if (!interactive) ImGui::EndDisabled();
    h.hovered = interactive && ImGui::IsItemHovered();
    h.held = interactive && ImGui::IsItemActive();
    h.clicked = interactive && released;
    h.focused = interactive && ImGui::IsItemFocused();
    if (h.hovered) ImGui::SetMouseCursor(cursorFor(kind, true, false));
    else if (enabled && locked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetMouseCursor(cursorFor(kind, true, true));
    }
    return h;
}

inline void scaled(ImVec2 p0, ImVec2 p1, float scale, ImVec2& o0, ImVec2& o1) {
    const ImVec2 c((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
    const float hx = (p1.x - p0.x) * 0.5f * scale;
    const float hy = (p1.y - p0.y) * 0.5f * scale;
    o0 = snapPt(c.x - hx, c.y - hy);
    o1 = snapPt(c.x + hx, c.y + hy);
}

inline const char* nextUtf8(const char* p) {
    if (!p || !*p) return p;
    const unsigned char c = static_cast<unsigned char>(*p++);
    if ((c & 0x80u) == 0) return p;
    int extra = 0;
    if ((c & 0xE0u) == 0xC0u) extra = 1;
    else if ((c & 0xF0u) == 0xE0u) extra = 2;
    else if ((c & 0xF8u) == 0xF0u) extra = 3;
    while (extra-- > 0 && *p && (static_cast<unsigned char>(*p) & 0xC0u) == 0x80u) ++p;
    return p;
}

inline void asciiUpperCopy(const char* src, char* dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < cap; ++i) {
        char c = src[i];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
        dst[i] = c;
    }
    dst[i] = '\0';
}

using upix::ui::detail::drawTrackedText;

} // namespace detail

inline bool mouseIn(ImVec2 p0, ImVec2 p1) {
    const ImVec2 m = ImGui::GetIO().MousePos;
    return m.x >= p0.x && m.x < p1.x && m.y >= p0.y && m.y < p1.y;
}

inline bool clicked(ImVec2 p0, ImVec2 p1) {
    return mouseIn(p0, p1) && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
}

// One-line hover cursor for custom-geometry targets in views (bare
// InvisibleButtons, row rects): pass the site's own hover condition and the
// kind; the decision comes from cursorFor(). Replaces the hand-rolled
// `if (hov) ImGui::SetMouseCursor(...)` pattern.
inline void hoverCursor(bool hovered, HitKind kind = HitKind::click) {
    if (hovered) ImGui::SetMouseCursor(cursorFor(kind, true, false));
}

// Raw funnel for custom-geometry drag affordances whose cursor is a fixed
// pointer shape, not a hover-kind decision (stage pan, split-compare handle).
// It makes no decision of its own — views keep their own drag/hover
// conditions and must not call ImGui::SetMouseCursor directly.
inline void requestCursor(ImGuiMouseCursor cursor) {
    ImGui::SetMouseCursor(cursor);
}

inline void hoverWashAlpha(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius, float factor,
                           float coverage = geom::HOVER_WASH) {
    if (!dl || factor <= 0.01f || coverage <= 0.0f) return;
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    dl->AddRectFilled(p0, p1, detail::washOverlay(coverage * std::clamp(factor, 0.0f, 1.0f)), radius);
}

// Instant or factor-driven hover wash. coverage 0.08 is the nav/row wash; segmented
// uses geom::SEG_WASH (0.06).
inline void hoverWash(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius, bool hovered,
                      float coverage = geom::HOVER_WASH) {
    if (!hovered) return;
    hoverWashAlpha(dl, p0, p1, radius, 1.0f, coverage);
}

// 1 physical-pixel horizontal hairline.
inline void hHairline(ImDrawList* dl, float x0, float x1, float y, ImU32 col = 0) {
    if (!dl) return;
    const float t = hairlinePx();
    const float yy = snapPx(y);
    if (!col) col = geist::tokens().outline;
    dl->AddRectFilled(ImVec2(snapPx(x0), yy), ImVec2(snapPx(x1), yy + t), col);
}

inline void vHairline(ImDrawList* dl, float x, float y0, float y1, ImU32 col = 0) {
    if (!dl) return;
    const float t = hairlinePx();
    const float xx = snapPx(x);
    if (!col) col = geist::tokens().outline;
    dl->AddRectFilled(ImVec2(xx, snapPx(y0)), ImVec2(xx + t, snapPx(y1)), col);
}

// Flush 1px hairline rule across a section boundary.
inline void hairlineRule(ImDrawList* dl, float x0, float x1, float y, ImU32 col = 0) {
    hHairline(dl, x0, x1, y, col);
}

// Selection pill position. `responseMs` defaults to the segmented 250ms fit
// (damping 0.86). Pass another id to spring the width the same way.
inline float selectionSpring(ImGuiID id, float target, float responseMs = 250.0f) {
    return motion::springTo(id, target, motion::selectionParams(responseMs), target);
}

// Switch knob travel 0..1. Multiply by geom::TOGGLE_TRAVEL (14px).
inline float switchKnob(ImGuiID id, bool checked) {
    return motion::springTo(id, checked ? 1.0f : 0.0f, motion::PLACE, checked ? 1.0f : 0.0f);
}

// Progress width follower: 260ms response, damping 0.9. Seeded at target so
// fixture states / already-running jobs never enter from 0 on first mount.
inline float progressSpring(ImGuiID id, float fraction01, float width) {
    fraction01 = std::clamp(fraction01, 0.0f, 1.0f);
    const float target = fraction01 * width;
    return motion::springTo(id, target, motion::layoutSpring(), target);
}

// Continuous "working" arc — not an entrance. `turnsPerSec` ~ 0.8.
inline void busyArc(ImDrawList* dl, ImVec2 center, float radius, ImU32 col, float stroke = dp(1.8f)) {
    if (!dl) return;
    if (!motion::reduceMotion() && ImGui::GetCurrentContext()) motion::markMotionActive();
    const float a0 = static_cast<float>(ImGui::GetTime()) * 5.0f;
    dl->PathClear();
    dl->PathArcTo(center, radius, a0, a0 + 1.9f, 18);
    dl->PathStroke(col, 0, stroke);
}

// Scene dot color, shared by model rows and the picker (ui.rs scene_dot_color).
// 动漫 → blue (scene general), 照片 → amber, 修复 → magenta, else violet.
inline ImU32 sceneDotColor(const char* scene) {
    const auto& t = geist::tokens();
    if (!scene || !scene[0]) return t.sceneGeneral; // empty / 通用 reads as 综合
    if (std::strstr(scene, "动漫") || std::strstr(scene, "Anime")) return t.sceneAnime;
    if ((std::strstr(scene, "照片") && !std::strstr(scene, "修复")) ||
        (std::strstr(scene, "Photo") && !std::strstr(scene, "Restore"))) {
        return t.scenePhoto;
    }
    if (std::strstr(scene, "修复") || std::strstr(scene, "Restore")) return t.sceneRestore;
    return t.sceneGeneral;
}

// Localize canonical scene strings ("动漫", "照片", "修复", "视频", "游戏", "通用"/"综合"/"").
// Multi-tag strings such as "照片,修复" split into separate localized tags.
struct SceneTagList {
    static constexpr int kMaxTags = 4;
    const char* tags[kMaxTags] = {};
    int count = 0;
};

namespace detail {

inline const char* singleSceneLabel(std::string_view tag, char* scratch = nullptr, int cap = 0) {
    if (tag.empty() || tag == "通用" || tag == "综合" || tag == "General" || tag == "general") {
        return upix::i18n::tr(upix::i18n::Key::SceneGeneral);
    }
    if (tag == "动漫" || tag == "Anime" || tag == "anime") {
        return upix::i18n::tr(upix::i18n::Key::SceneAnime);
    }
    if (tag == "照片" || tag == "Photo" || tag == "photo") {
        return upix::i18n::tr(upix::i18n::Key::ScenePhoto);
    }
    if (tag == "修复" || tag == "Restore" || tag == "restore") {
        return upix::i18n::tr(upix::i18n::Key::SceneRestore);
    }
    if (tag == "视频" || tag == "Video" || tag == "video") {
        return upix::i18n::tr(upix::i18n::Key::SceneVideo);
    }
    if (tag == "游戏" || tag == "Game" || tag == "game") {
        return upix::i18n::tr(upix::i18n::Key::SceneGame);
    }
    if (scratch && cap > 1) {
        const size_t n = std::min(tag.size(), static_cast<size_t>(cap - 1));
        std::memcpy(scratch, tag.data(), n);
        scratch[n] = '\0';
        return scratch;
    }
    return nullptr;
}

} // namespace detail

inline SceneTagList parseSceneTags(const char* scene, char* unknownScratch = nullptr, int scratchCap = 0) {
    SceneTagList list{};
    if (!scene || !scene[0]) {
        list.tags[list.count++] = upix::i18n::tr(upix::i18n::Key::SceneGeneral);
        return list;
    }
    std::string_view sv(scene);
    size_t pos = 0;
    int scratchOff = 0;
    while (pos < sv.size() && list.count < SceneTagList::kMaxTags) {
        size_t end = pos;
        while (end < sv.size()) {
            const unsigned char c = static_cast<unsigned char>(sv[end]);
            if (c == ',' || c == '/' || c == '|') break;
            if (end + 1 < sv.size() && c == 0xC2 && static_cast<unsigned char>(sv[end + 1]) == 0xB7) break; // UTF-8 '·'
            ++end;
        }
        std::string_view token = sv.substr(pos, end - pos);
        while (!token.empty() && token.front() == ' ') token.remove_prefix(1);
        while (!token.empty() && token.back() == ' ') token.remove_suffix(1);
        if (!token.empty()) {
            char* dst = (unknownScratch && scratchCap - scratchOff > 1) ? (unknownScratch + scratchOff) : nullptr;
            const int rem = dst ? (scratchCap - scratchOff) : 0;
            if (const char* lbl = detail::singleSceneLabel(token, dst, rem)) {
                list.tags[list.count++] = lbl;
                if (lbl == dst) {
                    scratchOff += static_cast<int>(std::strlen(lbl)) + 1;
                }
            }
        }
        if (end >= sv.size()) break;
        const unsigned char sep = static_cast<unsigned char>(sv[end]);
        pos = end + ((sep == 0xC2) ? 2 : 1);
    }
    if (list.count == 0) {
        list.tags[list.count++] = upix::i18n::tr(upix::i18n::Key::SceneGeneral);
    }
    return list;
}

// Writes comma-joined localized scene tags into `out` (NUL-terminated, cap includes NUL).
inline const char* sceneLabel(const char* scene, char* out, int cap) {
    char scratch[64] = {};
    const SceneTagList tags = parseSceneTags(scene, scratch, sizeof(scratch));
    if (!out || cap < 2) return tags.tags[0];
    int used = 0;
    out[0] = '\0';
    for (int i = 0; i < tags.count && used < cap - 1; ++i) {
        const int n = std::snprintf(out + used, static_cast<size_t>(cap - used),
                                    i == 0 ? "%s" : ", %s", tags.tags[i]);
        if (n <= 0) break;
        used += std::min(n, cap - 1 - used);
    }
    return out;
}

} // namespace ctl
} // namespace upix::ui
