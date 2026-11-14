// ui/icon_svg.hpp — SVG icon rendering path: Lucide sources under assets/icons/
// rasterized by nanosvg into a white alpha mask, uploaded as a GPU texture by the
// ImGui Vulkan backend (ImGuiBackendFlags_RendererHasTextures pipeline), drawn via
// ImDrawList::AddImage with the caller's color as tint so theme/hover tinting
// stays free and immediate.
#pragma once

#include "imgui.h"

namespace upix::ui::svg {

// Draws desktop/assets/icons/<kind>.svg (aliases resolved: alert→alert-circle,
// settings→gear, fit→maximize, close→x; folder→folder.svg and folder-open.svg
// pass through verbatim). Rasterizes square at ceil(size * dpiScale) physical
// pixels (scale = sizePx / 24 for the lucide viewBox), caching one texture per
// (kind, sizePx). `stroke` is accepted for signature parity with drawIcon but
// unused — stroke widths come from the SVG source, scaled by rasterization.
// Returns false when the file is missing or fails to parse, in which case the
// caller falls back to the hand-drawn branch. UI thread only (textures are
// registered with the ImGui context and owned by its Vulkan backend).
bool drawSvgIconIfAvailable(ImDrawList* dl, const char* kind, ImVec2 center,
                            float size, ImU32 col, float stroke);

} // namespace upix::ui::svg
