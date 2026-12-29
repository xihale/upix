// views/workbench/inspector/export.cpp — Inspector Section 3 (output dir, filename template, policy, toggles).
#include "views/workbench/inspector/internal.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

namespace upix::views::detail {
inline namespace wb {

ExportSectionSlots buildInspectorExport(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                        const ActiveModelInfo& mod, bool sizeModeScale, bool sizeModeCustom,
                                        int previewInW, int previewInH,
                                        const std::expected<upix::ResolvedOutputSize, std::string>& previewResolved) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& snap = *ctx.snap;
    const auto* activeItem = ctx.activeItem;

    static StaticTextCache resetCache, skipTCache, ovTCache, bkTCache, outStaticCache;
    static StaticTextCache tmplLblCache, policyLblCache;

    ExportSectionSlots s;
    s.dirLocked = snap.overwrite_original;
    s.hasCustom = !snap.custom_out_dir.empty();

    const float resetH = dp(32.0f);
    const float dirBoxH = dp(44.0f);
    const float resetW = (s.hasCustom && !s.dirLocked)
        ? (textBasis(resetCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::CommonReset)).x) + dp(18.0f))
        : 0.0f;

    s.outLabel = tr(Key::InspectorFollowOrigDir);
    s.outFont = ctx.sansFont;
    s.outFontPx = ctx.smallFs;
    bool outIsStatic = false;
    if (s.dirLocked) {
        s.outLabel = tr(Key::InspectorOverwriteInPlace);
        outIsStatic = true;
    } else if (s.hasCustom) {
        s.outLabel = snap.custom_out_dir.c_str();
        s.outFont = ctx.monoFont;
        s.outFontPx = ctx.monoFs;
    } else {
        if (snap.has_batch_root) {
            s.outLabel = formatInto(s.outBuf, "upix_{}/", snap.model.empty() ? "out" : snap.model);
            s.outFont = ctx.monoFont;
            s.outFontPx = ctx.monoFs;
        } else {
            outIsStatic = true;
        }
    }
    s.outSz = outIsStatic
        ? outStaticCache.get(s.outFont, s.outFontPx, s.outLabel)
        : calcText(s.outFont, s.outFontPx, s.outLabel);

    s.skipTitle = tr(Key::SettingsForce);
    s.ovTitle = tr(Key::InspectorOverwriteOrig);
    s.bkTitle = tr(Key::InspectorBackupOrig);
    s.skipTSz = skipTCache.get(ctx.sansFont, ctx.bodyFs, s.skipTitle);
    s.ovTSz = ovTCache.get(ctx.sansFont, ctx.bodyFs, s.ovTitle);
    s.bkTSz = snap.overwrite_original ? bkTCache.get(ctx.sansFont, ctx.bodyFs, s.bkTitle) : ImVec2{};
    const ImVec2 tmplLblSz = tmplLblCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::InspectorFilenameTemplate));
    const ImVec2 policyLblSz = policyLblCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::InspectorOverwritePolicy));

    const std::string previewStem = (activeItem && !activeItem->name.empty())
        ? std::filesystem::path(activeItem->name).stem().string()
        : std::string("photo");
    const std::string previewExt = !snap.format.empty()
        ? ("." + (snap.format == "jpeg" ? std::string("jpg") : snap.format))
        : ((activeItem && !activeItem->name.empty() &&
            !upix::infer_format_from_extension(activeItem->name).empty())
               ? std::filesystem::path(activeItem->name).extension().string()
               : std::string(".png"));
    const int safeModScale = std::max(1, mod.scale);
    double previewScale = (sizeModeScale && snap.output_scale > 0.0)
        ? snap.output_scale
        : static_cast<double>(snap.double_upscale ? safeModScale * safeModScale : safeModScale);
    int previewW = static_cast<int>(std::lround(previewInW * previewScale));
    int previewH = static_cast<int>(std::lround(previewInH * previewScale));
    if (previewResolved.has_value()) {
        previewScale = previewResolved->effective_scale;
        previewW = previewResolved->width;
        previewH = previewResolved->height;
    } else if (sizeModeCustom) {
        if (snap.output_width > 0) previewW = snap.output_width;
        if (snap.output_height > 0) previewH = snap.output_height;
    }
    s.tmplPreviewText = snap.filename_template.empty()
        ? (previewStem + "_" + upix::sanitize_model_for_filename(snap.model) + previewExt)
        : (upix::format_output_filename(
               snap.filename_template,
               upix::FilenameTemplateContext{
                   .stem = previewStem,
                   .model = snap.model,
                   .scale = previewScale,
                   .width = previewW,
                   .height = previewH,
               }) + previewExt);
    s.tmplPreviewSz = calcText(ctx.monoFont, ctx.monoFs, s.tmplPreviewText.c_str());

    auto sec3 = body.col({.gap = dp(14.0f)});
    s.accRuleSlot = sec3.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(hairlinePx()),
        .margin = flex::Edges::only(0.0f, 0.0f, 0.0f, dp(2.0f)),
    });

    auto dirBox = sec3.row({
        .padding = flex::Edges::xy(ctx.spSm, 0.0f),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .height = flex::Fixed(dirBoxH),
    });
    s.dirBox = dirBox.handle();
    s.dirIconSlot = dirBox.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    s.dirPathSlot = dirBox.slot(flex::Grow(1.0f).min(dp(28.0f)), flex::Fixed(s.outSz.y));
    s.dirResetSlot = dirBox.slot({
        .width = flex::Fixed(resetW),
        .height = flex::Fixed(resetH),
        .visible = s.hasCustom && !s.dirLocked,
    });

    auto tmplGroup = sec3.col({.gap = dp(6.0f)});
    s.tmplLblSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(tmplLblSz.y));
    s.tmplInSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(dp(34.0f)));
    s.tmplPreviewSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(std::max(ctx.monoFs, s.tmplPreviewSz.y)));

    auto policyGroup = sec3.col({.gap = dp(8.0f)});
    s.policyLblSlot = policyGroup.slot(flex::Auto(), flex::Fixed(policyLblSz.y));
    s.policySegSlot = policyGroup.slot(flex::Auto(), flex::Fixed(ctx.segHCompact));

    const float toggleW = dp(ctl::geom::TOGGLE_W);
    const float toggleH = dp(ctl::geom::TOGGLE_H);
    auto swCol = sec3.col({.gap = dp(2.0f)});
    auto addSwitchRow = [&](ImVec2 tSz, bool vis, flex::Slot& outRow,
                            flex::Slot& outTitle, flex::Slot& outSw) {
        const float rowH = std::max(dp(36.0f), std::max(tSz.y, toggleH) + dp(16.0f));
        auto swRow = swCol.row({
            .gap = ctx.spSm,
            .align = flex::Align::Center,
            .height = flex::Fixed(rowH),
            .visible = vis,
        });
        outRow = swRow.handle();
        outTitle = swRow.slot(flex::Grow(1.0f).min(dp(48.0f)), flex::Fixed(tSz.y));
        outSw = swRow.slot(flex::Fixed(toggleW), flex::Fixed(toggleH));
    };

    addSwitchRow(s.skipTSz, true, s.skipRow, s.skipTitleSlot, s.skipSwSlot);
    addSwitchRow(s.ovTSz, true, s.ovRow, s.ovTitleSlot, s.ovSwSlot);
    addSwitchRow(s.bkTSz, snap.overwrite_original, s.bkRow, s.bkTitleSlot, s.bkSwSlot);

    return s;
}

void drawInspectorExport(const InspectorCtx& ctx, const ExportSectionSlots& s) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& t = geist::tokens();
    const auto& fx = *ctx.fx;
    const auto& snap = *ctx.snap;
    auto& app = *ctx.app;
    ImDrawList* dl = ctx.dl;

    const flex::Rect accRuleR = fx.rect(s.accRuleSlot);
    const flex::Rect dirBoxR = fx.rect(s.dirBox);
    const flex::Rect dirIconR = fx.rect(s.dirIconSlot);
    const flex::Rect dirPathR = fx.rect(s.dirPathSlot);
    const flex::Rect dirResetR = fx.rect(s.dirResetSlot);
    const flex::Rect tmplLblR = fx.rect(s.tmplLblSlot);
    const flex::Rect tmplInR = fx.rect(s.tmplInSlot);
    const flex::Rect tmplPreviewR = fx.rect(s.tmplPreviewSlot);
    const flex::Rect policyLblR = fx.rect(s.policyLblSlot);
    const flex::Rect policySegR = fx.rect(s.policySegSlot);
    const flex::Rect skipRowR = fx.rect(s.skipRow);
    const flex::Rect skipTitleR = fx.rect(s.skipTitleSlot);
    const flex::Rect skipSwR = fx.rect(s.skipSwSlot);
    const flex::Rect ovRowR = fx.rect(s.ovRow);
    const flex::Rect ovTitleR = fx.rect(s.ovTitleSlot);
    const flex::Rect ovSwR = fx.rect(s.ovSwSlot);
    const flex::Rect bkRowR = fx.rect(s.bkRow);
    const flex::Rect bkTitleR = fx.rect(s.bkTitleSlot);
    const flex::Rect bkSwR = fx.rect(s.bkSwSlot);

    ctl::hairlineRule(dl, accRuleR.x, accRuleR.right(), accRuleR.y, t.outline);

    {
        const bool resetVis = fx.isVisible(s.dirResetSlot);
        const float hitRight = resetVis ? (dirResetR.x - dp(4.0f)) : (dirBoxR.right() - ctx.spSm);
        const ImVec2 hitP0 = snapPt(dirBoxR.p0());
        const ImVec2 hitP1 = snapPt(std::max(hitP0.x + dp(8.0f), hitRight), dirBoxR.bottom());

        bool dirPathClicked = false;
        bool dirPathHov = false;
        if (!s.dirLocked) {
            ImGui::SetCursorScreenPos(hitP0);
            dirPathClicked = ImGui::InvisibleButton("##dir_box_hit", ImVec2(hitP1.x - hitP0.x, hitP1.y - hitP0.y));
            dirPathHov = ImGui::IsItemHovered();
            ctl::hoverCursor(dirPathHov);
        }
        const bool dirAnyHov = !s.dirLocked && ctl::mouseIn(dirBoxR.p0(), dirBoxR.p1());
        const float dirPathHovT = motion::hoverFactor(ImGui::GetID("##dir_path_hov"), dirPathHov);
        const float dirBorderHovT = motion::hoverFactor(ImGui::GetID("##dir_border_hov"), dirAnyHov);

        const ImU32 dirFill = motion::mix(t.surface, ctx.dark ? t.high : t.container, dirPathHovT);
        const ImU32 dirBorder = motion::mix(t.outline, t.outlineStrong, dirBorderHovT);
        dl->AddRectFilled(dirBoxR.p0(), dirBoxR.p1(), dirFill, ctx.rMd);
        dl->AddRect(dirBoxR.p0(), dirBoxR.p1(), dirBorder, ctx.rMd, 0, hairlinePx());
        drawIcon(dl, "export", dirIconR.center(), dp(15.0f),
                 s.dirLocked ? t.faint : motion::mix(t.mute, t.ink, dirPathHovT));
        drawTextFit(dl, s.outFont, s.outFontPx, dirPathR,
                    s.dirLocked ? t.faint : motion::mix(t.body, t.ink, dirPathHovT), s.outLabel, s.outSz.x);
        if (!s.dirLocked && (s.hasCustom || s.outSz.x > dirPathR.w)) {
            ctl::tooltip(dl, ImGui::GetID("##dir_path_tip"), hitP0, hitP1, s.outLabel,
                         ctx.sansFont, dirPathHov, false);
        }

        if (resetVis) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##reset_outdir"), tr(Key::CommonReset), ctx.sansFont,
                                     dirResetR.p0(), dirResetR.p1())) {
                app.setCustomOutDir("");
            }
            ctx.ensureVisibleOnFocus(dirResetR);
        }
        if (dirPathClicked) {
            SDL_ShowOpenFolderDialog(onFileDialog, ctx.dlgOutDir, ctx.window, nullptr, false);
        }
    }

    {
        const bool tmplDisabled = s.dirLocked || ctx.isRunning;
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, tmplLblR.x, tmplLblR.y, tmplLblR.bottom(),
                          tmplDisabled ? t.faint : t.body, tr(Key::InspectorFilenameTemplate));

        static char tmplBuf[256] = {};
        static std::string tmplSynced;
        const ImVec2 inP0 = snapPt(tmplInR.p0());
        const ImVec2 inP1 = snapPt(tmplInR.p1());
        const float rInput = dp(geist::radius::MD);
        const float padX = dp(10.0f);
        const float textPx = snapFontPx(ctx.monoFs);
        const float padY = std::max(0.0f, (inP1.y - inP0.y - textPx) * 0.5f);

        if (tmplSynced != snap.filename_template) {
            const size_t n = std::min(snap.filename_template.size(), sizeof(tmplBuf) - 1);
            std::memcpy(tmplBuf, snap.filename_template.data(), n);
            tmplBuf[n] = '\0';
            tmplSynced = snap.filename_template;
        }

        dl->AddRectFilled(inP0, inP1, tmplDisabled ? t.container : t.surface, rInput);
        ImGui::SetCursorScreenPos(ImVec2(inP0.x + padX, inP0.y));
        if (ctx.monoFont) ImGui::PushFont(ctx.monoFont, textPx);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, tmplDisabled ? t.faint : t.ink);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, t.faint);
        ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, t.accentSoft);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, padY));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::SetNextItemWidth(std::max(dp(24.0f), (inP1.x - inP0.x) - padX * 2.0f));
        const bool gate = tmplDisabled || ctl::menuLayerActive();
        if (gate) ImGui::BeginDisabled();
        if (ImGui::InputTextWithHint("##filename_template_in",
                                     tr(Key::InspectorFilenameTemplateHint),
                                     tmplBuf, sizeof(tmplBuf))) {
            tmplSynced = tmplBuf;
            app.setFilenameTemplate(tmplSynced);
        }
        if (gate) ImGui::EndDisabled();
        const bool focused = !gate && (ImGui::IsItemActive() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible));
        const bool hovered = !gate && (ImGui::IsItemHovered() || ctl::mouseIn(inP0, inP1));
        ctl::hoverCursor(hovered, ctl::HitKind::text);
        const float hovT = motion::hoverFactor(ImGui::GetID("##tmpl_hov"), hovered && !focused);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(5);
        if (ctx.monoFont) ImGui::PopFont();
        ctx.ensureVisibleOnFocus(tmplInR);

        if (focused) {
            ctl::detail::inputFocusHalo(dl, inP0, inP1, rInput, true);
        } else {
            dl->AddRect(inP0, inP1,
                        tmplDisabled ? t.outline : motion::mix(t.outlineInput, t.mute, hovT * 0.45f),
                        rInput, 0, hairlinePx());
        }

        drawTextFit(dl, ctx.monoFont, ctx.monoFs, tmplPreviewR,
                    tmplDisabled ? t.faint : t.mute, s.tmplPreviewText.c_str(), s.tmplPreviewSz.x);
    }

    {
        const bool policyLocked = s.dirLocked || ctx.isRunning;
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, policyLblR.x, policyLblR.y, policyLblR.bottom(),
                          policyLocked ? t.faint : t.body, tr(Key::InspectorOverwritePolicy));
        const char* policyLabels[3] = {
            tr(Key::InspectorPolicyOverwrite),
            tr(Key::InspectorPolicySkip),
            tr(Key::InspectorPolicyRename),
        };
        int policyIdx = 0;
        if (snap.overwrite_policy == upix::OverwritePolicy::Skip) policyIdx = 1;
        else if (snap.overwrite_policy == upix::OverwritePolicy::Rename) policyIdx = 2;
        if (ctl::segmented(dl, ImGui::GetID("##overwrite_policy"), policySegR.p0(), policySegR.size(),
                           policyLabels, 3, policyIdx, ctx.sansFont, ctx.smallFs, policyLocked, true)) {
            const upix::OverwritePolicy policies[3] = {
                upix::OverwritePolicy::Overwrite,
                upix::OverwritePolicy::Skip,
                upix::OverwritePolicy::Rename,
            };
            app.setOverwritePolicy(policies[policyIdx]);
        }
        ctx.ensureVisibleOnFocus(policySegR);
    }

    const float rowHoverPadX = dp(10.0f);
    auto drawSwitchRow = [&](const char* hitId, const char* hovId, const char* swId,
                             const flex::Rect& rowR, const flex::Rect& titleR, const flex::Rect& swR,
                             const char* title, float titleW, bool currentVal) -> std::pair<bool, bool> {
        const ImVec2 r0 = snapPt(rowR.x - rowHoverPadX, rowR.y);
        const ImVec2 r1 = snapPt(rowR.right() + rowHoverPadX, rowR.bottom());
        bool lblClicked = false;
        bool lblHov = false;
        if (!ctx.isRunning) {
            const float hitW = std::max(dp(16.0f), swR.x - r0.x);
            ImGui::SetCursorScreenPos(r0);
            lblClicked = ImGui::InvisibleButton(hitId, ImVec2(hitW, r1.y - r0.y));
            lblHov = ImGui::IsItemHovered();
        }
        const bool rowHov = !ctx.isRunning && (lblHov || ctl::mouseIn(r0, r1));
        ctl::hoverCursor(rowHov);
        const float hovT = motion::hoverFactor(ImGui::GetID(hovId), rowHov);
        if (hovT > 0.01f) {
            ctl::hoverWashAlpha(dl, r0, r1, ctx.rMd, hovT, ctx.dark ? 0.05f : 0.04f);
        }
        drawTextFit(dl, ctx.sansFont, ctx.bodyFs, titleR, !ctx.isRunning ? t.ink : t.mute, title, titleW);
        bool nextVal = currentVal;
        const bool toggled = ctl::toggleSwitch(dl, ImGui::GetID(swId), swR.p0(), nextVal, !ctx.isRunning);
        ctx.ensureVisibleOnFocus(swR);
        if (lblClicked) {
            nextVal = !currentVal;
        }
        return {toggled || lblClicked, nextVal};
    };

    if (const auto [changed, nextSkip] = drawSwitchRow("##skip_lbl_hit", "##skip_lbl_hov", "##sw_skip_upscaled",
                                                        skipRowR, skipTitleR, skipSwR, s.skipTitle, s.skipTSz.x,
                                                        !snap.force);
        changed && nextSkip != !snap.force) {
        app.setForce(!nextSkip);
    }

    if (const auto [changed, nextOv] = drawSwitchRow("##ov_lbl_hit", "##ov_lbl_hov", "##sw_overwrite",
                                                      ovRowR, ovTitleR, ovSwR, s.ovTitle, s.ovTSz.x,
                                                      snap.overwrite_original);
        changed && nextOv != snap.overwrite_original) {
        app.setOverwriteOriginal(nextOv);
        if (nextOv) app.setBackupOriginal(true);
    }

    if (fx.isVisible(s.bkSwSlot)) {
        if (const auto [changed, nextBk] = drawSwitchRow("##bk_lbl_hit", "##bk_lbl_hov", "##sw_backup",
                                                          bkRowR, bkTitleR, bkSwR, s.bkTitle, s.bkTSz.x,
                                                          snap.backup_original);
            changed && nextBk != snap.backup_original) {
            app.setBackupOriginal(nextBk);
        }
    }
}

} // namespace wb
} // namespace upix::views::detail
