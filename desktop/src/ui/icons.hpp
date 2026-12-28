// ui/icons.hpp — 24x24 Lucide-style crisp vector icon catalog + CJK baseline alignment.
#pragma once

#include "ui/geist.hpp"
#include "ui/icon_svg.hpp"
#include "ui/motion.hpp"

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace upix::ui {

// Unified brand mark matching Android ic_launcher_foreground / ic_launcher_monochrome:
// 24dp glyph bounds [2, 22.75] x [1.25, 22] mapped full-bleed into [0, size]^2 in t.ink.
inline void drawBrandMark(ImDrawList* dl, ImVec2 p0, float size) {
    if (!dl || size <= 0.0f) return;
    const auto& t = geist::tokens();
    const float s = size / 20.75f;
    p0 = snapPt(p0);
    auto pt = [&](float vx, float vy) -> ImVec2 {
        return ImVec2(p0.x + (vx - 2.0f) * s, p0.y + (vy - 1.25f) * s);
    };

    auto pushCubic = [&](auto& pts, ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, int steps) {
        for (int i = 1; i <= steps; ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(steps);
            const float v = 1.0f - u;
            const float b0 = v * v * v;
            const float b1 = 3.0f * v * v * u;
            const float b2 = 3.0f * v * u * u;
            const float b3 = u * u * u;
            pts.push_back(ImVec2(b0 * a.x + b1 * b.x + b2 * c.x + b3 * d.x,
                                 b0 * a.y + b1 * b.y + b2 * c.y + b3 * d.y));
        }
    };

    ImVector<ImVec2> bodyPts;
    bodyPts.reserve(64);
    bodyPts.push_back(pt(19.7516f, 7.43034f));
    pushCubic(bodyPts, pt(19.7516f, 7.43034f), pt(19.797f, 8.62969f), pt(20.7812f, 9.5887f), pt(21.9904f, 9.59373f), 4);
    pushCubic(bodyPts, pt(21.9904f, 9.59373f), pt(22.0f, 10.3198f), pt(22.0f, 11.1187f), pt(22.0f, 12.0f), 2);
    pushCubic(bodyPts, pt(22.0f, 12.0f), pt(22.0f, 16.714f), pt(22.0f, 19.0711f), pt(20.5355f, 20.5355f), 5);
    pushCubic(bodyPts, pt(20.5355f, 20.5355f), pt(19.0711f, 22.0f), pt(16.714f, 22.0f), pt(12.0f, 22.0f), 5);
    pushCubic(bodyPts, pt(12.0f, 22.0f), pt(7.28595f, 22.0f), pt(4.92893f, 22.0f), pt(3.46447f, 20.5355f), 5);
    pushCubic(bodyPts, pt(3.46447f, 20.5355f), pt(2.0f, 19.0711f), pt(2.0f, 16.714f), pt(2.0f, 12.0f), 5);
    pushCubic(bodyPts, pt(2.0f, 12.0f), pt(2.0f, 7.28595f), pt(2.0f, 4.92893f), pt(3.46447f, 3.46447f), 5);
    pushCubic(bodyPts, pt(3.46447f, 3.46447f), pt(4.92893f, 2.0f), pt(7.28595f, 2.0f), pt(12.0f, 2.0f), 5);
    pushCubic(bodyPts, pt(12.0f, 2.0f), pt(12.8813f, 2.0f), pt(13.6802f, 2.0f), pt(14.4063f, 2.00957f), 2);
    pushCubic(bodyPts, pt(14.4063f, 2.00957f), pt(14.4113f, 3.21884f), pt(15.3703f, 4.20298f), pt(16.5697f, 4.24836f), 4);
    bodyPts.push_back(pt(13.9468f, 6.87122f));
    pushCubic(bodyPts, pt(13.9468f, 6.87122f), pt(13.5572f, 6.20078f), pt(12.8313f, 5.75f), pt(12.0f, 5.75f), 3);
    pushCubic(bodyPts, pt(12.0f, 5.75f), pt(10.7574f, 5.75f), pt(9.75f, 6.75736f), pt(9.75f, 8.0f), 4);
    bodyPts.push_back(pt(9.75f, 12.0f));
    pushCubic(bodyPts, pt(9.75f, 12.0f), pt(9.75f, 13.2426f), pt(10.7574f, 14.25f), pt(12.0f, 14.25f), 4);
    bodyPts.push_back(pt(16.0f, 14.25f));
    pushCubic(bodyPts, pt(16.0f, 14.25f), pt(17.2426f, 14.25f), pt(18.25f, 13.2426f), pt(18.25f, 12.0f), 4);
    pushCubic(bodyPts, pt(18.25f, 12.0f), pt(18.25f, 11.1687f), pt(17.7992f, 10.4428f), pt(17.1288f, 10.0532f), 3);
    dl->AddConcavePolyFilled(bodyPts.Data, bodyPts.Size, t.ink);

    // Double-headed upscale arrow (clockwise in Y-down screen space for ImGui AA fringe)
    ImVector<ImVec2> arrowPts;
    arrowPts.reserve(48);
    arrowPts.push_back(pt(15.9062f, 2.0f));
    pushCubic(arrowPts, pt(15.9062f, 2.0f), pt(15.9062f, 1.58579f), pt(16.242f, 1.25f), pt(16.6562f, 1.25f), 3);
    arrowPts.push_back(pt(22.0f, 1.25f));
    pushCubic(arrowPts, pt(22.0f, 1.25f), pt(22.4142f, 1.25f), pt(22.75f, 1.58579f), pt(22.75f, 2.0f), 3);
    arrowPts.push_back(pt(22.75f, 7.34375f));
    pushCubic(arrowPts, pt(22.75f, 7.34375f), pt(22.75f, 7.75796f), pt(22.4142f, 8.09375f), pt(22.0f, 8.09375f), 3);
    pushCubic(arrowPts, pt(22.0f, 8.09375f), pt(21.5858f, 8.09375f), pt(21.25f, 7.75796f), pt(21.25f, 7.34375f), 3);
    arrowPts.push_back(pt(21.25f, 3.81066f));
    arrowPts.push_back(pt(13.8107f, 11.25f));
    arrowPts.push_back(pt(16.0f, 11.25f));
    pushCubic(arrowPts, pt(16.0f, 11.25f), pt(16.4142f, 11.25f), pt(16.75f, 11.5858f), pt(16.75f, 12.0f), 3);
    pushCubic(arrowPts, pt(16.75f, 12.0f), pt(16.75f, 12.4142f), pt(16.4142f, 12.75f), pt(16.0f, 12.75f), 3);
    arrowPts.push_back(pt(12.0f, 12.75f));
    pushCubic(arrowPts, pt(12.0f, 12.75f), pt(11.5858f, 12.75f), pt(11.25f, 12.4142f), pt(11.25f, 12.0f), 3);
    arrowPts.push_back(pt(11.25f, 8.0f));
    pushCubic(arrowPts, pt(11.25f, 8.0f), pt(11.25f, 7.58579f), pt(11.5858f, 7.25f), pt(12.0f, 7.25f), 3);
    pushCubic(arrowPts, pt(12.0f, 7.25f), pt(12.4142f, 7.25f), pt(12.75f, 7.58579f), pt(12.75f, 8.0f), 3);
    arrowPts.push_back(pt(12.75f, 10.1893f));
    arrowPts.push_back(pt(20.1893f, 2.75f));
    arrowPts.push_back(pt(16.6562f, 2.75f));
    pushCubic(arrowPts, pt(16.6562f, 2.75f), pt(16.242f, 2.75f), pt(15.9062f, 2.41421f), pt(15.9062f, 2.0f), 3);
    dl->AddConcavePolyFilled(arrowPts.Data, arrowPts.Size, t.ink);
}

inline void drawIcon(ImDrawList* dl, const char* kind, ImVec2 center, float size, ImU32 col, float stroke = dp(1.5f)) {
    if (!dl || !kind || !kind[0]) return;
    auto pt = [&](float vx, float vy) -> ImVec2 {
        return ImVec2(center.x + (vx - 12.0f) / 24.0f * size,
                      center.y + (vy - 12.0f) / 24.0f * size);
    };
    const float unit = size / 24.0f;

    // Built-in dynamic (spinner) and custom procedural glyphs with no upstream
    // Lucide SVG file are dispatched first so persistent UI controls never hit
    // the SVG cache or filesystem. Static kinds fall through to
    // desktop/assets/icons/<kind>.svg via drawSvgIconIfAvailable().
    if (std::strcmp(kind, "zoom-1x") == 0) {
        dl->AddRect(pt(3.5f, 5.5f), pt(20.5f, 18.5f), col, 3.0f * unit, 0, stroke);
        dl->AddLine(pt(8.5f, 9.0f), pt(8.5f, 15.0f), col, stroke);
        dl->AddCircleFilled(pt(12.0f, 10.5f), 0.9f * unit, col);
        dl->AddCircleFilled(pt(12.0f, 13.8f), 0.9f * unit, col);
        dl->AddLine(pt(15.5f, 9.0f), pt(15.5f, 15.0f), col, stroke);
    } else if (std::strcmp(kind, "spinner") == 0) {
        const bool animating = ImGui::GetCurrentContext() && !motion::reduceMotion();
        const float a0 = animating ? static_cast<float>(ImGui::GetTime()) * 5.0f : 0.0f;
        if (animating) motion::markMotionActive();
        dl->PathClear();
        dl->PathArcTo(center, 8.0f * unit, a0, a0 + 2.2f, 18);
        dl->PathStroke(col, 0, stroke);
    } else if (std::strcmp(kind, "play-outline") == 0) {
        ImVec2 p[3] = {pt(6.5f, 4.8f), pt(19.0f, 12.0f), pt(6.5f, 19.2f)};
        dl->AddPolyline(p, 3, col, ImDrawFlags_Closed, stroke);
    } else if (std::strcmp(kind, "anim-play") == 0) {
        dl->AddTriangleFilled(pt(7.5f, 5.2f), pt(18.5f, 12.0f), pt(7.5f, 18.8f), col);
    } else if (std::strcmp(kind, "anim-pause") == 0) {
        dl->AddRectFilled(pt(6.5f, 5.2f), pt(10.2f, 18.8f), col, 1.0f * unit);
        dl->AddRectFilled(pt(13.8f, 5.2f), pt(17.5f, 18.8f), col, 1.0f * unit);
    } else if (std::strcmp(kind, "anim-prev") == 0) {
        dl->AddRectFilled(pt(5.5f, 5.8f), pt(7.6f, 18.2f), col, 0.8f * unit);
        dl->AddTriangleFilled(pt(17.8f, 5.8f), pt(9.0f, 12.0f), pt(17.8f, 18.2f), col);
    } else if (std::strcmp(kind, "anim-next") == 0) {
        dl->AddTriangleFilled(pt(6.2f, 5.8f), pt(15.0f, 12.0f), pt(6.2f, 18.2f), col);
        dl->AddRectFilled(pt(16.4f, 5.8f), pt(18.5f, 18.2f), col, 0.8f * unit);
    } else if (std::strcmp(kind, "anim-repeat") == 0) {
        ImVec2 top[4] = {pt(4.5f, 11.0f), pt(4.5f, 7.5f), pt(18.5f, 7.5f), pt(16.0f, 5.0f)};
        dl->AddPolyline(top, 3, col, 0, stroke);
        dl->AddLine(pt(18.5f, 7.5f), pt(15.8f, 4.8f), col, stroke);
        dl->AddLine(pt(18.5f, 7.5f), pt(15.8f, 10.2f), col, stroke);
        ImVec2 bot[3] = {pt(19.5f, 13.0f), pt(19.5f, 16.5f), pt(5.5f, 16.5f)};
        dl->AddPolyline(bot, 3, col, 0, stroke);
        dl->AddLine(pt(5.5f, 16.5f), pt(8.2f, 13.8f), col, stroke);
        dl->AddLine(pt(5.5f, 16.5f), pt(8.2f, 19.2f), col, stroke);
    } else if (std::strcmp(kind, "win-minimize") == 0) {
        dl->AddLine(pt(6, 12), pt(18, 12), col, stroke);
    } else if (std::strcmp(kind, "win-maximize") == 0) {
        dl->AddRect(pt(6.0f, 6.0f), pt(18.0f, 18.0f), col, 1.5f * unit, 0, stroke);
    } else if (std::strcmp(kind, "win-restore") == 0) {
        dl->AddRect(pt(5.5f, 8.5f), pt(15.5f, 18.5f), col, 1.2f * unit, 0, stroke);
        ImVec2 back[4] = {pt(8.5f, 8.5f), pt(8.5f, 5.5f), pt(18.5f, 5.5f), pt(18.5f, 15.5f)};
        dl->AddPolyline(back, 4, col, ImDrawFlags_None, stroke);
        dl->AddLine(pt(15.5f, 15.5f), pt(18.5f, 15.5f), col, stroke);
    } else if (std::strcmp(kind, "export") == 0) {
        // Arrow rising out of an open tray — the standard "export" glyph.
        ImVec2 tray[4] = {pt(4, 13), pt(4, 20), pt(20, 20), pt(20, 13)};
        dl->AddPolyline(tray, 4, col, ImDrawFlags_None, stroke);
        dl->AddLine(pt(12, 15), pt(12, 3), col, stroke);
        ImVec2 a[3] = {pt(7, 8), pt(12, 3), pt(17, 8)};
        dl->AddPolyline(a, 3, col, ImDrawFlags_None, stroke);
    } else {
        (void)svg::drawSvgIconIfAvailable(dl, kind, center, size, col, stroke);
    }
}

// Smoothly rotated Lucide chevron-down geometry (angleRad=0 points down, PI points up).
inline void drawChevronRotated(ImDrawList* dl, ImVec2 center, float size, float angleRad,
                               ImU32 col, float stroke = dp(1.6f)) {
    if (!dl || size <= 0.0f) return;
    const float c = std::cos(angleRad);
    const float s = std::sin(angleRad);
    const float scale = size / 24.0f;
    auto rotPt = [&](float vx, float vy) -> ImVec2 {
        const float lx = (vx - 12.0f) * scale;
        const float ly = (vy - 12.0f) * scale;
        return ImVec2(center.x + lx * c - ly * s, center.y + lx * s + ly * c);
    };
    ImVec2 pts[3] = {rotPt(6.0f, 9.0f), rotPt(12.0f, 15.0f), rotPt(18.0f, 9.0f)};
    dl->AddPolyline(pts, 3, col, ImDrawFlags_None, stroke);
}

} // namespace upix::ui
