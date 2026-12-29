// views/models/model_row.hpp — Flex-laid-out model row widget and accent icon action.
#pragma once

#include "ui/flex.hpp"
#include "views/common.hpp"
#include "views/models/grouping.hpp"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>

namespace upix::views::models_detail {

inline constexpr float kActionIconBox = 28.0f;

inline float modelRowHeight(ImFont* sansMed) {
    using namespace upix::ui;
    const float textH = std::ceil(calcText(sansMed, dp(geist::type::BODY), upix::i18n::tr(upix::i18n::Key::ModelsProbeText)).y);
    return std::max(dp(ctl::geom::ROW_MIN_H), std::max(textH, dp(ctl::geom::META_CHIP_H)) + dp(22.0f));
}

inline bool accentIconButton(ImDrawList* dl, ImGuiID id, ImVec2 p0, float box, const char* icon,
                             const char* tip, ImFont* font, bool enabled) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const float rMd = dp(geist::radius::MD);
    const float iconSz = dp(14.0f);
    p0 = snapPt(p0);
    const ImVec2 p1 = snapPt(p0.x + box, p0.y + box);
    const ctl::detail::Hit h = ctl::detail::hit(id, p0, p1, enabled);
    const float hovT = motion::hoverFactor(ctl::detail::salt(id, 5), enabled && h.hovered);
    const float press = motion::pressScale(ctl::detail::salt(id, 3), h.held, motion::PRESS_SCALE_ICON);
    ImVec2 q0, q1;
    ctl::detail::scaled(p0, p1, enabled ? press : 1.0f, q0, q1);

    if (dl) {
        // Isomorphic to the delete icon's quiet→hover treatment: borderless
        // accent wash that fades in on hover and deepens on press.
        if (enabled) {
            if (h.held) dl->AddRectFilled(q0, q1, t.accentBgPress, rMd);
            else if (hovT > 0.01f) dl->AddRectFilled(q0, q1, withAlpha(t.accentBgHover, hovT), rMd);
        }
        const ImU32 ink = enabled ? motion::mix(t.mute, t.accent, h.held ? 1.0f : hovT) : withAlpha(t.faint, 0.55f);
        static flex::Context btnCtx;
        flex::Layout fx(btnCtx);
        auto row = fx.row({.justify = flex::Justify::Center, .align = flex::Align::Center});
        const auto iconSlot = row.slot(flex::Fixed(iconSz), flex::Fixed(iconSz));
        fx.solve(q0, q1);
        drawIcon(dl, icon, fx.rect(iconSlot).center(), iconSz, ink, dp(1.5f));
        ctl::detail::focusRing(dl, p0, p1, rMd, h.focused);
    }
    if (tip && tip[0]) {
        ctl::tooltip(dl, ctl::detail::salt(id, 4), p0, p1, tip, font, h.hovered, h.focused);
    }
    return h.clicked;
}

inline void drawModelRow(ImDrawList* dl, ImFont* sans, ImFont* sansMed, ImFont* mono,
                         const upix::ui::flex::Rect& rowRect, float rowPadX,
                         const std::string& familyTitle,
                         const upix::gui::ModelItem& m, bool mouseInPane,
                         const upix::gui::Snapshot& snap, upix::gui::AppState& app) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);
    const float actionBox = dp(kActionIconBox);
    const float rMd = dp(geist::radius::MD);

    const bool installed = !m.remote;
    const bool current = installed && m.name == snap.model;
    const bool downloading = m.remote && snap.downloading == m.name;

    ImGui::PushID(installed ? "i" : "r");
    ImGui::PushID(m.name.c_str());

    const std::string displayNameStr(stripFamilyPrefixForDisplay(familyTitle, m));
    const char* displayName = displayNameStr.c_str();
    const bool nameShortened = (displayNameStr != m.name);
    const ImVec2 nameSz = calcText(sansMed, bodyFs, displayName);

    char scBuf[64] = {};
    const ctl::SceneTagList sceneTags = ctl::parseSceneTags(m.scene.c_str(), scBuf, sizeof(scBuf));
    std::array<float, ctl::SceneTagList::kMaxTags> sceneTagWs{};
    float sceneTagsW = 0.0f;
    const float tagGap = dp(5.0f);
    for (int ti = 0; ti < sceneTags.count; ++ti) {
        sceneTagWs[static_cast<size_t>(ti)] = std::ceil(calcText(sans, smallFs, sceneTags.tags[ti]).x);
        sceneTagsW += sceneTagWs[static_cast<size_t>(ti)] + (ti > 0 ? tagGap : 0.0f);
    }
    const std::string scaleLabel = std::format("{}×", m.scale);
    const float scaleChipW = std::ceil(calcText(sansMed, smallFs, scaleLabel.c_str()).x);
    const float specColW = std::max(dp(120.0f), scaleChipW + tagGap + sceneTagsW);
    const char* recLabel = upix::i18n::tr(upix::i18n::Key::ModelsPickBadge);
    const bool isPick = isCuratedPick(m.name);
    const float recW = isPick ? std::ceil(calcText(sansMed, smallFs, recLabel).x) : 0.0f;

    const std::string sizeStr = isMissingSize(m.size) ? std::string("—") : m.size;
    const ImVec2 sizeSz = calcText(mono, monoFs, sizeStr.c_str());
    const float sizeColW = std::max(dp(84.0f), std::ceil(calcText(mono, monoFs, "999.99 MB").x) + dp(8.0f));

    const bool wideSpecs = (rowRect.w >= dp(540.0f));
    const bool showSize = (rowRect.w >= dp(620.0f));

    const bool cancelling = downloading && snap.download_cancelling;
    std::string pctText;
    if (downloading) {
        pctText = cancelling ? std::string(upix::i18n::tr(upix::i18n::Key::ModelsCancelling))
                             : std::format("{}%", std::clamp(snap.download_pct, 0, 100));
    }
    ImFont* pctFont = cancelling ? sans : mono;
    const ImVec2 pctSz = calcText(pctFont, monoFs, downloading ? pctText.c_str() : "100%");
    const float pctColW =
        std::max(std::ceil(calcText(mono, monoFs, "100%").x), downloading ? std::ceil(pctSz.x) : 0.0f) + dp(2.0f);
    const float actionGap = dp(6.0f);
    const float rightClusterW = std::max(dp(56.0f), pctColW + actionGap + actionBox);

    static flex::Context rowCtx;
    flex::Layout fx(rowCtx);
    auto rowRoot = fx.col({
        .padding = flex::Edges::xy(rowPadX, 0.0f),
        .width = flex::Fixed(rowRect.w),
        .height = flex::Fixed(rowRect.h),
    });
    auto r = rowRoot.row({
        .gap = dp(geist::space::MD),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Grow(1.0f),
    });
    auto mainRow = r.row({
        .gap = dp(geist::space::SM),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f).min(dp(40.0f)),
        .height = flex::Auto(),
    });
    const auto nameSlot = mainRow.slot(flex::Shrink(std::ceil(nameSz.x) + dp(2.0f), 1.0f).min(dp(32.0f)),
                                       flex::Fixed(nameSz.y));
    const auto recSlot = mainRow.slot(flex::Fixed(recW), flex::Fixed(metaChipH),
                                      flex::AlignSelf::Center, {}, isPick);

    auto specRow = r.row({
        .gap = tagGap,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Center,
        .width = flex::Fixed(specColW),
        .height = flex::Fixed(metaChipH),
        .visible = wideSpecs,
    });
    const auto scaleSlot = specRow.slot(flex::Fixed(scaleChipW), flex::Fixed(metaChipH),
                                        flex::AlignSelf::Center);
    std::array<flex::Slot, ctl::SceneTagList::kMaxTags> sceneSlots{};
    for (int ti = 0; ti < ctl::SceneTagList::kMaxTags; ++ti) {
        const bool vis = (ti < sceneTags.count);
        sceneSlots[static_cast<size_t>(ti)] = specRow.slot(
            flex::Fixed(sceneTagWs[static_cast<size_t>(ti)]),
            flex::Fixed(metaChipH),
            flex::AlignSelf::Center, {}, vis);
    }

    auto sizeBox = r.row({
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Center,
        .width = flex::Fixed(sizeColW),
        .height = flex::Fixed(sizeSz.y),
        .visible = showSize,
    });
    const auto sizeTextSlot = sizeBox.slot(flex::Fixed(std::ceil(sizeSz.x)), flex::Fixed(sizeSz.y),
                                           flex::AlignSelf::Center);

    auto actionRow = r.row({
        .gap = actionGap,
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Center,
        .width = flex::Fixed(rightClusterW),
        .height = flex::Fixed(actionBox),
    });
    const auto pctSlot = actionRow.slot(flex::Fixed(std::ceil(pctSz.x)), flex::Fixed(pctSz.y),
                                        flex::AlignSelf::Center, {}, downloading);
    const auto btnSlot = actionRow.slot(flex::Fixed(actionBox), flex::Fixed(actionBox),
                                        flex::AlignSelf::Center);

    fx.solve(rowRect);

    const flex::Rect rr = rowRect;
    const flex::Rect actionR = actionRow.rect();

    // Row click target (outside right action slot): a cached row selects the
    // model; a remote row starts its download.
    bool rowHovered = false;
    bool rowClicked = false;
    bool rowFocused = false;
    if (!downloading) {
        const ImVec2 hitP0(rr.x, rr.y);
        const ImVec2 hitP1(std::max(hitP0.x + 1.0f, actionR.x - dp(4.0f)), rr.bottom());
        ImGui::SetCursorScreenPos(hitP0);
        rowClicked = ImGui::InvisibleButton("##row_sel", ImVec2(hitP1.x - hitP0.x, hitP1.y - hitP0.y));
        rowHovered = ImGui::IsItemHovered();
        rowFocused = ImGui::IsItemFocused();
        ctl::hoverCursor(rowHovered);
    }

    const bool anyHover = rowHovered || (mouseInPane && ctl::mouseIn(rr.p0(), rr.p1()));
    const float rowHovT = motion::hoverFactor(ImGui::GetID("row_hov"), anyHover && !downloading);
    if (current) {
        const ImU32 fill = (rowHovT > 0.01f) ? motion::mix(t.panelBg, t.container, rowHovT) : t.panelBg;
        const ImU32 border = (rowHovT > 0.01f) ? motion::mix(t.outline, t.outlineStrong, rowHovT) : t.outline;
        dl->AddRectFilled(rr.p0(), rr.p1(), fill, rMd);
        dl->AddRect(rr.p0(), rr.p1(), border, rMd, 0, hairlinePx());
    } else if (rowHovT > 0.01f) {
        dl->AddRectFilled(rr.p0(), rr.p1(), ctl::detail::withAlpha(t.container, rowHovT), rMd);
    }
    if (downloading) {
        const float frac = snap.download_pct < 0
                               ? 0.0f
                               : std::clamp(static_cast<float>(snap.download_pct) / 100.0f, 0.0f, 1.0f);
        if (frac > 0.0f) {
            const float fillW = std::max(dp(8.0f), rr.w * frac);
            dl->PushClipRect(rr.p0(), ImVec2(rr.x + fillW, rr.bottom()), true);
            dl->AddRectFilled(rr.p0(), rr.p1(), ctl::detail::withAlpha(t.accent, 0.08f), rMd);
            dl->AddRectFilled(ImVec2(rr.x, rr.bottom() - dp(2.0f)), ImVec2(rr.x + fillW, rr.bottom()), t.accent);
            dl->PopClipRect();
        }
    }
    if (rowFocused) {
        ctl::detail::focusRing(dl, rr.p0(), rr.p1(), rMd, true);
    }
    if (rowClicked) {
        if (installed) {
            app.setModel(m.name);
        } else {
            app.downloadModel(m.name);
        }
    }

    const flex::Rect nameR = fx.rect(nameSlot);
    const ImU32 nameCol = installed ? t.ink : motion::mix(t.body, t.ink, rowHovT);
    ellipsisTextCentered(dl, sansMed, bodyFs, nameR.x, nameR.y, nameR.bottom(), nameR.w, nameCol, displayName);
    const char* hint = modelHint(m.name);
    if (nameShortened || hint) {
        const bool nameHov = mouseInPane && ctl::mouseIn(nameR.p0(), nameR.p1());
        if (nameHov || rowFocused) {
            std::string tip = nameShortened ? m.name : std::string();
            if (hint) {
                if (!tip.empty()) tip += " — ";
                tip += hint;
            }
            ctl::tooltip(dl, ImGui::GetID("name_tip"), nameR.p0(), nameR.p1(),
                         tip.c_str(), sans, nameHov, rowFocused);
        }
    }

    if (fx.isVisible(recSlot)) {
        const flex::Rect recR = fx.rect(recSlot);
        drawTextCenteredY(dl, sansMed, smallFs, recR.x, recR.y, recR.bottom(), t.pick, recLabel);
    }
    if (fx.isVisible(scaleSlot)) {
        const flex::Rect scaleR = fx.rect(scaleSlot);
        drawTextCenteredY(dl, sansMed, smallFs, scaleR.x, scaleR.y, scaleR.bottom(), t.ink, scaleLabel.c_str());
    }
    for (int ti = 0; ti < sceneTags.count; ++ti) {
        const auto slot = sceneSlots[static_cast<size_t>(ti)];
        if (fx.isVisible(slot)) {
            const flex::Rect sceneR = fx.rect(slot);
            drawTextCenteredY(dl, sans, smallFs, sceneR.x, sceneR.y, sceneR.bottom(),
                              t.body, sceneTags.tags[ti]);
        }
    }
    if (fx.isVisible(sizeTextSlot)) {
        const flex::Rect sizeR = fx.rect(sizeTextSlot);
        drawTextCenteredY(dl, mono, monoFs, sizeR.x,
                          sizeR.y, sizeR.bottom(), t.mute, sizeStr.c_str());
    }

    // Right action column (percentage readout + cancel icon during download)
    if (downloading) {
        if (fx.isVisible(pctSlot)) {
            const flex::Rect pctR = fx.rect(pctSlot);
            drawTextCenteredY(dl, pctFont, monoFs, pctR.x, pctR.y, pctR.bottom(), cancelling ? t.mute : t.accent,
                              pctText.c_str());
        }
        const flex::Rect btnR = fx.rect(btnSlot);
        if (ctl::iconAction(
                dl, ImGui::GetID("cancel_dl"), btnR.p0(), actionBox, "x",
                upix::i18n::tr(cancelling ? upix::i18n::Key::ModelsCancelling : upix::i18n::Key::ModelsCancelDownload),
                sans, dp(12.5f), actionBox * 0.5f, !cancelling, false, true)) {
            app.cancelModelDownload();
        }
    } else if (installed) {
        const flex::Rect btnR = fx.rect(btnSlot);
        if (ctl::confirmButton(dl, ImGui::GetID("del"), nullptr,
                               upix::i18n::tr(upix::i18n::Key::CommonConfirmQ), sansMed, btnR.p0(), btnR.p1(),
                               !current, "trash",
                               current ? nullptr : upix::i18n::tr(upix::i18n::Key::ModelsDelete), dp(14.0f))) {
            app.removeModel(m.name);
        }
        if (current) {
            const bool delHov = mouseInPane && ctl::mouseIn(btnR.p0(), btnR.p1());
            ctl::tooltip(dl, ImGui::GetID("del_cur_tip"), btnR.p0(), btnR.p1(),
                         upix::i18n::tr(upix::i18n::Key::ModelsDeleteCurrentTip), sans, delHov, false);
        }
    } else {
        const bool busyDownloading = !snap.downloading.empty();
        const flex::Rect btnR = fx.rect(btnSlot);
        if (accentIconButton(dl, ImGui::GetID("dl"), btnR.p0(), actionBox, "download",
                             upix::i18n::tr(busyDownloading ? upix::i18n::Key::ModelsBusyDownloadingTip
                                                            : upix::i18n::Key::ModelsDownload),
                             sans, !busyDownloading)) {
            app.downloadModel(m.name);
        }
    }

    ImGui::PopID();
    ImGui::PopID();
}

} // namespace upix::views::models_detail
