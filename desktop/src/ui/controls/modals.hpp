// ui/controls/modals.hpp — Shared dismissal query for modal dialogs and
// anchored popovers (scrim / outside click-release flavor, optional trigger
// exclusion, Esc).
#pragma once

#include "ui/controls/primitives.hpp"

namespace upix::ui::ctl {

// ---------------------------------------------------------------------------
// Dismissal — one pure input query for the checks every modal and popover
// hand-rolls. Nothing is consumed and no flags are written: the call site
// keeps its close action and chooses where in the draw order the check runs
// (Esc before layout so a dismissed frame draws nothing, outside-click once
// the dialog rect is solved, etc.).
// ---------------------------------------------------------------------------
struct ModalDismissOpts {
    bool onEscape = false;         // ImGui::IsKeyPressed(ImGuiKey_Escape)
    bool onClickOutside = false;   // left mouse click outside the dialog rect
    bool onReleaseOutside = false; // left mouse release outside the dialog rect
    ImVec2 exclude0{};             // optional second protected rect — the trigger
    ImVec2 exclude1{};             // that toggled a popover. Empty (zero-area) by
                                   // default, which mouseIn never hits.
};

// True on the frame the dialog identified by `id` should close. Rects are
// absolute screen space, matching ctl::mouseIn.
inline bool modalDismiss(ImGuiID id, ImVec2 dlg0, ImVec2 dlg1, const ModalDismissOpts& opts = {}) {
    (void)id; // call-site identity, mirrors the other ctl helpers
    if (opts.onEscape && ImGui::IsKeyPressed(ImGuiKey_Escape)) return true;
    const bool outside = !mouseIn(dlg0, dlg1) && !mouseIn(opts.exclude0, opts.exclude1);
    if (outside && opts.onClickOutside && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) return true;
    if (outside && opts.onReleaseOutside && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) return true;
    return false;
}

// Esc-only dismissal, for checks that run before the dialog rect exists.
inline bool modalDismiss(ImGuiID id, const ModalDismissOpts& opts) {
    return modalDismiss(id, ImVec2(), ImVec2(), opts);
}

} // namespace upix::ui::ctl
