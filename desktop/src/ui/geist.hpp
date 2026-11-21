// ui/geist.hpp — Geist design tokens (Vercel) + DPI pixel-snapping helpers.
// Ported from rust-rewrite crates/upix-gui/src/theme.rs + docs/gui/DESIGN.md.
#pragma once

#include "imgui.h"

#include <cmath>
#include <cstdint>

namespace upix::ui {

inline constexpr ImU32 rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return IM_COL32(r, g, b, a);
}

inline constexpr ImU32 hex(uint32_t rgb, uint8_t a = 255) {
    return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, a);
}

inline ImU32 withAlpha(ImU32 col, float alpha) {
    int a = static_cast<int>(static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFF) * alpha + 0.5f);
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return (col & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a) << IM_COL32_A_SHIFT);
}

// Physical pixel coordinate space (Best Practice A: DisplayFramebufferScale = 1,1).
// currentDpiScale() holds the active DPI scale factor (e.g. 1.0, 1.25, 1.5, 2.0)
// used by dp()/dpI() to convert logical dp tokens into physical pixels.
inline float& currentDpiScale() {
    static float s = 1.0f;
    return s;
}

inline float dp(float v) {
    const float s = currentDpiScale();
    return (s > 0.0f) ? (v * s) : v;
}

inline float dpI(float v) {
    return std::round(dp(v));
}

inline float snapPx(float v) {
    return std::round(v);
}

inline ImVec2 snapPt(float x, float y) {
    return ImVec2(snapPx(x), snapPx(y));
}

inline ImVec2 snapPt(ImVec2 p) {
    return ImVec2(snapPx(p.x), snapPx(p.y));
}

// Snap requested font pixel size to an integer >= 1 so ImFontBaked maps 1:1
// to physical pixels without bilinear scaling.
inline float snapFontPx(float size) {
    return (size > 0.0f) ? std::max(1.0f, std::round(size)) : size;
}

// Align text origin so glyph quads (whose Y0/Y1 carry fract(baked->Ascent))
// land on exact physical pixel rows.
inline ImVec2 snapTextPtWithBaked(ImFontBaked* baked, ImVec2 pos) {
    const float x = snapPx(pos.x);
    const float y = baked ? (snapPx(pos.y + baked->Ascent) - baked->Ascent) : snapPx(pos.y);
    return ImVec2(x, y);
}

inline ImVec2 snapTextPt(ImFont* font, float size, ImVec2 pos) {
    const float fs = snapFontPx(size);
    ImFontBaked* baked = (font && fs > 0.0f && font->IsLoaded()) ? font->GetFontBaked(fs) : nullptr;
    return snapTextPtWithBaked(baked, pos);
}

namespace detail {
inline unsigned int decodeUtf8Geist(const char*& p) {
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

inline float textOpticalMidWithBaked(ImFontBaked* baked, float size, const char* text) {
    if (!baked || size <= 0.0f) return size * 0.5f;
    const float scale = (baked->Size > 0.0f) ? (size / baked->Size) : 1.0f;

    auto glyphBox = [&](unsigned int cp, float& minY, float& maxY) -> bool {
        const ImFontGlyph* g = baked->FindGlyphNoFallback(static_cast<ImWchar>(cp));
        if (!g) g = baked->FindGlyph(static_cast<ImWchar>(cp));
        if (!g || !g->Visible || g->Y1 <= g->Y0) return false;
        minY = std::min(minY, g->Y0 * scale);
        maxY = std::max(maxY, g->Y1 * scale);
        return true;
    };

    float cjkMinY = 1e9f, cjkMaxY = -1e9f;
    bool hasCjk = false;
    bool hasAscii = false;
    if (text) {
        const char* p = text;
        while (*p) {
            const unsigned char b = static_cast<unsigned char>(*p);
            if (b < 0x80u) {
                if (b > 0x20u) hasAscii = true;
                ++p;
            } else {
                const unsigned int cp = decodeUtf8Geist(p);
                if (cp >= 0x2E80u) {
                    if (glyphBox(cp, cjkMinY, cjkMaxY)) hasCjk = true;
                } else if (cp > 0x20u) {
                    hasAscii = true;
                }
            }
        }
    }
    float capMinY = 1e9f, capMaxY = -1e9f;
    if (hasAscii) {
        if (!glyphBox('H', capMinY, capMaxY)) glyphBox('0', capMinY, capMaxY);
    }
    if (hasCjk && capMinY <= capMaxY) {
        return (std::min(cjkMinY, capMinY) + std::max(cjkMaxY, capMaxY)) * 0.5f;
    }
    if (hasCjk) return (cjkMinY + cjkMaxY) * 0.5f;
    if (capMinY <= capMaxY) return (capMinY + capMaxY) * 0.5f;

    float minY = 1e9f, maxY = -1e9f;
    if (text) {
        const char* p = text;
        while (*p) {
            const unsigned int cp = decodeUtf8Geist(p);
            if (cp > 0x20u) glyphBox(cp, minY, maxY);
        }
    }
    return (minY <= maxY) ? (minY + maxY) * 0.5f : (size * 0.5f);
}
} // namespace detail

// 1 physical pixel thickness in physical pixel coordinates.
inline float hairlinePx() {
    return 1.0f;
}

inline float easeOutExpo(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return 1.0f - std::pow(2.0f, -10.0f * t);
}

namespace geist {

enum class Mode { Light, Dark };

inline Mode& mode() {
    static Mode m = Mode::Dark;
    return m;
}

// Geist radius ladder: 4px chips, 6px functional chrome, 12px cards, 16px panels.
namespace radius {
inline constexpr float SM = 4.0f;
inline constexpr float MD = 6.0f;
inline constexpr float LG = 12.0f;
inline constexpr float XL = 16.0f;
} // namespace radius

// Spacing scale — 4px base grid.
namespace space {
inline constexpr float XS = 4.0f;
inline constexpr float SM = 8.0f;
inline constexpr float MD = 12.0f;
inline constexpr float LG = 16.0f;
inline constexpr float XL = 20.0f;
inline constexpr float XXL = 24.0f;
inline constexpr float XXXL = 32.0f;
inline constexpr float SECTION = 24.0f;
inline constexpr float CARD = 16.0f;
} // namespace space

// Type scale (px).
namespace type {
// Nominal em pixels. Scaled to the app's tuned visual size (Latin ≈ 0.83× of
// the raw 48/32/28/23/18/15/16/15/13 spec the loader used to render before
// nominal-size compensation); CJK and Latin now share one scale per size.
inline constexpr float DISPLAY = 40.0f;
inline constexpr float HEADING = 27.0f;
inline constexpr float PAGE_TITLE = 23.0f;
inline constexpr float SUBHEADING = 19.0f;
inline constexpr float BODY = 15.0f;
inline constexpr float BODY_SMALL = 12.5f;
inline constexpr float LABEL = 13.0f;
inline constexpr float MONO = 12.5f;
inline constexpr float EYEBROW = 11.0f;
inline constexpr float TRACKING_HEADING = -0.4f;
} // namespace type

struct Tokens {
    // surfaces
    ImU32 bg;             // canvas (--bg)
    ImU32 panelBg;        // docked panel / filmstrip (--bg-panel)
    ImU32 recessed;       // subtle recessed surface (--bg-subtle)
    ImU32 lowest;         // wells sunk into the canvas (--bg-well)
    ImU32 surface;        // elevated face: cards, inputs (--bg-elevated)
    ImU32 container;      // subtle grey face (--bg-subtle)
    ImU32 high;           // row hover / static selection wash
    ImU32 highest;        // hover step of `high`
    ImU32 btnGhostHover;  // quiet button hover wash
    ImU32 segTrack;       // segmented control track
    ImU32 segThumb;       // segmented selected block / nav capsule
    // lines
    ImU32 outline;        // hairline: every card, input, divider (--rule)
    ImU32 outlineStrong;  // stronger hairline (--rule-strong)
    ImU32 outlineInput;   // input / hover border
    // ink
    ImU32 ink;            // headings, high-emphasis text, primary fill
    ImU32 inkHover;       // primary ink hover step
    ImU32 inkPress;       // primary ink active/press step
    ImU32 onInk;          // text/icon on solid ink fill
    ImU32 body;           // secondary text / labels (--ink-secondary)
    ImU32 mute;           // dim text, icons (--ink-muted)
    ImU32 faint;          // placeholder / disabled ink (--ink-disabled)
    ImU32 ctaDisabledBg;  // disabled CTA background
    ImU32 ctaDisabledFg;  // disabled CTA foreground
    // primary action aliases (solid ink, NOT colored)
    ImU32 primary;
    ImU32 primaryHover;
    ImU32 primaryPress;
    ImU32 onPrimary;
    // the single accent
    ImU32 accent;         // Vercel blue
    ImU32 accentHover;
    ImU32 accentSoft;     // selected-row / active-tag fill
    ImU32 accentBorder;
    ImU32 accentBg;       // quiet accent fill
    ImU32 accentBgHover;  // quiet accent hover fill
    ImU32 accentBgPress;  // quiet accent press fill
    // signals & danger
    ImU32 error;
    ImU32 errorHover;     // danger text hover (--danger-deep)
    ImU32 errorDeep;      // alias of errorHover
    ImU32 dangerBg;       // quiet danger fill
    ImU32 dangerBgHover;  // quiet danger hover fill
    ImU32 dangerBgPress;  // quiet danger press fill
    ImU32 errorSoft;      // alias of dangerBg
    ImU32 errorBorder;
    ImU32 errorPress;     // alias of dangerBgPress
    ImU32 errorBadgeFg;
    ImU32 warning;        // star gold
    ImU32 pick;           // curated top-pick bare text tint
    // scene dots (Geist accents, tiny circles only)
    ImU32 sceneAnime;
    ImU32 scenePhoto;
    ImU32 sceneGeneral;
    ImU32 sceneRestore;
    // misc & controls
    ImU32 scrim;
    ImU32 popupBg;
    ImU32 wellBg;
    ImU32 qrPaper;
    ImU32 qrInk;
    ImU32 segBorder;
    ImU32 segFg;
    ImU32 segFgMuted;
    ImU32 segThumbRim;
    ImU32 dropzoneBg;
    ImU32 dropzoneBorder;
    ImU32 switchKnobOff;
    // stage / hud / tags / registration marks
    ImU32 regMark;
    ImU32 checkerA;
    ImU32 checkerB;
    ImU32 hudBg;
    ImU32 hudBorder;
    ImU32 tagBg;
    // overlay alphas
    float veilAlpha;
    float scrimAlpha;
    float curtainHaloAlpha;
};

inline const Tokens& tokens() {
    static const Tokens dark = {
        /*bg*/              hex(0x09090B),
        /*panelBg*/         hex(0x111114),
        /*recessed*/        hex(0x15151A),
        /*lowest*/          hex(0x060608),
        /*surface*/         hex(0x111114),
        /*container*/       hex(0x15151A),
        /*high*/            hex(0x1C1C22),
        /*highest*/         hex(0x24242C),
        /*btnGhostHover*/   hex(0x15151A),
        /*segTrack*/        hex(0x0C0C0F),
        /*segThumb*/        hex(0x222228),
        /*outline*/         hex(0x232329),
        /*outlineStrong*/   hex(0x34343D),
        /*outlineInput*/    hex(0x34343D),
        /*ink*/             hex(0xEDEDEF),
        /*inkHover*/        hex(0xD4D4D8),
        /*inkPress*/        hex(0xA1A1AA),
        /*onInk*/           hex(0x09090B),
        /*body*/            hex(0xA1A1AA),
        /*mute*/            hex(0x71717A),
        /*faint*/           hex(0x52525B),
        /*ctaDisabledBg*/   hex(0x18181C),
        /*ctaDisabledFg*/   hex(0x63636E),
        /*primary*/         hex(0xEDEDEF),
        /*primaryHover*/    hex(0xD4D4D8),
        /*primaryPress*/    hex(0xA1A1AA),
        /*onPrimary*/       hex(0x09090B),
        /*accent*/          hex(0x3291FF),
        /*accentHover*/     hex(0x66B2FF),
        /*accentSoft*/      rgba(50, 145, 255, 51),
        /*accentBorder*/    hex(0x3291FF, 0x59),
        /*accentBg*/        rgba(50, 145, 255, 36),
        /*accentBgHover*/   rgba(50, 145, 255, 61),
        /*accentBgPress*/   rgba(50, 145, 255, 82),
        /*error*/           hex(0xE5484D),
        /*errorHover*/      hex(0xFF6169),
        /*errorDeep*/       hex(0xFF6169),
        /*dangerBg*/        rgba(229, 72, 77, 36),
        /*dangerBgHover*/   rgba(229, 72, 77, 61),
        /*dangerBgPress*/   rgba(229, 72, 77, 82),
        /*errorSoft*/       rgba(229, 72, 77, 36),
        /*errorBorder*/     hex(0xE5484D, 0x61),
        /*errorPress*/      rgba(229, 72, 77, 82),
        /*errorBadgeFg*/    hex(0xFF6169),
        /*warning*/         hex(0xF5A623),
        /*pick*/            hex(0xD4A04A),
        /*sceneAnime*/      hex(0xA579E8),
        /*scenePhoto*/      hex(0xF7B955),
        /*sceneGeneral*/    hex(0x3291FF),
        /*sceneRestore*/    hex(0xF06FA3),
        /*scrim*/           hex(0x000000),
        /*popupBg*/         hex(0x18181C),
        /*wellBg*/          hex(0x060608),
        /*qrPaper*/         hex(0xFFFFFF),
        /*qrInk*/           hex(0x171717),
        /*segBorder*/       hex(0x25252C),
        /*segFg*/           hex(0xFFFFFF),
        /*segFgMuted*/      hex(0x8E8E98),
        /*segThumbRim*/     rgba(255, 255, 255, 31),
        /*dropzoneBg*/      hex(0x0E0E12),
        /*dropzoneBorder*/  hex(0x2A2A32),
        /*switchKnobOff*/   hex(0xD4D4D8),
        /*regMark*/         hex(0x404040),
        /*checkerA*/        hex(0x161618),
        /*checkerB*/        hex(0x1E1E21),
        /*hudBg*/           hex(0x141414, 0xEB),
        /*hudBorder*/       hex(0x2E2E32),
        /*tagBg*/           hex(0x1F1F1F),
        /*veilAlpha*/       0.82f,
        /*scrimAlpha*/      0.72f,
        /*curtainHaloAlpha*/0.72f,
    };
    static const Tokens light = {
        /*bg*/              hex(0xFAFAFA),
        /*panelBg*/         hex(0xFFFFFF),
        /*recessed*/        hex(0xF4F4F4),
        /*lowest*/          hex(0xFAFAFA),
        /*surface*/         hex(0xFFFFFF),
        /*container*/       hex(0xF4F4F4),
        /*high*/            hex(0xEBEBEB),
        /*highest*/         hex(0xE0E0E0),
        /*btnGhostHover*/   hex(0xF4F4F4),
        /*segTrack*/        hex(0xF5F5F5),
        /*segThumb*/        hex(0xFFFFFF),
        /*outline*/         hex(0xEAEAEA),
        /*outlineStrong*/   hex(0xD4D4D4),
        /*outlineInput*/    hex(0xD4D4D4),
        /*ink*/             hex(0x171717),
        /*inkHover*/        hex(0x383838),
        /*inkPress*/        hex(0x666666),
        /*onInk*/           hex(0xFFFFFF),
        /*body*/            hex(0x525252),
        /*mute*/            hex(0x737373),
        /*faint*/           hex(0xA3A3A3),
        /*ctaDisabledBg*/   hex(0xF3F3F3),
        /*ctaDisabledFg*/   hex(0x999999),
        /*primary*/         hex(0x171717),
        /*primaryHover*/    hex(0x383838),
        /*primaryPress*/    hex(0x666666),
        /*onPrimary*/       hex(0xFFFFFF),
        /*accent*/          hex(0x0070F3),
        /*accentHover*/     hex(0x0761D1),
        /*accentSoft*/      hex(0xD3E5FF),
        /*accentBorder*/    hex(0x0070F3, 0x59),
        /*accentBg*/        rgba(0, 112, 243, 15),
        /*accentBgHover*/   rgba(0, 112, 243, 31),
        /*accentBgPress*/   rgba(0, 112, 243, 46),
        /*error*/           hex(0xEE0000),
        /*errorHover*/      hex(0xC50000),
        /*errorDeep*/       hex(0xC50000),
        /*dangerBg*/        rgba(238, 0, 0, 15),
        /*dangerBgHover*/   rgba(238, 0, 0, 31),
        /*dangerBgPress*/   rgba(238, 0, 0, 46),
        /*errorSoft*/       rgba(238, 0, 0, 15),
        /*errorBorder*/     hex(0xEE0000, 0x4D),
        /*errorPress*/      rgba(238, 0, 0, 46),
        /*errorBadgeFg*/    hex(0xEE0000),
        /*warning*/         hex(0xF5A623),
        /*pick*/            hex(0xA16207),
        /*sceneAnime*/      hex(0x7928CA),
        /*scenePhoto*/      hex(0xF5A623),
        /*sceneGeneral*/    hex(0x0070F3),
        /*sceneRestore*/    hex(0xEB367F),
        /*scrim*/           hex(0x000000),
        /*popupBg*/         hex(0xFFFFFF),
        /*wellBg*/          hex(0xFAFAFA),
        /*qrPaper*/         hex(0xFFFFFF),
        /*qrInk*/           hex(0x171717),
        /*segBorder*/       hex(0xE6E6E6),
        /*segFg*/           hex(0x171717),
        /*segFgMuted*/      hex(0x666666),
        /*segThumbRim*/     rgba(0, 0, 0, 15),
        /*dropzoneBg*/      hex(0xFFFFFF),
        /*dropzoneBorder*/  hex(0xDCDCDC),
        /*switchKnobOff*/   hex(0xFFFFFF),
        /*regMark*/         hex(0xD4D4D4),
        /*checkerA*/        hex(0xEAEAEA),
        /*checkerB*/        hex(0xF6F6F6),
        /*hudBg*/           hex(0xFFFFFF, 0xEB),
        /*hudBorder*/       hex(0xD4D4D4),
        /*tagBg*/           hex(0xEBEBEB),
        /*veilAlpha*/       0.82f,
        /*scrimAlpha*/      0.48f,
        /*curtainHaloAlpha*/0.72f,
    };
    return mode() == Mode::Dark ? dark : light;
}

} // namespace geist
} // namespace upix::ui
