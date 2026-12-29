// views/workbench/inspector/presets.cpp — Inspector Section 0 (workflow presets).
#include "views/workbench/inspector/internal.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

PresetsSectionSlots buildInspectorPresets(upix::ui::flex::Container& body, const InspectorCtx& ctx) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& snap = *ctx.snap;
    auto& state = *ctx.state;

    static StaticTextCache hdr0Cache;
    PresetsSectionSlots s;

    for (const auto& preset : snap.presets) {
        if (!snap.active_preset_id.empty() && preset.id == snap.active_preset_id) {
            s.activePreset = &preset;
            break;
        }
    }
    s.presetHasActive = (s.activePreset != nullptr);
    s.presetIsCustom = s.presetHasActive && !s.activePreset->builtin;
    s.presetIsBuiltin = s.presetHasActive && s.activePreset->builtin;

    if (ctx.isRunning) {
        state.presetSaveAsOpen = false;
        state.presetRenameOpen = false;
        state.presetSaveAsError.clear();
        state.presetRenameTargetId.clear();
        state.presetDeleteConfirmOpen = false;
        state.presetDeleteTargetId.clear();
    }
    if (state.presetDeleteConfirmOpen &&
        (!s.presetIsCustom || s.activePreset->id != state.presetDeleteTargetId)) {
        state.presetDeleteConfirmOpen = false;
        state.presetDeleteTargetId.clear();
    }
    if (state.presetRenameOpen &&
        (!s.presetIsCustom || s.activePreset->id != state.presetRenameTargetId)) {
        state.presetRenameOpen = false;
        state.presetRenameTargetId.clear();
        state.presetSaveAsError.clear();
    }

    s.presetCanSave = !ctx.isRunning && s.presetIsCustom && snap.preset_modified;
    s.presetCanReset = !ctx.isRunning && s.presetHasActive && snap.preset_modified;
    s.presetCanRename = !ctx.isRunning && s.presetIsCustom;
    s.presetCanDelete = !ctx.isRunning && s.presetIsCustom;
    s.showDeleteConfirm = !ctx.isRunning && state.presetDeleteConfirmOpen &&
                          s.presetIsCustom && s.activePreset->id == state.presetDeleteTargetId;
    const bool presetNameFormOpen = !ctx.isRunning && (state.presetSaveAsOpen || state.presetRenameOpen);
    s.presetModText = snap.preset_modified ? tr(Key::InspectorPresetModified) : nullptr;

    const ImVec2 hdr0Sz = hdr0Cache.get(ctx.mediumFont, ctx.smallFs, tr(Key::InspectorSecPreset));
    const float hdr0RightH = s.presetModText ? calcText(ctx.mediumFont, ctx.smallFs, s.presetModText).y : 0.0f;
    const float hdr0H = std::max({ctx.smallFs, hdr0Sz.y, hdr0RightH});
    s.presetErrSz = !state.presetSaveAsError.empty()
        ? calcText(ctx.sansFont, ctx.labelFs, state.presetSaveAsError.c_str())
        : ImVec2{};
    const float presetSaveW = calcText(ctx.sansFont, ctx.labelFs, tr(Key::InspectorPresetSave)).x + dp(14.0f);
    const float presetSaveAsW = calcText(ctx.sansFont, ctx.labelFs, tr(Key::InspectorPresetSaveAs)).x + dp(14.0f);
    const float presetResetW = calcText(ctx.sansFont, ctx.labelFs, tr(Key::CommonReset)).x + dp(14.0f);
    const float presetRenameW = s.presetIsCustom
        ? (calcText(ctx.sansFont, ctx.labelFs, tr(Key::InspectorPresetRename)).x + dp(14.0f))
        : 0.0f;
    s.presetDelPrompt = s.showDeleteConfirm
        ? formatKeyInto(s.presetDelPromptBuf, Key::InspectorPresetDeleteConfirmFmt, s.activePreset->name)
        : "";
    s.delPromptSz = s.showDeleteConfirm ? calcText(ctx.sansFont, ctx.labelFs, s.presetDelPrompt) : ImVec2{};
    const ImVec2 delConfirmBtnSz = s.showDeleteConfirm
        ? calcText(ctx.sansFont, ctx.labelFs, tr(Key::InspectorPresetDeleteConfirm))
        : ImVec2{};
    const ImVec2 delCancelBtnSz = s.showDeleteConfirm
        ? calcText(ctx.sansFont, ctx.labelFs, tr(Key::ModelsCancel))
        : ImVec2{};
    const float delConfirmBtnW = std::max(dp(50.0f), textBasis(delConfirmBtnSz.x) + dp(14.0f));
    const float delCancelBtnW = std::max(dp(50.0f), textBasis(delCancelBtnSz.x) + dp(14.0f));

    auto sec0 = body.col({.gap = dp(10.0f)});
    s.hdrSlot = sec0.slot(flex::Auto(), flex::Fixed(hdr0H));
    s.selSlot = sec0.slot(flex::Auto(), flex::Fixed(dp(36.0f)));
    s.presetActH = dp(28.0f);

    auto presetActRow = sec0.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .visible = !s.showDeleteConfirm,
    });
    s.actRow = presetActRow.handle();
    s.saveSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetSaveW)), flex::Fixed(s.presetActH));
    s.saveAsSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetSaveAsW)), flex::Fixed(s.presetActH));
    s.resetSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetResetW)), flex::Fixed(s.presetActH));
    s.renameSlot = presetActRow.slot({
        .width = flex::Grow(std::max(1.0f, presetRenameW)),
        .height = flex::Fixed(s.presetActH),
        .visible = s.presetIsCustom,
    });
    s.delSlot = presetActRow.slot(flex::Fixed(s.presetActH), flex::Fixed(s.presetActH));

    auto presetDelConfirmRow = sec0.row({
        .padding = flex::Edges::xy(dp(8.0f), dp(5.0f)),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .visible = s.showDeleteConfirm,
    });
    s.delConfirmRow = presetDelConfirmRow.handle();
    s.delPromptSlot = presetDelConfirmRow.slot(
        flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(std::max(ctx.labelFs, s.delPromptSz.y)));
    s.delConfirmBtnSlot = presetDelConfirmRow.slot(
        flex::Fixed(delConfirmBtnW), flex::Fixed(dp(24.0f)));
    s.delCancelBtnSlot = presetDelConfirmRow.slot(
        flex::Fixed(delCancelBtnW), flex::Fixed(dp(24.0f)));

    auto presetSaveAsCol = sec0.col({
        .gap = dp(6.0f),
        .visible = presetNameFormOpen,
    });
    s.saveAsCol = presetSaveAsCol.handle();
    s.nameInSlot = presetSaveAsCol.slot(flex::Auto(), flex::Fixed(dp(32.0f)));
    auto presetSaveAsBtnRow = presetSaveAsCol.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
    });
    s.confirmSaveSlot = presetSaveAsBtnRow.slot(flex::Grow(1.0f), flex::Fixed(s.presetActH));
    s.cancelSaveSlot = presetSaveAsBtnRow.slot(flex::Grow(1.0f), flex::Fixed(s.presetActH));
    s.saveAsErrSlot = presetSaveAsCol.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(std::max(ctx.labelFs, s.presetErrSz.y)),
        .visible = !state.presetSaveAsError.empty(),
    });
    s.ruleSlot = sec0.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(hairlinePx()),
        .margin = flex::Edges::only(0.0f, dp(4.0f), 0.0f, 0.0f),
    });

    return s;
}

void drawInspectorPresets(const InspectorCtx& ctx, const PresetsSectionSlots& s) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& t = geist::tokens();
    const auto& fx = *ctx.fx;
    const auto& snap = *ctx.snap;
    auto& app = *ctx.app;
    auto& state = *ctx.state;
    ImDrawList* dl = ctx.dl;

    const flex::Rect presetHdrR = fx.rect(s.hdrSlot);
    const flex::Rect presetSelR = fx.rect(s.selSlot);
    const flex::Rect presetSaveR = fx.rect(s.saveSlot);
    const flex::Rect presetSaveAsR = fx.rect(s.saveAsSlot);
    const flex::Rect presetResetR = fx.rect(s.resetSlot);
    const flex::Rect presetRenameR = fx.rect(s.renameSlot);
    const flex::Rect presetDelR = fx.rect(s.delSlot);
    const flex::Rect presetDelBarR = fx.rect(s.delConfirmRow);
    const flex::Rect presetDelPromptR = fx.rect(s.delPromptSlot);
    const flex::Rect presetDelConfirmBtnR = fx.rect(s.delConfirmBtnSlot);
    const flex::Rect presetDelCancelBtnR = fx.rect(s.delCancelBtnSlot);
    const flex::Rect presetNameInR = fx.rect(s.nameInSlot);
    const flex::Rect presetConfirmSaveR = fx.rect(s.confirmSaveSlot);
    const flex::Rect presetCancelSaveR = fx.rect(s.cancelSaveSlot);
    const flex::Rect presetSaveAsErrR = fx.rect(s.saveAsErrSlot);
    const flex::Rect presetRuleR = fx.rect(s.ruleSlot);

    ctl::eyebrowHeader(dl, ctx.mediumFont, presetHdrR.p0(), presetHdrR.w, tr(Key::InspectorSecPreset),
                       s.presetModText, t.mute, t.accent);

    std::vector<std::string> presetLabelsStorage;
    std::vector<const char*> presetLabels;
    std::vector<std::string> presetIds;
    presetLabelsStorage.reserve(snap.presets.size() + 1);
    presetIds.reserve(snap.presets.size() + 1);
    presetLabelsStorage.emplace_back(tr(Key::InspectorPresetNone));
    presetIds.emplace_back();
    int presetIdx = 0;
    for (const auto& preset : snap.presets) {
        if (preset.builtin) {
            presetLabelsStorage.push_back(preset.name + " · " + tr(Key::InspectorPresetBuiltin));
        } else {
            presetLabelsStorage.push_back(preset.name);
        }
        presetIds.push_back(preset.id);
        if (s.presetHasActive && preset.id == snap.active_preset_id) {
            presetIdx = static_cast<int>(presetIds.size()) - 1;
        }
    }
    presetLabels.reserve(presetLabelsStorage.size());
    for (const auto& label : presetLabelsStorage) presetLabels.push_back(label.c_str());

    if (!presetLabels.empty() &&
        ctl::selectField(dl, ImGui::GetID("##preset_select"), presetSelR.p0(), presetSelR.size(),
                         presetLabels.data(), static_cast<int>(presetLabels.size()), presetIdx,
                         ctx.sansFont, !ctx.isRunning, ctx.smallFs)) {
        const auto chosen = static_cast<size_t>(presetIdx);
        if (chosen < presetIds.size()) {
            if (presetIds[chosen].empty()) {
                app.detachPreset();
            } else {
                app.applyPreset(presetIds[chosen]);
            }
            state.presetSaveAsOpen = false;
            state.presetRenameOpen = false;
            state.presetSaveAsError.clear();
            state.presetRenameTargetId.clear();
            state.presetDeleteConfirmOpen = false;
            state.presetDeleteTargetId.clear();
        }
    }
    ctx.ensureVisibleOnFocus(presetSelR);

    const bool mouseInInsp = !ctx.mouseOutsideScroll && !ctx.modal && !ctl::menuLayerActive();

    if (fx.isVisible(s.actRow)) {
        if (ctl::secondaryButton(dl, ImGui::GetID("##preset_save"), tr(Key::InspectorPresetSave), ctx.sansFont,
                                 presetSaveR.p0(), presetSaveR.p1(), nullptr, s.presetCanSave, false, ctx.labelFs)) {
            app.saveActivePreset();
        }
        if (s.presetIsBuiltin && !ctx.isRunning) {
            const bool saveRoHov = mouseInInsp && ctl::mouseIn(presetSaveR.p0(), presetSaveR.p1());
            ctl::tooltip(dl, ImGui::GetID("##preset_save_ro_tip"), presetSaveR.p0(), presetSaveR.p1(),
                         tr(Key::InspectorPresetBuiltinReadOnlyTip), ctx.sansFont, saveRoHov, false);
        }
        ctx.ensureVisibleOnFocus(presetSaveR);

        if (ctl::secondaryButton(dl, ImGui::GetID("##preset_save_as"), tr(Key::InspectorPresetSaveAs), ctx.sansFont,
                                 presetSaveAsR.p0(), presetSaveAsR.p1(), nullptr, !ctx.isRunning, false, ctx.labelFs)) {
            state.presetSaveAsOpen = !state.presetSaveAsOpen;
            state.presetRenameOpen = false;
            state.presetRenameTargetId.clear();
            state.presetDeleteConfirmOpen = false;
            state.presetDeleteTargetId.clear();
            state.presetSaveAsError.clear();
            if (state.presetSaveAsOpen) {
                state.presetNameBuf[0] = '\0';
                state.presetSaveAsFocus = true;
            }
        }
        ctx.ensureVisibleOnFocus(presetSaveAsR);

        if (ctl::secondaryButton(dl, ImGui::GetID("##preset_reset"), tr(Key::CommonReset), ctx.sansFont,
                                 presetResetR.p0(), presetResetR.p1(), nullptr, s.presetCanReset, false, ctx.labelFs)) {
            app.resetActivePreset();
        }
        ctx.ensureVisibleOnFocus(presetResetR);

        if (fx.isVisible(s.renameSlot)) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##preset_rename"), tr(Key::InspectorPresetRename), ctx.sansFont,
                                     presetRenameR.p0(), presetRenameR.p1(), nullptr, s.presetCanRename, false, ctx.labelFs)) {
                state.presetRenameOpen = !state.presetRenameOpen;
                state.presetSaveAsOpen = false;
                state.presetDeleteConfirmOpen = false;
                state.presetDeleteTargetId.clear();
                state.presetSaveAsError.clear();
                if (state.presetRenameOpen && s.activePreset && !s.activePreset->builtin) {
                    state.presetRenameTargetId = s.activePreset->id;
                    const size_t copyN = std::min(s.activePreset->name.size(), sizeof(state.presetNameBuf) - 1);
                    std::memcpy(state.presetNameBuf, s.activePreset->name.data(), copyN);
                    state.presetNameBuf[copyN] = '\0';
                    state.presetSaveAsFocus = true;
                } else {
                    state.presetRenameTargetId.clear();
                }
            }
            ctx.ensureVisibleOnFocus(presetRenameR);
        }

        if (ctl::iconAction(dl, ImGui::GetID("##preset_delete"), presetDelR.p0(), s.presetActH,
                            "trash", s.presetCanDelete ? tr(Key::InspectorPresetDeleteTip) : nullptr,
                            ctx.sansFont, dp(14.0f), ctx.rMd, s.presetCanDelete, true, true)) {
            if (s.activePreset && !s.activePreset->builtin) {
                state.presetDeleteConfirmOpen = true;
                state.presetDeleteTargetId = s.activePreset->id;
                state.presetSaveAsOpen = false;
                state.presetRenameOpen = false;
                state.presetRenameTargetId.clear();
                state.presetSaveAsError.clear();
            }
        }
        if (s.presetIsBuiltin && !ctx.isRunning) {
            const bool delRoHov = mouseInInsp && ctl::mouseIn(presetDelR.p0(), presetDelR.p1());
            ctl::tooltip(dl, ImGui::GetID("##preset_del_ro_tip"), presetDelR.p0(), presetDelR.p1(),
                         tr(Key::InspectorPresetBuiltinReadOnlyTip), ctx.sansFont, delRoHov, false);
        }
        ctx.ensureVisibleOnFocus(presetDelR);
    } else if (fx.isVisible(s.delConfirmRow)) {
        dl->AddRectFilled(presetDelBarR.p0(), presetDelBarR.p1(), t.dangerBg, ctx.rMd);
        dl->AddRect(presetDelBarR.p0(), presetDelBarR.p1(), t.errorBorder, ctx.rMd, 0, hairlinePx());
        drawTextFit(dl, ctx.sansFont, ctx.labelFs, presetDelPromptR, t.error, s.presetDelPrompt, s.delPromptSz.x);
        const bool confirmDel = ctl::secondaryButton(
            dl, ImGui::GetID("##preset_del_confirm"), tr(Key::InspectorPresetDeleteConfirm), ctx.sansFont,
            presetDelConfirmBtnR.p0(), presetDelConfirmBtnR.p1(), nullptr, !ctx.isRunning, true, ctx.labelFs);
        ctx.ensureVisibleOnFocus(presetDelConfirmBtnR);
        const bool cancelDel = ctl::secondaryButton(
            dl, ImGui::GetID("##preset_del_cancel"), tr(Key::ModelsCancel), ctx.sansFont,
            presetDelCancelBtnR.p0(), presetDelCancelBtnR.p1(), nullptr, !ctx.isRunning, false, ctx.labelFs);
        ctx.ensureVisibleOnFocus(presetDelCancelBtnR);

        if (confirmDel && s.activePreset && !s.activePreset->builtin) {
            app.deletePreset(s.activePreset->id);
            state.presetDeleteConfirmOpen = false;
            state.presetDeleteTargetId.clear();
        } else if (cancelDel || (!ctx.modal && !ctl::menuLayerActive() &&
                   ctl::modalDismiss(ImGui::GetID("##preset_del_esc"), {.onEscape = true}))) {
            state.presetDeleteConfirmOpen = false;
            state.presetDeleteTargetId.clear();
        }
    }

    if (fx.isVisible(s.saveAsCol)) {
        const ImVec2 inP0 = snapPt(presetNameInR.p0());
        const ImVec2 inP1 = snapPt(presetNameInR.p1());
        const float rInput = dp(geist::radius::MD);
        const float padX = dp(10.0f);
        const float textPx = snapFontPx(ctx.smallFs);
        const float padY = std::max(0.0f, (inP1.y - inP0.y - textPx) * 0.5f);

        dl->AddRectFilled(inP0, inP1, t.surface, rInput);
        ImGui::SetCursorScreenPos(ImVec2(inP0.x + padX, inP0.y));
        if (ctx.sansFont) ImGui::PushFont(ctx.sansFont, textPx);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, t.ink);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, t.faint);
        ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, t.accentSoft);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, padY));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::SetNextItemWidth(std::max(dp(24.0f), (inP1.x - inP0.x) - padX * 2.0f));
        if (state.presetSaveAsFocus) {
            ImGui::SetKeyboardFocusHere();
            state.presetSaveAsFocus = false;
        }
        const bool gate = ctx.isRunning || ctl::menuLayerActive();
        if (gate) ImGui::BeginDisabled();
        char prevNameBuf[sizeof(state.presetNameBuf)] = {};
        std::memcpy(prevNameBuf, state.presetNameBuf, sizeof(prevNameBuf));
        const bool enterPressed = ImGui::InputTextWithHint(
            "##preset_name_in", tr(Key::InspectorPresetNameHint),
            state.presetNameBuf, sizeof(state.presetNameBuf),
            ImGuiInputTextFlags_EnterReturnsTrue);
        if (std::strcmp(prevNameBuf, state.presetNameBuf) != 0) {
            state.presetSaveAsError.clear();
        }
        if (gate) ImGui::EndDisabled();
        const bool focused = !gate && (ImGui::IsItemActive() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible));
        const bool hovered = !gate && (ImGui::IsItemHovered() || ctl::mouseIn(inP0, inP1));
        ctl::hoverCursor(hovered, ctl::HitKind::text);
        const float hovT = motion::hoverFactor(ImGui::GetID("##preset_name_hov"), hovered && !focused);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(5);
        if (ctx.sansFont) ImGui::PopFont();
        ctx.ensureVisibleOnFocus(presetNameInR);

        if (focused) {
            ctl::detail::inputFocusHalo(dl, inP0, inP1, rInput, true);
        } else {
            dl->AddRect(inP0, inP1, motion::mix(t.outlineInput, t.mute, hovT * 0.45f), rInput, 0, hairlinePx());
        }

        const char* confirmLabel = state.presetRenameOpen
            ? tr(Key::InspectorPresetRename)
            : tr(Key::InspectorPresetSave);
        const bool saveClicked = ctl::secondaryButton(
            dl, ImGui::GetID("##preset_save_as_confirm"), confirmLabel, ctx.sansFont,
            presetConfirmSaveR.p0(), presetConfirmSaveR.p1(), nullptr, !ctx.isRunning, false, ctx.labelFs);
        const bool cancelClicked = ctl::secondaryButton(
            dl, ImGui::GetID("##preset_save_as_cancel"), tr(Key::ModelsCancel), ctx.sansFont,
            presetCancelSaveR.p0(), presetCancelSaveR.p1(), nullptr, !ctx.isRunning, false, ctx.labelFs);

        if (enterPressed || saveClicked) {
            std::string err;
            const bool ok = state.presetRenameOpen
                ? app.renamePreset(state.presetRenameTargetId, state.presetNameBuf, &err)
                : app.savePresetAs(state.presetNameBuf, &err);
            if (ok) {
                state.presetSaveAsOpen = false;
                state.presetRenameOpen = false;
                state.presetRenameTargetId.clear();
                state.presetSaveAsError.clear();
                state.presetNameBuf[0] = '\0';
            } else {
                state.presetSaveAsError = std::move(err);
            }
        } else if (cancelClicked || (!ctx.modal && !ctl::menuLayerActive() &&
                   ctl::modalDismiss(ImGui::GetID("##preset_save_as_esc"), {.onEscape = true}))) {
            state.presetSaveAsOpen = false;
            state.presetRenameOpen = false;
            state.presetRenameTargetId.clear();
            state.presetSaveAsError.clear();
        }

        if (fx.isVisible(s.saveAsErrSlot)) {
            drawTextFit(dl, ctx.sansFont, ctx.labelFs, presetSaveAsErrR, t.error,
                        state.presetSaveAsError.c_str(), s.presetErrSz.x);
        }
    }

    ctl::hairlineRule(dl, presetRuleR.x, presetRuleR.right(), presetRuleR.y, t.outline);
}

} // namespace wb
} // namespace upix::views::detail
