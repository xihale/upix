// views/workbench/inspector.cpp — Right-hand scrollable parameter inspector and sticky CTA dock.
#include "app/clipboard.hpp"
#include "views/workbench/internal.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

namespace {

struct ActiveModelInfo {
    const char* displayShort = nullptr;
    const char* scene = "";
    int scale = 4;
    bool recommended = false;
    bool installed = false;
    bool downloading = false;
    std::string size;
};

ActiveModelInfo inspectActiveModel(const upix::gui::Snapshot& snap) {
    ActiveModelInfo info;
    info.displayShort = snap.model.empty()
        ? upix::i18n::tr(upix::i18n::Key::WbErrSelectModel)
        : snap.model.c_str();
    auto scan = [&](const std::vector<upix::gui::ModelItem>& list, bool installedFlag) {
        for (const auto& m : list) {
            if (m.name == snap.model) {
                if (!m.short_name.empty()) info.displayShort = m.short_name.c_str();
                info.scene = m.scene.c_str();
                info.scale = std::max(1, m.scale);
                info.recommended = m.recommended;
                info.installed = installedFlag;
                info.size = m.size;
                return true;
            }
        }
        return false;
    };
    if (!scan(snap.installed, true)) {
        scan(snap.remote, false);
    }
    info.downloading = (!snap.model.empty() && snap.downloading == snap.model && snap.download_pct >= 0);
    return info;
}

struct OutputFormatSpec {
    std::string_view effectiveFmt;
    bool showBitDepth = false;
    bool showPngLevel = false;
    bool showWebpLossless = false;
    bool showWebpMethod = false;
    bool showQuality = false;
    bool showJpegChroma = false;
    bool showAvifChroma = false;
    bool showSpeed = false;
};

OutputFormatSpec resolveOutputFormat(const upix::gui::Snapshot& snap,
                                     const upix::gui::InputItem* activeItem) {
    OutputFormatSpec spec;
    const bool isFollow = (!snap.overwrite_original && snap.format.empty());
    const char* inferredFmt = (isFollow && !snap.inputs.empty()) ? inferInputFormatLabel(activeItem) : "";
    if (!snap.overwrite_original) {
        if (!isFollow) {
            spec.effectiveFmt = snap.format;
        } else if (std::string_view(inferredFmt) == "PNG") {
            spec.effectiveFmt = "png";
        } else if (std::string_view(inferredFmt) == "JPEG") {
            spec.effectiveFmt = "jpg";
        } else if (std::string_view(inferredFmt) == "WebP") {
            spec.effectiveFmt = "webp";
        } else if (std::string_view(inferredFmt) == "GIF") {
            spec.effectiveFmt = "gif";
        } else if (std::string_view(inferredFmt) == "AVIF") {
            spec.effectiveFmt = "avif";
        } else if (std::string_view(inferredFmt) == "TIFF") {
            spec.effectiveFmt = "tiff";
        } else if (std::string_view(inferredFmt) == "BMP") {
            spec.effectiveFmt = "bmp";
        }
    }

    const bool isPng = (spec.effectiveFmt == "png");
    const bool isJpeg = (spec.effectiveFmt == "jpg" || spec.effectiveFmt == "jpeg");
    const bool isWebp = (spec.effectiveFmt == "webp");
    const bool isAvif = (spec.effectiveFmt == "avif");

    spec.showBitDepth = !snap.overwrite_original && upix::format_supports_16bit(spec.effectiveFmt);
    spec.showPngLevel = isPng;
    spec.showWebpLossless = isWebp;
    spec.showWebpMethod = isWebp;
    spec.showQuality = isJpeg || (isWebp && !snap.webp_lossless) || isAvif;
    spec.showJpegChroma = isJpeg;
    spec.showAvifChroma = isAvif;
    spec.showSpeed = isAvif;
    return spec;
}

enum class CtaMode {
    CancelRunning,
    DownloadMissingModel,
    DisabledPrereq,
    CompareChanged,
    CompareReady,
    RetryFailed,
    StartOrResume,
};

} // namespace

void openFileInSystem(const std::string& path) {
    if (path.empty() || path.starts_with("__fixture")) return;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    openLocalPathInSystem(path);
}

void revealFileParentInSystem(const std::string& path) {
    if (path.empty() || path.starts_with("__fixture")) return;
    std::error_code ec;
    const std::filesystem::path p(path);
    const std::filesystem::path dir = std::filesystem::is_directory(p, ec) ? p : p.parent_path();
    if (!dir.empty() && std::filesystem::exists(dir, ec)) {
        openLocalPathInSystem(dir);
    }
}

void renderInspectorPane(ImDrawList* dl, const upix::ui::flex::Rect& inspRect,
                         UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                         const upix::gui::InputItem* activeItem, SDL_Window* window,
                         DialogBridge* dlgOutDir, bool isRunning, bool isCompare, bool isError,
                         bool modal, ImVec2 savedMousePos,
                         InspectorState& state, ModelPickerState& pickerState) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImGuiIO& io = ImGui::GetIO();

    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;

    dl->AddRectFilled(inspRect.p0(), inspRect.p1(), t.panelBg);

    using upix::i18n::Key;
    using upix::i18n::tr;

    // Track parameter signature while in Done/Compare or retryable failure phase to flip CTA to "重新超分" on edits.
    const bool isPartialFailure = (snap.job.phase == upix::gui::JobPhase::PartialFailure);
    const bool hasRetryableFailures =
        (isPartialFailure || snap.job.phase == upix::gui::JobPhase::Error) &&
        snap.job.missing_model.empty() &&
        snap.failed_count > 0;
    const bool activeSkipped = activeItem && activeItem->skipped;
    const bool doneReady = isCompare;
    const bool trackParams = doneReady || hasRetryableFailures;
    const std::string curParamSig = std::format(
        "{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{:.4f}|{}|{}|{}|{}|{}|{}|{}",
        snap.model, snap.format, static_cast<int>(snap.bit_depth), snap.quality, snap.jpeg_subsampling,
        snap.avif_subsampling, snap.avif_speed, snap.webp_lossless ? 1 : 0, snap.webp_method, snap.png_level,
        snap.tile_size, snap.gpu ? 1 : 0, snap.gpu_id, snap.auto_multi_gpu ? 1 : 0, snap.gpu_ids.size(),
        snap.force ? 1 : 0, snap.overwrite_original ? 1 : 0, snap.backup_original ? 1 : 0,
        snap.output_size_mode, snap.output_scale,
        snap.output_width, snap.output_height,
        snap.double_upscale ? 1 : 0,
        snap.tta_mode ? 1 : 0,
        snap.custom_out_dir,
        snap.filename_template,
        static_cast<int>(snap.overwrite_policy));
    if (trackParams) {
        if (state.prevJobPhase != snap.job.phase ||
            state.prevDoneOutputs != snap.job.outputs ||
            state.doneParamSig.empty()) {
            state.doneParamSig = curParamSig;
            state.prevDoneOutputs = snap.job.outputs;
        }
    } else {
        state.doneParamSig.clear();
        state.prevDoneOutputs.clear();
    }
    state.prevJobPhase = snap.job.phase;
    const bool doneParamsChanged = trackParams && (curParamSig != state.doneParamSig);

    const ActiveModelInfo mod = inspectActiveModel(snap);
    const bool sizeModeScale = (snap.output_size_mode == "scale");
    const bool sizeModeCustom = (snap.output_size_mode == "custom");
    char sizeResBuf[96] = {};
    const char* sizeResLabel = nullptr;
    bool sizeResInvalid = false;
    const bool hasActiveDims = activeItem && activeItem->width > 0 && activeItem->height > 0;
    upix::ProcessingConfig previewCfg;
    previewCfg.double_upscale = snap.double_upscale;
    if (sizeModeScale && snap.output_scale > 0.0) {
        previewCfg.output_scale = snap.output_scale;
    } else if (sizeModeCustom) {
        previewCfg.output_width = snap.output_width;
        previewCfg.output_height = snap.output_height;
    }
    const int previewInW = hasActiveDims ? activeItem->width : 1024;
    const int previewInH = hasActiveDims ? activeItem->height : 768;
    const auto previewResolved = upix::resolve_output_dimensions(
        previewInW, previewInH, std::max(1, mod.scale), previewCfg);
    if (hasActiveDims) {
        if (previewResolved.has_value()) {
            sizeResLabel = formatInto(
                sizeResBuf, "{}×{} → {}×{}",
                activeItem->width, activeItem->height,
                previewResolved->width, previewResolved->height);
        } else {
            sizeResLabel = tr(Key::InspectorSizeLimitExceeded);
            sizeResInvalid = true;
        }
    }

    static const std::string kEmptyStr;
    const std::string& outPath = (activeItem && !activeItem->is_dir)
        ? (!activeItem->output_path.empty()
               ? activeItem->output_path
               : (activeSkipped ? activeItem->path : kEmptyStr))
        : (snap.job.outputs.empty() ? kEmptyStr : snap.job.outputs.back());
    const bool hasOut = !outPath.empty();
    const bool hasActiveDone = !doneReady && activeItem && activeItem->status_kind == 2 && !activeSkipped && hasOut;

    CtaMode ctaMode = CtaMode::StartOrResume;
    if (isRunning) {
        ctaMode = CtaMode::CancelRunning;
    } else if (!snap.job.missing_model.empty() &&
               (snap.job.phase == upix::gui::JobPhase::Error || isError) &&
               snap.job.missing_model == snap.model) {
        ctaMode = CtaMode::DownloadMissingModel;
    } else if (snap.inputs.empty() || snap.model.empty()) {
        ctaMode = CtaMode::DisabledPrereq;
    } else if (doneParamsChanged) {
        ctaMode = CtaMode::CompareChanged;
    } else if (hasRetryableFailures) {
        ctaMode = CtaMode::RetryFailed;
    } else if (doneReady) {
        ctaMode = CtaMode::CompareReady;
    }

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float labelFs = dp(geist::type::LABEL);
    const float monoFs = dp(geist::type::MONO);
    const float rMd = dp(geist::radius::MD);
    const float spSm = dp(geist::space::SM);
    const float spMd = dp(geist::space::MD);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);

    const float dockInnerW = std::max(dp(120.0f), inspRect.w - dp(40.0f));
    const float ctaPriH = dp(ctl::geom::CTA_H);
    const float ctaSecH = std::max(dp(ctl::geom::BTN_H) + dp(4.0f), ctaPriH - dp(4.0f));
    const float openImgBtnW = std::max(dp(84.0f), std::ceil(calcText(sansFont, bodyFs, tr(Key::CommonOpenImage)).x) + dp(24.0f));
    const float copyImgBtnW = std::max(dp(84.0f), std::ceil(calcText(sansFont, bodyFs, tr(Key::CommonCopyImage)).x) + dp(46.0f));
    const float revealBtnW = std::max(dp(84.0f), std::ceil(calcText(sansFont, bodyFs, tr(Key::CommonRevealFile)).x) + dp(24.0f));
    const bool skipOutputExists = activeSkipped &&
        activeItem->skip_reason == upix::SkipReason::OutputExists;
    const bool skipNeedsOverwrite = skipOutputExists &&
        !snap.overwrite_original &&
        snap.overwrite_policy == upix::OverwritePolicy::Skip;
    const bool skipSameModel = activeSkipped && !skipOutputExists &&
        (activeItem->sr_model.empty() || snap.model.empty() || activeItem->sr_model == snap.model);
    const bool skipNeedsForce = activeSkipped && !skipOutputExists && skipSameModel && !snap.force;
    const std::optional<upix::OverwritePolicy> skipPolicyOverride = skipNeedsOverwrite
        ? std::optional<upix::OverwritePolicy>(upix::OverwritePolicy::Overwrite)
        : std::nullopt;
    const char* rerunLabel = skipNeedsOverwrite
        ? tr(Key::InspectorCtaOverwriteRerun)
        : (skipNeedsForce ? tr(Key::InspectorCtaForceRerun) : tr(Key::InspectorCtaRerun));
    const float rerunPriMinW = std::ceil(calcText(mediumFont, bodyFs, rerunLabel).x) + dp(28.0f);
    const char* cmpOpenLabel = (activeItem && activeItem->is_dir) ? tr(Key::CommonOpenDir) : tr(Key::CommonOpenImage);
    const float cmpOpenMinW = std::ceil(calcText(mediumFont, bodyFs, cmpOpenLabel).x) + dp(28.0f);
    char retryFailedBuf[64] = {};
    const char* retryFailedLabel = hasRetryableFailures
        ? formatKeyInto(retryFailedBuf, Key::InspectorCtaRetryFailedFmt, snap.failed_count)
        : "";
    const float retryFailedMinW = hasRetryableFailures
        ? (std::ceil(calcText(mediumFont, bodyFs, retryFailedLabel).x) + dp(28.0f))
        : 0.0f;
    const bool retryNeedsTwoRows = (ctaMode == CtaMode::RetryFailed) && hasOut &&
        (dockInnerW < retryFailedMinW + openImgBtnW + ctaPriH + spSm * 2.0f);
    const bool doneNeedsTwoRows = doneReady && (doneParamsChanged
        ? (dockInnerW < rerunPriMinW + spSm + openImgBtnW)
        : (dockInnerW < cmpOpenMinW + copyImgBtnW + revealBtnW + ctaPriH + spSm * 3.0f));

    // 1. Solve outer Inspector Pane (Scroll Viewport + Hairline Seam + Sticky CTA Dock) in one tree.
    static flex::Context paneCtx;
    flex::Layout paneFx(paneCtx);
    auto paneCol = paneFx.col({
        .align = flex::Align::Stretch,
    });
    const flex::Slot scrollSlot = paneCol.slot(flex::Auto(), flex::Grow(1.0f).min(dp(64.0f)));
    const flex::Slot seamSlot = paneCol.slot(flex::Auto(), flex::Fixed(hairlinePx()));
    auto ctaDock = paneCol.col({
        .padding = flex::Edges::only(dp(20.0f), dp(16.0f), dp(20.0f), dp(20.0f)),
        .gap = spSm,
        .align = flex::Align::Stretch,
        .height = flex::Auto(),
    });

    flex::Slot ctaPrimarySlot, ctaCopySlot, ctaSecondarySlot, ctaIconSlot;
    if (ctaMode == CtaMode::CompareChanged) {
        if (!hasOut) {
            ctaPrimarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaPriH));
        } else if (doneNeedsTwoRows) {
            ctaPrimarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaPriH));
            ctaSecondarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaSecH));
        } else {
            auto row = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaPrimarySlot = row.slot(flex::Grow(1.0f), flex::Fixed(ctaPriH));
            ctaSecondarySlot = row.slot(flex::Fixed(openImgBtnW), flex::Fixed(ctaPriH));
        }
    } else if (ctaMode == CtaMode::CompareReady) {
        if (doneNeedsTwoRows) {
            ctaPrimarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaPriH));
            auto subRow = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaCopySlot = subRow.slot(flex::Grow(1.0f), flex::Fixed(ctaSecH));
            ctaSecondarySlot = subRow.slot(flex::Grow(1.0f), flex::Fixed(ctaSecH));
            ctaIconSlot = subRow.slot(flex::Fixed(ctaSecH), flex::Fixed(ctaSecH));
        } else {
            auto row = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaPrimarySlot = row.slot(flex::Grow(1.0f), flex::Fixed(ctaPriH));
            ctaCopySlot = row.slot(flex::Fixed(copyImgBtnW), flex::Fixed(ctaPriH));
            ctaSecondarySlot = row.slot(flex::Fixed(revealBtnW), flex::Fixed(ctaPriH));
            ctaIconSlot = row.slot(flex::Fixed(ctaPriH), flex::Fixed(ctaPriH));
        }
    } else if (ctaMode == CtaMode::RetryFailed) {
        if (!hasOut) {
            auto row = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaPrimarySlot = row.slot(flex::Grow(1.0f), flex::Fixed(ctaPriH));
            ctaIconSlot = row.slot(flex::Fixed(ctaPriH), flex::Fixed(ctaPriH));
        } else if (retryNeedsTwoRows) {
            ctaPrimarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaPriH));
            auto subRow = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaSecondarySlot = subRow.slot(flex::Grow(1.0f), flex::Fixed(ctaSecH));
            ctaIconSlot = subRow.slot(flex::Fixed(ctaSecH), flex::Fixed(ctaSecH));
        } else {
            auto row = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
            ctaPrimarySlot = row.slot(flex::Grow(1.0f), flex::Fixed(ctaPriH));
            ctaSecondarySlot = row.slot(flex::Fixed(openImgBtnW), flex::Fixed(ctaPriH));
            ctaIconSlot = row.slot(flex::Fixed(ctaPriH), flex::Fixed(ctaPriH));
        }
    } else if (ctaMode == CtaMode::StartOrResume && hasActiveDone) {
        auto row = ctaDock.row({.gap = spSm, .align = flex::Align::Center});
        ctaPrimarySlot = row.slot(flex::Grow(1.0f), flex::Fixed(ctaPriH));
        ctaSecondarySlot = row.slot(flex::Fixed(openImgBtnW), flex::Fixed(ctaPriH));
    } else {
        ctaPrimarySlot = ctaDock.slot(flex::Auto(), flex::Fixed(ctaPriH));
    }

    paneFx.solve(inspRect);

    const flex::Rect scrollViewport{
        paneFx.rect(scrollSlot).x,
        paneFx.rect(scrollSlot).y,
        std::max(1.0f, paneFx.rect(scrollSlot).w),
        std::max(1.0f, paneFx.rect(scrollSlot).h),
    };
    const float inspSeamY = paneFx.rect(seamSlot).y;

    // 2. Prepare Inspector Body Model & Output Metadata.
    char modHeadRightBuf[32] = {};
    const char* modHeadRight = nullptr;
    if (mod.downloading) {
        modHeadRight = snap.download_cancelling ? tr(Key::ModelsCancelling)
                                                : formatInto(modHeadRightBuf, "{}%", snap.download_pct);
    } else if (!snap.model.empty() && !mod.installed && !mod.size.empty()) {
        modHeadRight = mod.size.c_str();
    }

    const OutputFormatSpec fmtSpec = resolveOutputFormat(snap, activeItem);

    const bool dirLocked = snap.overwrite_original;
    const bool hasCustom = !snap.custom_out_dir.empty();

    char modScaleBuf[16] = {};
    formatInto(modScaleBuf, "{}×", mod.scale);
    char modSceneBuf[64] = {};
    const ctl::SceneTagList modSceneTags = ctl::parseSceneTags(mod.scene, modSceneBuf, sizeof(modSceneBuf));
    const float chipPadX = dp(6.0f);
    const float scaleChipW = ctl::metaChipWidth(monoFont, modScaleBuf, false, chipPadX);
    std::array<float, ctl::SceneTagList::kMaxTags> sceneChipWs{};
    for (int ti = 0; ti < modSceneTags.count; ++ti) {
        sceneChipWs[static_cast<size_t>(ti)] = ctl::metaChipWidth(sansFont, modSceneTags.tags[ti], false, chipPadX);
    }
    const float recChipW = mod.recommended ? ctl::recChipWidth(sansFont, tr(Key::CommonRecommended), chipPadX) : 0.0f;

    const ImVec2 modNameSz = calcText(mediumFont, bodyFs, mod.displayShort);

    static StaticTextCache hdr0Cache, hdr1Cache, hdr2Cache, qlCache, clCache, slCache;
    static StaticTextCache bitDepthLblCache, pngLblCache, webpLosslessCache, webpEffortCache;
    static StaticTextCache sizeLblCache, wLblCache, hLblCache, lockLblCache, doubleLblCache, ttaLblCache;
    static StaticTextCache resetCache, skipTCache, ovTCache, bkTCache, outStaticCache;
    static StaticTextCache tmplLblCache, policyLblCache;
    const upix::gui::WorkflowPreset* activePreset = nullptr;
    for (const auto& preset : snap.presets) {
        if (!snap.active_preset_id.empty() && preset.id == snap.active_preset_id) {
            activePreset = &preset;
            break;
        }
    }
    const bool presetHasActive = (activePreset != nullptr);
    const bool presetIsCustom = presetHasActive && !activePreset->builtin;
    const bool presetIsBuiltin = presetHasActive && activePreset->builtin;
    if (isRunning) {
        state.presetSaveAsOpen = false;
        state.presetRenameOpen = false;
        state.presetSaveAsError.clear();
        state.presetRenameTargetId.clear();
        state.presetDeleteConfirmOpen = false;
        state.presetDeleteTargetId.clear();
    }
    if (state.presetDeleteConfirmOpen &&
        (!presetIsCustom || activePreset->id != state.presetDeleteTargetId)) {
        state.presetDeleteConfirmOpen = false;
        state.presetDeleteTargetId.clear();
    }
    if (state.presetRenameOpen &&
        (!presetIsCustom || activePreset->id != state.presetRenameTargetId)) {
        state.presetRenameOpen = false;
        state.presetRenameTargetId.clear();
        state.presetSaveAsError.clear();
    }
    const bool presetCanSave = !isRunning && presetIsCustom && snap.preset_modified;
    const bool presetCanReset = !isRunning && presetHasActive && snap.preset_modified;
    const bool presetCanRename = !isRunning && presetIsCustom;
    const bool presetCanDelete = !isRunning && presetIsCustom;
    const bool showDeleteConfirm = !isRunning && state.presetDeleteConfirmOpen &&
                                   presetIsCustom && activePreset->id == state.presetDeleteTargetId;
    const bool presetNameFormOpen = !isRunning && (state.presetSaveAsOpen || state.presetRenameOpen);
    const char* presetModText = snap.preset_modified ? tr(Key::InspectorPresetModified) : nullptr;
    const ImVec2 hdr0Sz = hdr0Cache.get(mediumFont, smallFs, tr(Key::InspectorSecPreset));
    const float hdr0RightH = presetModText ? calcText(mediumFont, smallFs, presetModText).y : 0.0f;
    const float hdr0H = std::max({smallFs, hdr0Sz.y, hdr0RightH});
    const ImVec2 presetErrSz = !state.presetSaveAsError.empty()
        ? calcText(sansFont, labelFs, state.presetSaveAsError.c_str())
        : ImVec2{};
    const float presetSaveW = calcText(sansFont, labelFs, tr(Key::InspectorPresetSave)).x + dp(14.0f);
    const float presetSaveAsW = calcText(sansFont, labelFs, tr(Key::InspectorPresetSaveAs)).x + dp(14.0f);
    const float presetResetW = calcText(sansFont, labelFs, tr(Key::CommonReset)).x + dp(14.0f);
    const float presetRenameW = presetIsCustom
        ? (calcText(sansFont, labelFs, tr(Key::InspectorPresetRename)).x + dp(14.0f))
        : 0.0f;
    char presetDelPromptBuf[128] = {};
    const char* presetDelPrompt = showDeleteConfirm
        ? formatKeyInto(presetDelPromptBuf, Key::InspectorPresetDeleteConfirmFmt, activePreset->name)
        : "";
    const ImVec2 delPromptSz = showDeleteConfirm ? calcText(sansFont, labelFs, presetDelPrompt) : ImVec2{};
    const ImVec2 delConfirmBtnSz = showDeleteConfirm
        ? calcText(sansFont, labelFs, tr(Key::InspectorPresetDeleteConfirm))
        : ImVec2{};
    const ImVec2 delCancelBtnSz = showDeleteConfirm
        ? calcText(sansFont, labelFs, tr(Key::ModelsCancel))
        : ImVec2{};
    const float delConfirmBtnW = std::max(dp(50.0f), textBasis(delConfirmBtnSz.x) + dp(14.0f));
    const float delCancelBtnW = std::max(dp(50.0f), textBasis(delCancelBtnSz.x) + dp(14.0f));
    const ImVec2 hdr1Sz = hdr1Cache.get(mediumFont, smallFs, tr(Key::InspectorSecModel));
    const ImVec2 hdr2Sz = hdr2Cache.get(mediumFont, smallFs, tr(Key::InspectorSecOutput));
    const float hdr1RightH = modHeadRight ? calcText(mediumFont, smallFs, modHeadRight).y : 0.0f;
    const float hdr1H = std::max({smallFs, hdr1Sz.y, hdr1RightH});
    const float hdr2H = std::max(smallFs, hdr2Sz.y);

    const ImVec2 sizeLblSz = sizeLblCache.get(sansFont, bodyFs, tr(Key::InspectorOutputSize));
    const ImVec2 sizeResSz = sizeResLabel ? calcText(monoFont, monoFs, sizeResLabel) : ImVec2{};
    const ImVec2 wLblSz = sizeModeCustom ? wLblCache.get(sansFont, smallFs, tr(Key::InspectorWidth)) : ImVec2{};
    const ImVec2 hLblSz = sizeModeCustom ? hLblCache.get(sansFont, smallFs, tr(Key::InspectorHeight)) : ImVec2{};
    const ImVec2 lockLblSz = sizeModeCustom ? lockLblCache.get(sansFont, smallFs, tr(Key::InspectorLockAspect)) : ImVec2{};
    const ImVec2 doubleLblSz = doubleLblCache.get(sansFont, smallFs, tr(Key::InspectorDoubleUpscale));
    const ImVec2 ttaLblSz = ttaLblCache.get(sansFont, smallFs, tr(Key::SettingsTtaMode));

    const ImVec2 bitDepthLblSz = fmtSpec.showBitDepth ? bitDepthLblCache.get(sansFont, bodyFs, tr(Key::SettingsBitDepth)) : ImVec2{};
    const ImVec2 pngLblSz = fmtSpec.showPngLevel ? pngLblCache.get(sansFont, bodyFs, tr(Key::SettingsPngCompression)) : ImVec2{};
    const ImVec2 webpLosslessSz = fmtSpec.showWebpLossless ? webpLosslessCache.get(sansFont, bodyFs, tr(Key::SettingsWebpLossless)) : ImVec2{};
    const ImVec2 webpEffortSz = fmtSpec.showWebpMethod ? webpEffortCache.get(sansFont, bodyFs, tr(Key::SettingsWebpEffort)) : ImVec2{};
    const ImVec2 qlSz = fmtSpec.showQuality ? qlCache.get(sansFont, bodyFs, tr(Key::InspectorQuality)) : ImVec2{};
    const ImVec2 clSz = (fmtSpec.showJpegChroma || fmtSpec.showAvifChroma)
        ? clCache.get(sansFont, bodyFs, tr(Key::SettingsChroma))
        : ImVec2{};
    const ImVec2 slSz = fmtSpec.showSpeed ? slCache.get(sansFont, bodyFs, tr(Key::SettingsEncodeSpeed)) : ImVec2{};

    const float segPad = dp(ctl::geom::SEG_PAD);
    const float segHCompact = dp(ctl::geom::SEG_H_COMPACT);
    auto calcSegW = [&](ImFont* font, float fontPx, const char* const* labels, int count, float minCellW) {
        float maxW = 0.0f;
        for (int i = 0; i < count; ++i) {
            maxW = std::max(maxW, calcText(font, fontPx, labels[i]).x);
        }
        const float cellW = std::max(minCellW, std::ceil(maxW + dp(28.0f)));
        return cellW * static_cast<float>(count) + segPad * 2.0f;
    };
    static constexpr const char* kAvifChromaLabels[2] = {"4:2:0", "4:4:4"};
    const char* kSpeedLabels[3] = {
        tr(Key::SettingsSpeedFine),
        tr(Key::SettingsSpeedBalanced),
        tr(Key::SettingsSpeedFast),
    };
    const float avifChromaSegW = calcSegW(monoFont, smallFs, kAvifChromaLabels, 2, dp(64.0f));
    const float speedSegW = calcSegW(sansFont, smallFs, kSpeedLabels, 3, dp(58.0f));

    const float resetH = dp(32.0f);
    const float dirBoxH = dp(44.0f);
    const float resetW = (hasCustom && !dirLocked)
        ? (textBasis(resetCache.get(sansFont, bodyFs, tr(Key::CommonReset)).x) + dp(18.0f))
        : 0.0f;

    char outBuf[256] = {};
    const char* outLabel = tr(Key::InspectorFollowOrigDir);
    ImFont* outFont = sansFont;
    float outFontPx = smallFs;
    bool outIsStatic = false;
    if (dirLocked) {
        outLabel = tr(Key::InspectorOverwriteInPlace);
        outIsStatic = true;
    } else if (hasCustom) {
        outLabel = snap.custom_out_dir.c_str();
        outFont = monoFont;
        outFontPx = monoFs;
    } else {
        if (snap.has_batch_root) {
            outLabel = formatInto(outBuf, "upix_{}/", snap.model.empty() ? "out" : snap.model);
            outFont = monoFont;
            outFontPx = monoFs;
        } else {
            outIsStatic = true;
        }
    }
    const ImVec2 outSz = outIsStatic
        ? outStaticCache.get(outFont, outFontPx, outLabel)
        : calcText(outFont, outFontPx, outLabel);

    const char* skipTitle = tr(Key::SettingsForce);
    const char* ovTitle = tr(Key::InspectorOverwriteOrig);
    const char* bkTitle = tr(Key::InspectorBackupOrig);
    const ImVec2 skipTSz = skipTCache.get(sansFont, bodyFs, skipTitle);
    const ImVec2 ovTSz = ovTCache.get(sansFont, bodyFs, ovTitle);
    const ImVec2 bkTSz = snap.overwrite_original ? bkTCache.get(sansFont, bodyFs, bkTitle) : ImVec2{};
    const ImVec2 tmplLblSz = tmplLblCache.get(sansFont, bodyFs, tr(Key::InspectorFilenameTemplate));
    const ImVec2 policyLblSz = policyLblCache.get(sansFont, bodyFs, tr(Key::InspectorOverwritePolicy));

    // Compute live filename template preview using the active item (or sample "photo").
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
    const std::string tmplPreviewText = snap.filename_template.empty()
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
    const ImVec2 tmplPreviewSz = calcText(monoFont, monoFs, tmplPreviewText.c_str());

    // 3. Build unified Inspector Scrollable Body Flexbox tree.
    static flex::Context bodyCtx;
    flex::Layout fx(bodyCtx);
    auto body = fx.col({
        .padding = flex::Edges::xy(dp(20.0f), dp(24.0f)),
        .gap = dp(26.0f),
    });

    // Section 0: 预设
    auto sec0 = body.col({.gap = dp(10.0f)});
    const flex::Slot presetHdrSlot = sec0.slot(flex::Auto(), flex::Fixed(hdr0H));
    const flex::Slot presetSelSlot = sec0.slot(flex::Auto(), flex::Fixed(dp(36.0f)));
    const float presetActH = dp(28.0f);
    auto presetActRow = sec0.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .visible = !showDeleteConfirm,
    });
    const flex::Slot presetSaveSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetSaveW)), flex::Fixed(presetActH));
    const flex::Slot presetSaveAsSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetSaveAsW)), flex::Fixed(presetActH));
    const flex::Slot presetResetSlot = presetActRow.slot(flex::Grow(std::max(1.0f, presetResetW)), flex::Fixed(presetActH));
    const flex::Slot presetRenameSlot = presetActRow.slot({
        .width = flex::Grow(std::max(1.0f, presetRenameW)),
        .height = flex::Fixed(presetActH),
        .visible = presetIsCustom,
    });
    const flex::Slot presetDelSlot = presetActRow.slot(flex::Fixed(presetActH), flex::Fixed(presetActH));

    auto presetDelConfirmRow = sec0.row({
        .padding = flex::Edges::xy(dp(8.0f), dp(5.0f)),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .visible = showDeleteConfirm,
    });
    const flex::Slot presetDelPromptSlot = presetDelConfirmRow.slot(
        flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(std::max(labelFs, delPromptSz.y)));
    const flex::Slot presetDelConfirmBtnSlot = presetDelConfirmRow.slot(
        flex::Fixed(delConfirmBtnW), flex::Fixed(dp(24.0f)));
    const flex::Slot presetDelCancelBtnSlot = presetDelConfirmRow.slot(
        flex::Fixed(delCancelBtnW), flex::Fixed(dp(24.0f)));

    auto presetSaveAsCol = sec0.col({
        .gap = dp(6.0f),
        .visible = presetNameFormOpen,
    });
    const flex::Slot presetNameInSlot = presetSaveAsCol.slot(flex::Auto(), flex::Fixed(dp(32.0f)));
    auto presetSaveAsBtnRow = presetSaveAsCol.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
    });
    const flex::Slot presetConfirmSaveSlot = presetSaveAsBtnRow.slot(flex::Grow(1.0f), flex::Fixed(presetActH));
    const flex::Slot presetCancelSaveSlot = presetSaveAsBtnRow.slot(flex::Grow(1.0f), flex::Fixed(presetActH));
    const flex::Slot presetSaveAsErrSlot = presetSaveAsCol.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(std::max(labelFs, presetErrSz.y)),
        .visible = !state.presetSaveAsError.empty(),
    });
    const flex::Slot presetRuleSlot = sec0.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(hairlinePx()),
        .margin = flex::Edges::only(0.0f, dp(4.0f), 0.0f, 0.0f),
    });

    // Section 1: 模型
    auto sec1 = body.col({.gap = dp(12.0f)});
    const float dlCancelBox = dp(22.0f);
    auto hdr1Row = sec1.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
    });
    const flex::Slot hdr1Slot = hdr1Row.slot(flex::Grow(1.0f), flex::Fixed(hdr1H));
    const flex::Slot mpCancelSlot = hdr1Row.slot({
        .width = flex::Fixed(dlCancelBox),
        .height = flex::Fixed(dlCancelBox),
        .visible = mod.downloading,
    });
    auto trigCol = sec1.col({
        .padding = flex::Edges::xy(dp(12.0f), dp(12.0f)),
        .gap = dp(8.0f),
    });
    auto trigTop = trigCol.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot mpNameSlot = trigTop.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(modNameSz.y));
    const flex::Slot mpChevSlot = trigTop.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    auto trigTags = trigCol.row({
        .gap = dp(6.0f),
        .rowGap = dp(6.0f),
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
    });
    const flex::Slot mpScaleSlot = trigTags.slot(flex::Fixed(scaleChipW), flex::Fixed(metaChipH));
    std::array<flex::Slot, ctl::SceneTagList::kMaxTags> mpSceneSlots{};
    for (int ti = 0; ti < ctl::SceneTagList::kMaxTags; ++ti) {
        mpSceneSlots[static_cast<size_t>(ti)] = trigTags.slot({
            .width = flex::Fixed(sceneChipWs[static_cast<size_t>(ti)]),
            .height = flex::Fixed(metaChipH),
            .visible = ti < modSceneTags.count,
        });
    }
    const flex::Slot mpRecSlot = trigTags.slot({
        .width = flex::Fixed(recChipW),
        .height = flex::Fixed(metaChipH),
        .visible = mod.recommended,
    });
    const float dlBarH = dp(3.0f);
    const flex::Slot mpBarSlot = sec1.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(dlBarH),
        .visible = mod.downloading,
    });

    // Section 2: 输出
    auto sec2 = body.col({.gap = dp(14.0f)});
    const flex::Slot hdr2Slot = sec2.slot(flex::Auto(), flex::Fixed(hdr2H));
    const flex::Slot fmtSegSlot = sec2.slot(flex::Auto(), flex::Fixed(dp(34.0f)));

    const bool activeIsAnimated = activeItem && activeItem->is_animated;
    const bool effIsAnimatedFmt = (fmtSpec.effectiveFmt == "gif" || fmtSpec.effectiveFmt == "webp");
    const bool showAnimHint = activeIsAnimated && effIsAnimatedFmt;
    const bool showAnimFlattenWarn = activeIsAnimated && !effIsAnimatedFmt && !fmtSpec.effectiveFmt.empty();
    const char* srcFmtLbl = activeIsAnimated ? inferInputFormatLabel(activeItem) : "";
    const char* switchTargetFmt = (std::string_view(srcFmtLbl) == "WebP") ? "webp" : "gif";
    const char* switchTargetLbl = (std::string_view(srcFmtLbl) == "WebP") ? "WebP" : "GIF";
    const char* effFmtUpper = (fmtSpec.effectiveFmt == "gif")                                     ? "GIF"
                              : (fmtSpec.effectiveFmt == "webp")                                  ? "WebP"
                              : (fmtSpec.effectiveFmt == "png")                                   ? "PNG"
                              : (fmtSpec.effectiveFmt == "jpg" || fmtSpec.effectiveFmt == "jpeg") ? "JPEG"
                              : (fmtSpec.effectiveFmt == "avif")                                  ? "AVIF"
                              : (fmtSpec.effectiveFmt == "tiff" || fmtSpec.effectiveFmt == "tif") ? "TIFF"
                              : (fmtSpec.effectiveFmt == "bmp")                                   ? "BMP"
                                                                                                  : "PNG";
    const int animFramesDisplay = (activeItem && activeItem->frame_count > 1) ? activeItem->frame_count : 2;
    char animHintBuf[160] = {};
    char animWarnBuf[224] = {};
    char animSwitchBtnBuf[64] = {};
    if (showAnimHint) {
        formatKeyInto(animHintBuf, Key::AnimAllFramesHintFmt, animFramesDisplay, effFmtUpper);
    } else if (showAnimFlattenWarn) {
        formatKeyInto(animWarnBuf, Key::AnimFlattenWarnFmt, effFmtUpper);
        formatKeyInto(animSwitchBtnBuf, Key::AnimSwitchFormatBtnFmt, switchTargetLbl);
    }
    const float animInnerW = std::max(dp(120.0f), scrollViewport.w - dp(40.0f));
    const ImVec2 animHintSz =
        showAnimHint ? sansFont->CalcTextSizeA(snapFontPx(labelFs), FLT_MAX, animInnerW, animHintBuf) : ImVec2{};
    const ImVec2 animWarnSz = showAnimFlattenWarn
                                  ? sansFont->CalcTextSizeA(snapFontPx(labelFs), FLT_MAX,
                                                            std::max(dp(80.0f), animInnerW - dp(20.0f)), animWarnBuf)
                                  : ImVec2{};
    const float animSwitchBtnH = dp(26.0f);
    const flex::Slot animHintSlot = sec2.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(std::max(labelFs, std::ceil(animHintSz.y) + dp(2.0f))),
        .visible = showAnimHint,
    });
    auto animWarnCard = sec2.col({
        .padding = flex::Edges::xy(dp(10.0f), dp(8.0f)),
        .gap = dp(8.0f),
        .visible = showAnimFlattenWarn,
    });
    const flex::Slot animWarnTxtSlot =
        animWarnCard.slot(flex::Auto(), flex::Fixed(std::max(labelFs, std::ceil(animWarnSz.y) + dp(2.0f))));
    const flex::Slot animWarnBtnSlot = animWarnCard.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(animSwitchBtnH),
        .visible = showAnimFlattenWarn && !snap.overwrite_original,
    });

    // Output sizing group: Native / Scale / Custom + live target resolution readout.
    auto sizeGroup = sec2.col({.gap = dp(8.0f)});
    auto sizeHeadRow = sizeGroup.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot sizeLblSlot = sizeHeadRow.slot(flex::Grow(1.0f), flex::Fixed(sizeLblSz.y));
    const flex::Slot sizeResSlot = sizeHeadRow.slot({
        .width = flex::Fixed(sizeResSz.x),
        .height = flex::Fixed(std::max(sizeResSz.y, monoFs)),
        .visible = (sizeResLabel != nullptr),
    });
    const flex::Slot sizeModeSegSlot = sizeGroup.slot(flex::Auto(), flex::Fixed(segHCompact));
    const flex::Slot sizeScaleSegSlot = sizeGroup.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(segHCompact),
        .visible = sizeModeScale,
    });
    auto sizeCustomCol = sizeGroup.col({
        .gap = dp(8.0f),
        .visible = sizeModeCustom,
    });
    auto sizeDimsRow = sizeCustomCol.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot wLblSlot = sizeDimsRow.slot(flex::Fixed(wLblSz.x), flex::Fixed(wLblSz.y));
    const flex::Slot wInSlot = sizeDimsRow.slot(flex::Grow(1.0f).min(dp(56.0f)), flex::Fixed(dp(26.0f)));
    const flex::Slot hLblSlot = sizeDimsRow.slot(flex::Fixed(hLblSz.x), flex::Fixed(hLblSz.y));
    const flex::Slot hInSlot = sizeDimsRow.slot(flex::Grow(1.0f).min(dp(56.0f)), flex::Fixed(dp(26.0f)));
    auto lockRow = sizeCustomCol.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot lockLblSlot = lockRow.slot(flex::Grow(1.0f), flex::Fixed(lockLblSz.y));
    const flex::Slot lockSwSlot = lockRow.slot(
        flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    auto doubleRow = sizeGroup.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot doubleLblSlot = doubleRow.slot(flex::Grow(1.0f), flex::Fixed(doubleLblSz.y));
    const flex::Slot doubleSwSlot = doubleRow.slot(
        flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    auto ttaRow = sizeGroup.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot ttaLblSlot = ttaRow.slot(flex::Grow(1.0f), flex::Fixed(ttaLblSz.y));
    const flex::Slot ttaSwSlot = ttaRow.slot(
        flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));

    auto bitDepthGroup = sec2.col({
        .gap = dp(8.0f),
        .visible = fmtSpec.showBitDepth,
    });
    const flex::Slot bitDepthLblSlot = bitDepthGroup.slot(flex::Auto(), flex::Fixed(bitDepthLblSz.y));
    const flex::Slot bitDepthSegSlot = bitDepthGroup.slot(flex::Auto(), flex::Fixed(segHCompact));

    auto pngRow = sec2.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showPngLevel,
    });
    const flex::Slot pngLblSlot = pngRow.slot(flex::Grow(1.0f), flex::Fixed(pngLblSz.y));
    const flex::Slot pngSelSlot = pngRow.slot(flex::Fixed(dp(116.0f)), flex::Fixed(dp(34.0f)));

    auto webpLosslessRow = sec2.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showWebpLossless,
    });
    const flex::Slot webpLosslessLblSlot = webpLosslessRow.slot(flex::Grow(1.0f), flex::Fixed(webpLosslessSz.y));
    const flex::Slot webpLosslessSwSlot = webpLosslessRow.slot(
        flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));

    auto qGroup = sec2.col({
        .gap = dp(8.0f),
        .visible = fmtSpec.showQuality,
    });
    auto qRow = qGroup.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot qLblSlot = qRow.slot(flex::Grow(1.0f), flex::Fixed(qlSz.y));
    const flex::Slot qInSlot = qRow.slot(flex::Fixed(dp(56.0f)), flex::Fixed(dp(26.0f)));
    const flex::Slot qSliderSlot = qGroup.slot(flex::Auto(), flex::Fixed(dp(ctl::geom::SLIDER_H)));

    auto webpEffortGroup = sec2.col({
        .gap = dp(8.0f),
        .visible = fmtSpec.showWebpMethod,
    });
    const flex::Slot webpEffortLblSlot = webpEffortGroup.slot(flex::Auto(), flex::Fixed(webpEffortSz.y));
    const flex::Slot webpEffortSegSlot = webpEffortGroup.slot(flex::Auto(), flex::Fixed(segHCompact));

    auto jpegChromaGroup = sec2.col({
        .gap = dp(8.0f),
        .visible = fmtSpec.showJpegChroma,
    });
    const flex::Slot jpegChromaLblSlot = jpegChromaGroup.slot(flex::Auto(), flex::Fixed(clSz.y));
    const flex::Slot jpegChromaSegSlot = jpegChromaGroup.slot(flex::Auto(), flex::Fixed(segHCompact));

    auto avifChromaRow = sec2.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showAvifChroma,
    });
    const flex::Slot avifChromaLblSlot = avifChromaRow.slot(flex::Grow(1.0f), flex::Fixed(clSz.y));
    const flex::Slot avifChromaSegSlot = avifChromaRow.slot(flex::Shrink(avifChromaSegW, 1.0f).min(dp(116.0f)),
                                                            flex::Fixed(segHCompact));

    auto speedRow = sec2.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showSpeed,
    });
    const flex::Slot speedLblSlot = speedRow.slot(flex::Grow(1.0f), flex::Fixed(slSz.y));
    const flex::Slot speedSegSlot = speedRow.slot(flex::Shrink(speedSegW, 1.0f).min(dp(144.0f)),
                                                  flex::Fixed(segHCompact));

    // Section 3: 导出 (always expanded, no header — hairline separates from 输出)
    auto sec3 = body.col({.gap = dp(14.0f)});
    const flex::Slot accRuleSlot = sec3.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(hairlinePx()),
        .margin = flex::Edges::only(0.0f, 0.0f, 0.0f, dp(2.0f)),
    });

    auto dirBox = sec3.row({
        .padding = flex::Edges::xy(spSm, 0.0f),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .height = flex::Fixed(dirBoxH),
    });
    const flex::Slot dirIconSlot = dirBox.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    const flex::Slot dirPathSlot = dirBox.slot(flex::Grow(1.0f).min(dp(28.0f)), flex::Fixed(outSz.y));
    const flex::Slot dirResetSlot = dirBox.slot({
        .width = flex::Fixed(resetW),
        .height = flex::Fixed(resetH),
        .visible = hasCustom && !dirLocked,
    });

    auto tmplGroup = sec3.col({.gap = dp(6.0f)});
    const flex::Slot tmplLblSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(tmplLblSz.y));
    const flex::Slot tmplInSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(dp(34.0f)));
    const flex::Slot tmplPreviewSlot = tmplGroup.slot(flex::Auto(), flex::Fixed(std::max(monoFs, tmplPreviewSz.y)));

    auto policyGroup = sec3.col({.gap = dp(8.0f)});
    const flex::Slot policyLblSlot = policyGroup.slot(flex::Auto(), flex::Fixed(policyLblSz.y));
    const flex::Slot policySegSlot = policyGroup.slot(flex::Auto(), flex::Fixed(segHCompact));

    struct SwitchSlots {
        flex::Container row;
        flex::Slot tSlot, swSlot;
    };
    const float toggleW = dp(ctl::geom::TOGGLE_W);
    const float toggleH = dp(ctl::geom::TOGGLE_H);
    auto swCol = sec3.col({.gap = dp(2.0f)});
    auto addSwitchRow = [&](ImVec2 tSz, bool vis) -> SwitchSlots {
        const float rowH = std::max(dp(36.0f), std::max(tSz.y, toggleH) + dp(16.0f));
        auto swRow = swCol.row({
            .gap = spSm,
            .align = flex::Align::Center,
            .height = flex::Fixed(rowH),
            .visible = vis,
        });
        const flex::Slot ts = swRow.slot(flex::Grow(1.0f).min(dp(48.0f)), flex::Fixed(tSz.y));
        const flex::Slot sw = swRow.slot(flex::Fixed(toggleW), flex::Fixed(toggleH));
        return {swRow, ts, sw};
    };

    const SwitchSlots skipSlots = addSwitchRow(skipTSz, true);
    const SwitchSlots ovSlots = addSwitchRow(ovTSz, true);
    const SwitchSlots bkSlots = addSwitchRow(bkTSz, snap.overwrite_original);

    const float contentH = fx.solveWidth(scrollViewport.p0(), scrollViewport.w, false).h;
    const float maxInspScroll = std::max(0.0f, contentH - scrollViewport.h);
    if (!modal && ctl::mouseIn(scrollViewport.p0(), scrollViewport.p1()) &&
        std::fabs(io.MouseWheel) > 0.001f && maxInspScroll > 0.0f) {
        state.scrollTarget -= io.MouseWheel * dp(36.0f);
    }
    state.scrollTarget = std::clamp(state.scrollTarget, 0.0f, maxInspScroll);
    state.scroll = std::clamp(motion::smoothScroll(ImGui::GetID("wb.insp_scroll"), state.scrollTarget),
                              0.0f, maxInspScroll);

    // Solve at scrolled origin (hits per-node measurement cache; snaps final coordinates directly).
    fx.solveWidth(ImVec2(scrollViewport.x, scrollViewport.y - snapPx(state.scroll)), scrollViewport.w, true);

    const flex::Rect presetHdrR = fx.rect(presetHdrSlot);
    const flex::Rect presetSelR = fx.rect(presetSelSlot);
    const flex::Rect presetSaveR = fx.rect(presetSaveSlot);
    const flex::Rect presetSaveAsR = fx.rect(presetSaveAsSlot);
    const flex::Rect presetResetR = fx.rect(presetResetSlot);
    const flex::Rect presetRenameR = fx.rect(presetRenameSlot);
    const flex::Rect presetDelR = fx.rect(presetDelSlot);
    const flex::Rect presetDelBarR = fx.rect(presetDelConfirmRow);
    const flex::Rect presetDelPromptR = fx.rect(presetDelPromptSlot);
    const flex::Rect presetDelConfirmBtnR = fx.rect(presetDelConfirmBtnSlot);
    const flex::Rect presetDelCancelBtnR = fx.rect(presetDelCancelBtnSlot);
    const flex::Rect presetNameInR = fx.rect(presetNameInSlot);
    const flex::Rect presetConfirmSaveR = fx.rect(presetConfirmSaveSlot);
    const flex::Rect presetCancelSaveR = fx.rect(presetCancelSaveSlot);
    const flex::Rect presetSaveAsErrR = fx.rect(presetSaveAsErrSlot);
    const flex::Rect presetRuleR = fx.rect(presetRuleSlot);

    const flex::Rect hdr1R = fx.rect(hdr1Slot);
    const flex::Rect mpCancelR = fx.rect(mpCancelSlot);
    const flex::Rect mpR = fx.rect(trigCol);
    const flex::Rect mpNameR = fx.rect(mpNameSlot);
    const flex::Rect mpChevR = fx.rect(mpChevSlot);
    const flex::Rect mpScaleR = fx.rect(mpScaleSlot);
    std::array<flex::Rect, ctl::SceneTagList::kMaxTags> mpSceneRs{};
    for (int ti = 0; ti < modSceneTags.count; ++ti) {
        mpSceneRs[static_cast<size_t>(ti)] = fx.rect(mpSceneSlots[static_cast<size_t>(ti)]);
    }
    const flex::Rect mpRecR = fx.rect(mpRecSlot);
    const flex::Rect mpBarR = fx.rect(mpBarSlot);

    const flex::Rect hdr2R = fx.rect(hdr2Slot);
    const flex::Rect fmtSegR = fx.rect(fmtSegSlot);
    const flex::Rect animHintR = fx.rect(animHintSlot);
    const flex::Rect animWarnCardR = fx.rect(animWarnCard);
    const flex::Rect animWarnTxtR = fx.rect(animWarnTxtSlot);
    const flex::Rect animWarnBtnR = fx.rect(animWarnBtnSlot);
    const flex::Rect sizeLblR = fx.rect(sizeLblSlot);
    const flex::Rect sizeResR = fx.rect(sizeResSlot);
    const flex::Rect sizeModeSegR = fx.rect(sizeModeSegSlot);
    const flex::Rect sizeScaleSegR = fx.rect(sizeScaleSegSlot);
    const flex::Rect wLblR = fx.rect(wLblSlot);
    const flex::Rect wInR = fx.rect(wInSlot);
    const flex::Rect hLblR = fx.rect(hLblSlot);
    const flex::Rect hInR = fx.rect(hInSlot);
    const flex::Rect lockLblR = fx.rect(lockLblSlot);
    const flex::Rect lockSwR = fx.rect(lockSwSlot);
    const flex::Rect doubleLblR = fx.rect(doubleLblSlot);
    const flex::Rect doubleSwR = fx.rect(doubleSwSlot);
    const flex::Rect ttaLblR = fx.rect(ttaLblSlot);
    const flex::Rect ttaSwR = fx.rect(ttaSwSlot);
    const flex::Rect bitDepthLblR = fx.rect(bitDepthLblSlot);
    const flex::Rect bitDepthSegR = fx.rect(bitDepthSegSlot);
    const flex::Rect pngLblR = fx.rect(pngLblSlot);
    const flex::Rect pngSelR = fx.rect(pngSelSlot);
    const flex::Rect webpLosslessLblR = fx.rect(webpLosslessLblSlot);
    const flex::Rect webpLosslessSwR = fx.rect(webpLosslessSwSlot);
    const flex::Rect qLblR = fx.rect(qLblSlot);
    const flex::Rect qInR = fx.rect(qInSlot);
    const flex::Rect qSliderR = fx.rect(qSliderSlot);
    const flex::Rect webpEffortLblR = fx.rect(webpEffortLblSlot);
    const flex::Rect webpEffortSegR = fx.rect(webpEffortSegSlot);
    const flex::Rect jpegChromaLblR = fx.rect(jpegChromaLblSlot);
    const flex::Rect jpegChromaSegR = fx.rect(jpegChromaSegSlot);
    const flex::Rect avifChromaLblR = fx.rect(avifChromaLblSlot);
    const flex::Rect avifChromaSegR = fx.rect(avifChromaSegSlot);
    const flex::Rect speedLblR = fx.rect(speedLblSlot);
    const flex::Rect speedSegR = fx.rect(speedSegSlot);

    const flex::Rect accRuleR = fx.rect(accRuleSlot);
    const flex::Rect dirBoxR = fx.rect(dirBox);
    const flex::Rect dirIconR = fx.rect(dirIconSlot);
    const flex::Rect dirPathR = fx.rect(dirPathSlot);
    const flex::Rect dirResetR = fx.rect(dirResetSlot);
    const flex::Rect tmplLblR = fx.rect(tmplLblSlot);
    const flex::Rect tmplInR = fx.rect(tmplInSlot);
    const flex::Rect tmplPreviewR = fx.rect(tmplPreviewSlot);
    const flex::Rect policyLblR = fx.rect(policyLblSlot);
    const flex::Rect policySegR = fx.rect(policySegSlot);
    const flex::Rect skipRowR = fx.rect(skipSlots.row);
    const flex::Rect skipTitleR = fx.rect(skipSlots.tSlot);
    const flex::Rect skipSwR = fx.rect(skipSlots.swSlot);
    const flex::Rect ovRowR = fx.rect(ovSlots.row);
    const flex::Rect ovTitleR = fx.rect(ovSlots.tSlot);
    const flex::Rect ovSwR = fx.rect(ovSlots.swSlot);
    const flex::Rect bkRowR = fx.rect(bkSlots.row);
    const flex::Rect bkTitleR = fx.rect(bkSlots.tSlot);
    const flex::Rect bkSwR = fx.rect(bkSlots.swSlot);

    const bool mouseOutsideScroll = !modal && !ctl::mouseIn(scrollViewport.p0(), scrollViewport.p1());
    if (mouseOutsideScroll) {
        io.MousePos = ImVec2(-1.0e6f, -1.0e6f);
    }

    dl->PushClipRect(scrollViewport.p0(), scrollViewport.p1(), true);

    auto ensureVisibleOnFocus = [&](const flex::Rect& r) {
        if ((ImGui::IsItemActive() || (ImGui::IsItemFocused() && io.NavVisible)) && maxInspScroll > 0.0f) {
            if (r.y < scrollViewport.y) {
                state.scrollTarget = std::max(0.0f, state.scrollTarget - (scrollViewport.y - r.y) - spMd);
            } else if (r.bottom() > scrollViewport.bottom()) {
                state.scrollTarget = std::min(maxInspScroll, state.scrollTarget + (r.bottom() - scrollViewport.bottom()) + spMd);
            }
        }
    };

    const bool dark = (geist::mode() == geist::Mode::Dark);

    // ── Section 0: 预设 ──
    ctl::eyebrowHeader(dl, mediumFont, presetHdrR.p0(), presetHdrR.w, tr(Key::InspectorSecPreset),
                       presetModText, t.mute, t.accent);
    {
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
            if (presetHasActive && preset.id == snap.active_preset_id) {
                presetIdx = static_cast<int>(presetIds.size()) - 1;
            }
        }
        presetLabels.reserve(presetLabelsStorage.size());
        for (const auto& s : presetLabelsStorage) presetLabels.push_back(s.c_str());

        if (!presetLabels.empty() &&
            ctl::selectField(dl, ImGui::GetID("##preset_select"), presetSelR.p0(), presetSelR.size(),
                             presetLabels.data(), static_cast<int>(presetLabels.size()), presetIdx,
                             sansFont, !isRunning, smallFs)) {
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
        ensureVisibleOnFocus(presetSelR);

        const bool mouseInInsp = !mouseOutsideScroll && !modal && !ctl::menuLayerActive();

        if (fx.isVisible(presetActRow.handle())) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##preset_save"), tr(Key::InspectorPresetSave), sansFont,
                                     presetSaveR.p0(), presetSaveR.p1(), nullptr, presetCanSave, false, labelFs)) {
                app.saveActivePreset();
            }
            if (presetIsBuiltin && !isRunning) {
                const bool saveRoHov = mouseInInsp && ctl::mouseIn(presetSaveR.p0(), presetSaveR.p1());
                ctl::tooltip(dl, ImGui::GetID("##preset_save_ro_tip"), presetSaveR.p0(), presetSaveR.p1(),
                             tr(Key::InspectorPresetBuiltinReadOnlyTip), sansFont, saveRoHov, false);
            }
            ensureVisibleOnFocus(presetSaveR);

            if (ctl::secondaryButton(dl, ImGui::GetID("##preset_save_as"), tr(Key::InspectorPresetSaveAs), sansFont,
                                     presetSaveAsR.p0(), presetSaveAsR.p1(), nullptr, !isRunning, false, labelFs)) {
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
            ensureVisibleOnFocus(presetSaveAsR);

            if (ctl::secondaryButton(dl, ImGui::GetID("##preset_reset"), tr(Key::CommonReset), sansFont,
                                     presetResetR.p0(), presetResetR.p1(), nullptr, presetCanReset, false, labelFs)) {
                app.resetActivePreset();
            }
            ensureVisibleOnFocus(presetResetR);

            if (fx.isVisible(presetRenameSlot)) {
                if (ctl::secondaryButton(dl, ImGui::GetID("##preset_rename"), tr(Key::InspectorPresetRename), sansFont,
                                         presetRenameR.p0(), presetRenameR.p1(), nullptr, presetCanRename, false, labelFs)) {
                    state.presetRenameOpen = !state.presetRenameOpen;
                    state.presetSaveAsOpen = false;
                    state.presetDeleteConfirmOpen = false;
                    state.presetDeleteTargetId.clear();
                    state.presetSaveAsError.clear();
                    if (state.presetRenameOpen && activePreset && !activePreset->builtin) {
                        state.presetRenameTargetId = activePreset->id;
                        const size_t copyN = std::min(activePreset->name.size(), sizeof(state.presetNameBuf) - 1);
                        std::memcpy(state.presetNameBuf, activePreset->name.data(), copyN);
                        state.presetNameBuf[copyN] = '\0';
                        state.presetSaveAsFocus = true;
                    } else {
                        state.presetRenameTargetId.clear();
                    }
                }
                ensureVisibleOnFocus(presetRenameR);
            }

            if (ctl::iconAction(dl, ImGui::GetID("##preset_delete"), presetDelR.p0(), presetActH,
                                "trash", presetCanDelete ? tr(Key::InspectorPresetDeleteTip) : nullptr,
                                sansFont, dp(14.0f), rMd, presetCanDelete, true, true)) {
                if (activePreset && !activePreset->builtin) {
                    state.presetDeleteConfirmOpen = true;
                    state.presetDeleteTargetId = activePreset->id;
                    state.presetSaveAsOpen = false;
                    state.presetRenameOpen = false;
                    state.presetRenameTargetId.clear();
                    state.presetSaveAsError.clear();
                }
            }
            if (presetIsBuiltin && !isRunning) {
                const bool delRoHov = mouseInInsp && ctl::mouseIn(presetDelR.p0(), presetDelR.p1());
                ctl::tooltip(dl, ImGui::GetID("##preset_del_ro_tip"), presetDelR.p0(), presetDelR.p1(),
                             tr(Key::InspectorPresetBuiltinReadOnlyTip), sansFont, delRoHov, false);
            }
            ensureVisibleOnFocus(presetDelR);
        } else if (fx.isVisible(presetDelConfirmRow.handle())) {
            dl->AddRectFilled(presetDelBarR.p0(), presetDelBarR.p1(), t.dangerBg, rMd);
            dl->AddRect(presetDelBarR.p0(), presetDelBarR.p1(), t.errorBorder, rMd, 0, hairlinePx());
            drawTextFit(dl, sansFont, labelFs, presetDelPromptR, t.error, presetDelPrompt, delPromptSz.x);
            const bool confirmDel = ctl::secondaryButton(
                dl, ImGui::GetID("##preset_del_confirm"), tr(Key::InspectorPresetDeleteConfirm), sansFont,
                presetDelConfirmBtnR.p0(), presetDelConfirmBtnR.p1(), nullptr, !isRunning, true, labelFs);
            ensureVisibleOnFocus(presetDelConfirmBtnR);
            const bool cancelDel = ctl::secondaryButton(
                dl, ImGui::GetID("##preset_del_cancel"), tr(Key::ModelsCancel), sansFont,
                presetDelCancelBtnR.p0(), presetDelCancelBtnR.p1(), nullptr, !isRunning, false, labelFs);
            ensureVisibleOnFocus(presetDelCancelBtnR);

            if (confirmDel && activePreset && !activePreset->builtin) {
                app.deletePreset(activePreset->id);
                state.presetDeleteConfirmOpen = false;
                state.presetDeleteTargetId.clear();
            } else if (cancelDel || (!modal && !ctl::menuLayerActive() &&
                       ctl::modalDismiss(ImGui::GetID("##preset_del_esc"), {.onEscape = true}))) {
                state.presetDeleteConfirmOpen = false;
                state.presetDeleteTargetId.clear();
            }
        }

        if (fx.isVisible(presetSaveAsCol.handle())) {
            const ImVec2 inP0 = snapPt(presetNameInR.p0());
            const ImVec2 inP1 = snapPt(presetNameInR.p1());
            const float rInput = dp(geist::radius::MD);
            const float padX = dp(10.0f);
            const float textPx = snapFontPx(smallFs);
            const float padY = std::max(0.0f, (inP1.y - inP0.y - textPx) * 0.5f);

            dl->AddRectFilled(inP0, inP1, t.surface, rInput);
            ImGui::SetCursorScreenPos(ImVec2(inP0.x + padX, inP0.y));
            if (sansFont) ImGui::PushFont(sansFont, textPx);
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
            const bool gate = isRunning || ctl::menuLayerActive();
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
            if (sansFont) ImGui::PopFont();
            ensureVisibleOnFocus(presetNameInR);

            if (focused) {
                ctl::detail::inputFocusHalo(dl, inP0, inP1, rInput, true);
            } else {
                dl->AddRect(inP0, inP1, motion::mix(t.outlineInput, t.mute, hovT * 0.45f), rInput, 0, hairlinePx());
            }

            const char* confirmLabel = state.presetRenameOpen
                ? tr(Key::InspectorPresetRename)
                : tr(Key::InspectorPresetSave);
            const bool saveClicked = ctl::secondaryButton(
                dl, ImGui::GetID("##preset_save_as_confirm"), confirmLabel, sansFont,
                presetConfirmSaveR.p0(), presetConfirmSaveR.p1(), nullptr, !isRunning, false, labelFs);
            const bool cancelClicked = ctl::secondaryButton(
                dl, ImGui::GetID("##preset_save_as_cancel"), tr(Key::ModelsCancel), sansFont,
                presetCancelSaveR.p0(), presetCancelSaveR.p1(), nullptr, !isRunning, false, labelFs);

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
            } else if (cancelClicked || (!modal && !ctl::menuLayerActive() &&
                       ctl::modalDismiss(ImGui::GetID("##preset_save_as_esc"), {.onEscape = true}))) {
                state.presetSaveAsOpen = false;
                state.presetRenameOpen = false;
                state.presetRenameTargetId.clear();
                state.presetSaveAsError.clear();
            }

            if (fx.isVisible(presetSaveAsErrSlot)) {
                drawTextFit(dl, sansFont, labelFs, presetSaveAsErrR, t.error,
                            state.presetSaveAsError.c_str(), presetErrSz.x);
            }
        }
    }
    ctl::hairlineRule(dl, presetRuleR.x, presetRuleR.right(), presetRuleR.y, t.outline);

    // ── Section 1: 模型 ──
    ctl::eyebrowHeader(dl, mediumFont, hdr1R.p0(), hdr1R.w, tr(Key::InspectorSecModel), modHeadRight, t.mute,
                       (mod.downloading && !snap.download_cancelling) ? t.ink : t.mute);
    if (fx.isVisible(mpCancelSlot)) {
        const bool cancelling = snap.download_cancelling;
        if (ctl::iconAction(dl, ImGui::GetID("##mp_cancel_dl"), mpCancelR.p0(), dlCancelBox, "x",
                            tr(cancelling ? Key::ModelsCancelling : Key::ModelsCancelDownload), sansFont, dp(11.5f),
                            dlCancelBox * 0.5f, !cancelling, false, true)) {
            app.cancelModelDownload();
        }
        ensureVisibleOnFocus(mpCancelR);
    }
    {
        ui.modelTriggerRect = {mpR.x, mpR.y, mpR.right(), mpR.bottom()};
        ImGui::SetCursorScreenPos(mpR.p0());
        const bool trigClicked = ImGui::InvisibleButton("##model_picker_btn", mpR.size());
        const bool trigHov = ImGui::IsItemHovered();
        const bool trigHeld = ImGui::IsItemActive();
        const bool trigFocused = ImGui::IsItemFocused();
        ensureVisibleOnFocus(mpR);
        ctl::hoverCursor(trigHov);

        const float press = motion::pressScale(ImGui::GetID("##mp_press"), trigHeld, motion::PRESS_SCALE);
        ImVec2 card0, card1;
        ctl::detail::scaled(mpR.p0(), mpR.p1(), press, card0, card1);

        const float hovT = motion::hoverFactor(ImGui::GetID("##mp_hov"), trigHov || ui.showModelPicker);
        const float liftT = trigHeld ? 1.0f : hovT;
        const float detachT = std::clamp(ui.modelPickerAnimT, 0.0f, 1.0f);
        const float restAlpha = 1.0f - detachT * 0.72f;
        const ImU32 trigHovBg = dark ? (trigHeld ? t.highest : t.high) : (trigHeld ? t.high : t.container);
        const ImU32 trigFill = motion::mix(t.surface, trigHovBg, liftT);
        const ImU32 trigBorder = motion::mix(t.outline, t.outlineStrong, liftT);
        dl->AddRectFilled(card0, card1, withAlpha(trigFill, restAlpha), rMd);
        dl->AddRect(card0, card1, withAlpha(trigBorder, restAlpha), rMd, 0, hairlinePx());
        ctl::detail::focusRing(dl, mpR.p0(), mpR.p1(), rMd, trigFocused);

        const ImU32 nameCol = withAlpha((mod.installed || snap.model.empty())
            ? t.ink
            : motion::mix(t.mute, t.ink, liftT * 0.6f), restAlpha);
        drawTextFit(dl, mediumFont, bodyFs, mpNameR, nameCol, mod.displayShort, modNameSz.x);
        constexpr float kPi = 3.14159265f;
        drawChevronRotated(dl, mpChevR.center(), dp(15.0f), detachT * kPi,
                           withAlpha(motion::mix(t.mute, t.ink, liftT), restAlpha), dp(1.6f));

        ctl::metaChip(dl, monoFont, mpScaleR.p0(), modScaleBuf, 0, withAlpha(t.ink, restAlpha),
                      withAlpha(t.tagBg, restAlpha), metaChipH, chipPadX);
        for (int ti = 0; ti < modSceneTags.count; ++ti) {
            ctl::metaChip(dl, sansFont, mpSceneRs[static_cast<size_t>(ti)].p0(), modSceneTags.tags[ti],
                          0, withAlpha(t.body, restAlpha), withAlpha(t.tagBg, restAlpha),
                          metaChipH, chipPadX);
        }
        if (mod.recommended) {
            ctl::recChip(dl, sansFont, mpRecR.p0(), tr(Key::CommonRecommended), metaChipH, chipPadX);
        }

        if (trigClicked) {
            ui.showModelPicker = !ui.showModelPicker;
            if (ui.showModelPicker) {
                ui.modelPickerOriginRect = ui.modelTriggerRect;
                ui.modelPickerHasOrigin = true;
                pickerState.reset();
            }
        }
    }
    if (fx.isVisible(mpBarSlot)) {
        ctl::progressBar(dl, ImGui::GetID("##mp_dl_bar"), mpBarR.p0(), mpBarR.w,
                         static_cast<float>(snap.download_pct) / 100.0f, dlBarH);
    }

    // ── Section 2: 输出 ──
    ctl::eyebrowHeader(dl, mediumFont, hdr2R.p0(), tr(Key::InspectorSecOutput));

    const char* fmtLabels[8] = {tr(Key::CommonFollow), "PNG", "JPEG", "WebP", "GIF", "AVIF", "TIFF", "BMP"};
    static constexpr const char* fmtVals[8] = {"", "png", "jpg", "webp", "gif", "avif", "tiff", "bmp"};
    int fmtIdx = 0;
    if (!snap.overwrite_original) {
        const std::string_view curFmt = (snap.format == "tif") ? std::string_view("tiff") : std::string_view(snap.format);
        for (int i = 0; i < 8; ++i) {
            if (curFmt == fmtVals[i]) {
                fmtIdx = i;
                break;
            }
        }
    }
    const bool fmtChanged = ctl::selectField(dl, ImGui::GetID("##fmt"), fmtSegR.p0(), fmtSegR.size(), fmtLabels, 8,
                                             fmtIdx, sansFont, !snap.overwrite_original, labelFs);
    if (snap.overwrite_original) {
        ctl::tooltip(dl, ImGui::GetID("fmt_locked_tip"), fmtSegR.p0(), fmtSegR.p1(),
                     tr(Key::InspectorFmtLockedTip), sansFont, ctl::mouseIn(fmtSegR.p0(), fmtSegR.p1()), false);
    }
    if (fmtChanged && !snap.overwrite_original) {
        app.setFormat(fmtVals[fmtIdx]);
    }

    if (fx.isVisible(animHintSlot)) {
        dl->AddText(sansFont, snapFontPx(labelFs), snapPt(animHintR.p0()), t.mute, animHintBuf, nullptr, animHintR.w);
    }
    if (fx.isVisible(animWarnCard.handle())) {
        const ImVec2 w0 = snapPt(animWarnCardR.p0());
        const ImVec2 w1 = snapPt(animWarnCardR.p1());
        dl->AddRectFilled(w0, w1, withAlpha(t.warning, dark ? 0.12f : 0.09f), rMd);
        dl->AddRect(w0, w1, withAlpha(t.warning, 0.55f), rMd, 0, hairlinePx());
        dl->AddText(sansFont, snapFontPx(labelFs), snapPt(animWarnTxtR.p0()), t.ink, animWarnBuf, nullptr,
                    animWarnTxtR.w);
        if (fx.isVisible(animWarnBtnSlot)) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##anim_switch_fmt"), animSwitchBtnBuf, mediumFont,
                                     animWarnBtnR.p0(), animWarnBtnR.p1(), nullptr, !isRunning, false, labelFs)) {
                app.setFormat(switchTargetFmt);
            }
            ensureVisibleOnFocus(animWarnBtnR);
        }
    }

    // Output sizing controls (Native / Scale / Custom + live target dimensions).
    drawTextCenteredY(dl, sansFont, bodyFs, sizeLblR.x, sizeLblR.y, sizeLblR.bottom(),
                      t.body, tr(Key::InspectorOutputSize));
    if (sizeResLabel && fx.isVisible(sizeResSlot)) {
        drawTextCenteredY(dl, monoFont, monoFs, sizeResR.x, sizeResR.y, sizeResR.bottom(),
                          sizeResInvalid ? t.error : t.mute, sizeResLabel);
    }
    {
        const char* sizeModeLabels[3] = {
            tr(Key::InspectorSizeNative),
            tr(Key::InspectorSizeScale),
            tr(Key::InspectorSizeCustom),
        };
        const char* sizeModeVals[3] = {"native", "scale", "custom"};
        int sizeModeIdx = sizeModeScale ? 1 : (sizeModeCustom ? 2 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##size_mode"), sizeModeSegR.p0(), sizeModeSegR.size(),
                           sizeModeLabels, 3, sizeModeIdx, sansFont, smallFs, isRunning, true)) {
            app.setOutputSizeMode(sizeModeVals[sizeModeIdx]);
            if (sizeModeIdx == 2 && hasActiveDims && snap.output_width == 0 && snap.output_height == 0) {
                const int effScale = snap.double_upscale ? (mod.scale * mod.scale) : mod.scale;
                app.setOutputWidth(std::clamp(activeItem->width * effScale, 1, upix::kOutputDimMax));
                app.setOutputHeight(std::clamp(activeItem->height * effScale, 1, upix::kOutputDimMax));
            }
        }
    }
    if (fx.isVisible(sizeScaleSegSlot)) {
        static constexpr const char* kScaleLabels[5] = {"1×", "1.5×", "2×", "3×", "4×"};
        static constexpr double kScaleVals[5] = {1.0, 1.5, 2.0, 3.0, 4.0};
        int scaleIdx = 2;
        double bestDiff = 1e9;
        for (int i = 0; i < 5; ++i) {
            const double diff = std::abs(snap.output_scale - kScaleVals[i]);
            if (diff < bestDiff) {
                bestDiff = diff;
                scaleIdx = i;
            }
        }
        if (ctl::segmented(dl, ImGui::GetID("##size_scale"), sizeScaleSegR.p0(), sizeScaleSegR.size(),
                           kScaleLabels, 5, scaleIdx, monoFont, smallFs, isRunning, true)) {
            app.setOutputScale(kScaleVals[scaleIdx]);
        }
    }
    if (fx.isVisible(sizeCustomCol.handle())) {
        drawTextCenteredY(dl, sansFont, smallFs, wLblR.x, wLblR.y, wLblR.bottom(),
                          t.mute, tr(Key::InspectorWidth));
        int wVal = snap.output_width;
        if (ctl::dimensionInput(dl, ImGui::GetID("##out_w_input"), wInR.p0(), wInR.w,
                                wVal, 0, upix::kOutputDimMax, monoFont, !isRunning)) {
            app.setOutputWidth(wVal);
            if (snap.lock_aspect && hasActiveDims && wVal > 0) {
                const int linkedH = std::clamp(
                    static_cast<int>(std::llround(
                        static_cast<double>(activeItem->height) * wVal /
                        static_cast<double>(activeItem->width))),
                    1, upix::kOutputDimMax);
                app.setOutputHeight(linkedH);
            }
        }
        ensureVisibleOnFocus(wInR);

        drawTextCenteredY(dl, sansFont, smallFs, hLblR.x, hLblR.y, hLblR.bottom(),
                          t.mute, tr(Key::InspectorHeight));
        int hVal = snap.output_height;
        if (ctl::dimensionInput(dl, ImGui::GetID("##out_h_input"), hInR.p0(), hInR.w,
                                hVal, 0, upix::kOutputDimMax, monoFont, !isRunning)) {
            app.setOutputHeight(hVal);
            if (snap.lock_aspect && hasActiveDims && hVal > 0) {
                const int linkedW = std::clamp(
                    static_cast<int>(std::llround(
                        static_cast<double>(activeItem->width) * hVal /
                        static_cast<double>(activeItem->height))),
                    1, upix::kOutputDimMax);
                app.setOutputWidth(linkedW);
            }
        }
        ensureVisibleOnFocus(hInR);

        drawTextCenteredY(dl, sansFont, smallFs, lockLblR.x, lockLblR.y, lockLblR.bottom(),
                          t.body, tr(Key::InspectorLockAspect));
        bool nextLock = snap.lock_aspect;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_lock_aspect"), lockSwR.p0(), nextLock, !isRunning)) {
            app.setLockAspect(nextLock);
        }
        ensureVisibleOnFocus(lockSwR);
    }
    {
        drawTextCenteredY(dl, sansFont, smallFs, doubleLblR.x, doubleLblR.y, doubleLblR.bottom(),
                          t.body, tr(Key::InspectorDoubleUpscale));
        bool nextDouble = snap.double_upscale;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_double_upscale"), doubleSwR.p0(), nextDouble, !isRunning)) {
            app.setDoubleUpscale(nextDouble);
        }
        ensureVisibleOnFocus(doubleSwR);
    }
    {
        drawTextCenteredY(dl, sansFont, smallFs, ttaLblR.x, ttaLblR.y, ttaLblR.bottom(),
                          t.body, tr(Key::SettingsTtaMode));
        bool nextTta = snap.tta_mode;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_tta_mode"), ttaSwR.p0(), nextTta, !isRunning)) {
            app.setTtaMode(nextTta);
        }
        ensureVisibleOnFocus(ttaSwR);
    }

    if (fx.isVisible(bitDepthGroup.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, bitDepthLblR.x, bitDepthLblR.y, bitDepthLblR.bottom(),
                          t.body, tr(Key::SettingsBitDepth));
        const char* bdLabels[3] = {
            tr(Key::CommonAuto),
            tr(Key::BitDepth8),
            tr(Key::BitDepth16),
        };
        static constexpr upix::BitDepth bdVals[3] = {
            upix::BitDepth::Auto,
            upix::BitDepth::Bit8,
            upix::BitDepth::Bit16,
        };
        int bdIdx = (snap.bit_depth == upix::BitDepth::Bit8) ? 1
                  : (snap.bit_depth == upix::BitDepth::Bit16 ? 2 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##bit_depth"), bitDepthSegR.p0(), bitDepthSegR.size(),
                           bdLabels, 3, bdIdx, sansFont, smallFs, isRunning, true)) {
            app.setBitDepth(bdVals[bdIdx]);
        }
        ensureVisibleOnFocus(bitDepthSegR);
    }

    if (fx.isVisible(pngRow.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, pngLblR.x, pngLblR.y, pngLblR.bottom(),
                          t.body, tr(Key::SettingsPngCompression));
        const char* pngLabels[11] = {
            tr(Key::CommonAuto), "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
        };
        static constexpr int pngVals[11] = {-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        int pngIdx = 0;
        for (int i = 0; i < 11; ++i) {
            if (snap.png_level == pngVals[i]) {
                pngIdx = i;
                break;
            }
        }
        if (ctl::selectField(dl, ImGui::GetID("##png_level"), pngSelR.p0(), pngSelR.size(),
                             pngLabels, 11, pngIdx, sansFont, true, smallFs)) {
            app.setPngLevel(pngVals[pngIdx]);
        }
        ensureVisibleOnFocus(pngSelR);
    }

    if (fx.isVisible(webpLosslessRow.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, webpLosslessLblR.x, webpLosslessLblR.y, webpLosslessLblR.bottom(),
                          t.body, tr(Key::SettingsWebpLossless));
        bool nextLossless = snap.webp_lossless;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_webp_lossless"), webpLosslessSwR.p0(), nextLossless, true)) {
            app.setWebpLossless(nextLossless);
        }
        ensureVisibleOnFocus(webpLosslessSwR);
    }

    if (fx.isVisible(qGroup.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, qLblR.x, qLblR.y, qLblR.bottom(), t.body,
                          tr(Key::InspectorQuality));
        int q = snap.quality;
        if (ctl::qualityInput(dl, ImGui::GetID("##q_input"), qInR.p0(), q, 1, 100, monoFont)) {
            app.setQuality(q);
        }
        ensureVisibleOnFocus(qInR);
        if (ctl::qualitySlider(dl, ImGui::GetID("##q_slider"), qSliderR.p0(), qSliderR.w, q, 1, 100)) {
            app.setQuality(q);
        }
        ensureVisibleOnFocus(qSliderR);
    }

    if (fx.isVisible(webpEffortGroup.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, webpEffortLblR.x, webpEffortLblR.y, webpEffortLblR.bottom(),
                          t.body, tr(Key::SettingsWebpEffort));
        const char* effortLabels[4] = {
            tr(Key::CommonAuto),
            tr(Key::SettingsSpeedFast),
            tr(Key::SettingsSpeedBalanced),
            tr(Key::SettingsSpeedFine),
        };
        static constexpr int effortVals[4] = {-1, 0, 4, 6};
        int effortIdx = (snap.webp_method < 0) ? 0
                      : (snap.webp_method <= 2 ? 1 : (snap.webp_method <= 4 ? 2 : 3));
        if (ctl::segmented(dl, ImGui::GetID("##webp_effort"), webpEffortSegR.p0(), webpEffortSegR.size(),
                           effortLabels, 4, effortIdx, sansFont, smallFs, false, true)) {
            app.setWebpMethod(effortVals[effortIdx]);
        }
        ensureVisibleOnFocus(webpEffortSegR);
    }

    if (fx.isVisible(jpegChromaGroup.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, jpegChromaLblR.x, jpegChromaLblR.y, jpegChromaLblR.bottom(),
                          t.body, tr(Key::SettingsChroma));
        static constexpr const char* jpegChromaLabels[3] = {"4:2:0", "4:2:2", "4:4:4"};
        static constexpr int jpegChromaVals[3] = {420, 422, 444};
        int chromaIdx = (snap.jpeg_subsampling == 444) ? 2 : (snap.jpeg_subsampling == 422 ? 1 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##jpeg_chroma"), jpegChromaSegR.p0(), jpegChromaSegR.size(),
                           jpegChromaLabels, 3, chromaIdx, monoFont, smallFs, false, true)) {
            app.setJpegSubsampling(jpegChromaVals[chromaIdx]);
        }
        ensureVisibleOnFocus(jpegChromaSegR);
    }

    if (fx.isVisible(avifChromaRow.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, avifChromaLblR.x, avifChromaLblR.y, avifChromaLblR.bottom(),
                          t.body, tr(Key::SettingsChroma));
        static constexpr const char* avifChromaLabels[2] = {"4:2:0", "4:4:4"};
        static constexpr int avifChromaVals[2] = {420, 444};
        int chromaIdx = (snap.avif_subsampling == 444) ? 1 : 0;
        if (ctl::segmented(dl, ImGui::GetID("##avif_chroma"), avifChromaSegR.p0(), avifChromaSegR.size(),
                           avifChromaLabels, 2, chromaIdx, monoFont, smallFs, false, true)) {
            app.setAvifSubsampling(avifChromaVals[chromaIdx]);
        }
        ensureVisibleOnFocus(avifChromaSegR);
    }

    if (fx.isVisible(speedRow.handle())) {
        drawTextCenteredY(dl, sansFont, bodyFs, speedLblR.x, speedLblR.y, speedLblR.bottom(),
                          t.body, tr(Key::SettingsEncodeSpeed));
        const char* spdLabels[3] = {
            tr(Key::SettingsSpeedFine),
            tr(Key::SettingsSpeedBalanced),
            tr(Key::SettingsSpeedFast),
        };
        const int spdVals[3] = {4, 6, 8};
        int spdIdx = 1;
        for (int i = 0; i < 3; ++i) {
            if (snap.avif_speed == spdVals[i]) {
                spdIdx = i;
                break;
            }
        }
        if (ctl::segmented(dl, ImGui::GetID("##spd"), speedSegR.p0(), speedSegR.size(),
                           spdLabels, 3, spdIdx, sansFont, smallFs, false, true)) {
            app.setAvifSpeed(spdVals[spdIdx]);
        }
    }

    // ── Section 3: 导出 (always expanded) ──
    ctl::hairlineRule(dl, accRuleR.x, accRuleR.right(), accRuleR.y, t.outline);

    {
        const bool resetVis = fx.isVisible(dirResetSlot);
        const float hitRight = resetVis ? (dirResetR.x - dp(4.0f)) : (dirBoxR.right() - spSm);
        const ImVec2 hitP0 = snapPt(dirBoxR.p0());
        const ImVec2 hitP1 = snapPt(std::max(hitP0.x + dp(8.0f), hitRight), dirBoxR.bottom());

        bool dirPathClicked = false;
        bool dirPathHov = false;
        if (!dirLocked) {
            ImGui::SetCursorScreenPos(hitP0);
            dirPathClicked = ImGui::InvisibleButton("##dir_box_hit", ImVec2(hitP1.x - hitP0.x, hitP1.y - hitP0.y));
            dirPathHov = ImGui::IsItemHovered();
            ctl::hoverCursor(dirPathHov);
        }
        const bool dirAnyHov = !dirLocked && ctl::mouseIn(dirBoxR.p0(), dirBoxR.p1());
        const float dirPathHovT = motion::hoverFactor(ImGui::GetID("##dir_path_hov"), dirPathHov);
        const float dirBorderHovT = motion::hoverFactor(ImGui::GetID("##dir_border_hov"), dirAnyHov);

        const ImU32 dirFill = motion::mix(t.surface, dark ? t.high : t.container, dirPathHovT);
        const ImU32 dirBorder = motion::mix(t.outline, t.outlineStrong, dirBorderHovT);
        dl->AddRectFilled(dirBoxR.p0(), dirBoxR.p1(), dirFill, rMd);
        dl->AddRect(dirBoxR.p0(), dirBoxR.p1(), dirBorder, rMd, 0, hairlinePx());
        drawIcon(dl, "export", dirIconR.center(), dp(15.0f),
                 dirLocked ? t.faint : motion::mix(t.mute, t.ink, dirPathHovT));
        drawTextFit(dl, outFont, outFontPx, dirPathR,
                    dirLocked ? t.faint : motion::mix(t.body, t.ink, dirPathHovT), outLabel, outSz.x);
        if (!dirLocked && (hasCustom || outSz.x > dirPathR.w)) {
            ctl::tooltip(dl, ImGui::GetID("##dir_path_tip"), hitP0, hitP1, outLabel,
                         sansFont, dirPathHov, false);
        }

        if (resetVis) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##reset_outdir"), tr(Key::CommonReset), sansFont,
                                     dirResetR.p0(), dirResetR.p1())) {
                app.setCustomOutDir("");
            }
            ensureVisibleOnFocus(dirResetR);
        }
        if (dirPathClicked) {
            SDL_ShowOpenFolderDialog(onFileDialog, dlgOutDir, window, nullptr, false);
        }
    }

    // Filename template input + live preview (disabled when overwrite_original is active).
    {
        const bool tmplDisabled = dirLocked || isRunning;
        drawTextCenteredY(dl, sansFont, bodyFs, tmplLblR.x, tmplLblR.y, tmplLblR.bottom(),
                          tmplDisabled ? t.faint : t.body, tr(Key::InspectorFilenameTemplate));

        static char tmplBuf[256] = {};
        static std::string tmplSynced;
        const ImGuiID tmplId = ImGui::GetID("##filename_template");
        const ImVec2 inP0 = snapPt(tmplInR.p0());
        const ImVec2 inP1 = snapPt(tmplInR.p1());
        const float rInput = dp(geist::radius::MD);
        const float padX = dp(10.0f);
        const float textPx = snapFontPx(monoFs);
        const float padY = std::max(0.0f, (inP1.y - inP0.y - textPx) * 0.5f);

        if (tmplSynced != snap.filename_template) {
            const size_t n = std::min(snap.filename_template.size(), sizeof(tmplBuf) - 1);
            std::memcpy(tmplBuf, snap.filename_template.data(), n);
            tmplBuf[n] = '\0';
            tmplSynced = snap.filename_template;
        }

        dl->AddRectFilled(inP0, inP1, tmplDisabled ? t.container : t.surface, rInput);
        ImGui::SetCursorScreenPos(ImVec2(inP0.x + padX, inP0.y));
        if (monoFont) ImGui::PushFont(monoFont, textPx);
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
        if (monoFont) ImGui::PopFont();
        ensureVisibleOnFocus(tmplInR);

        if (focused) {
            ctl::detail::inputFocusHalo(dl, inP0, inP1, rInput, true);
        } else {
            dl->AddRect(inP0, inP1,
                        tmplDisabled ? t.outline : motion::mix(t.outlineInput, t.mute, hovT * 0.45f),
                        rInput, 0, hairlinePx());
        }
        (void)tmplId;

        drawTextFit(dl, monoFont, monoFs, tmplPreviewR,
                    tmplDisabled ? t.faint : t.mute, tmplPreviewText.c_str(), tmplPreviewSz.x);
    }

    // Overwrite policy selector (disabled when overwrite_original is active).
    {
        const bool policyLocked = dirLocked || isRunning;
        drawTextCenteredY(dl, sansFont, bodyFs, policyLblR.x, policyLblR.y, policyLblR.bottom(),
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
                           policyLabels, 3, policyIdx, sansFont, smallFs, policyLocked, true)) {
            const upix::OverwritePolicy policies[3] = {
                upix::OverwritePolicy::Overwrite,
                upix::OverwritePolicy::Skip,
                upix::OverwritePolicy::Rename,
            };
            app.setOverwritePolicy(policies[policyIdx]);
        }
        ensureVisibleOnFocus(policySegR);
    }

    const float rowHoverPadX = dp(10.0f);
    auto drawSwitchRow = [&](const char* hitId, const char* hovId, const char* swId,
                             const flex::Rect& rowR, const flex::Rect& titleR, const flex::Rect& swR,
                             const char* title, float titleW, bool currentVal) -> std::pair<bool, bool> {
        const ImVec2 r0 = snapPt(rowR.x - rowHoverPadX, rowR.y);
        const ImVec2 r1 = snapPt(rowR.right() + rowHoverPadX, rowR.bottom());
        bool lblClicked = false;
        bool lblHov = false;
        if (!isRunning) {
            const float hitW = std::max(dp(16.0f), swR.x - r0.x);
            ImGui::SetCursorScreenPos(r0);
            lblClicked = ImGui::InvisibleButton(hitId, ImVec2(hitW, r1.y - r0.y));
            lblHov = ImGui::IsItemHovered();
        }
        const bool rowHov = !isRunning && (lblHov || ctl::mouseIn(r0, r1));
        ctl::hoverCursor(rowHov);
        const float hovT = motion::hoverFactor(ImGui::GetID(hovId), rowHov);
        if (hovT > 0.01f) {
            ctl::hoverWashAlpha(dl, r0, r1, rMd, hovT, dark ? 0.05f : 0.04f);
        }
        drawTextFit(dl, sansFont, bodyFs, titleR, !isRunning ? t.ink : t.mute, title, titleW);
        bool nextVal = currentVal;
        const bool toggled = ctl::toggleSwitch(dl, ImGui::GetID(swId), swR.p0(), nextVal, !isRunning);
        ensureVisibleOnFocus(swR);
        if (lblClicked) {
            nextVal = !currentVal;
        }
        return {toggled || lblClicked, nextVal};
    };

    if (const auto [changed, nextSkip] = drawSwitchRow("##skip_lbl_hit", "##skip_lbl_hov", "##sw_skip_upscaled",
                                                        skipRowR, skipTitleR, skipSwR, skipTitle, skipTSz.x,
                                                        !snap.force);
        changed && nextSkip != !snap.force) {
        app.setForce(!nextSkip);
    }

    if (const auto [changed, nextOv] = drawSwitchRow("##ov_lbl_hit", "##ov_lbl_hov", "##sw_overwrite",
                                                      ovRowR, ovTitleR, ovSwR, ovTitle, ovTSz.x,
                                                      snap.overwrite_original);
        changed && nextOv != snap.overwrite_original) {
        app.setOverwriteOriginal(nextOv);
        if (nextOv) app.setBackupOriginal(true);
    }

    if (fx.isVisible(bkSlots.swSlot)) {
        if (const auto [changed, nextBk] = drawSwitchRow("##bk_lbl_hit", "##bk_lbl_hov", "##sw_backup",
                                                          bkRowR, bkTitleR, bkSwR, bkTitle, bkTSz.x,
                                                          snap.backup_original);
            changed && nextBk != snap.backup_original) {
            app.setBackupOriginal(nextBk);
        }
    }

    ctl::scrollThumb(dl, ImGui::GetID("wb.insp_thumb"), scrollViewport.p0(), scrollViewport.p1(), state.scroll, state.scrollTarget, contentH);
    dl->PopClipRect();

    if (mouseOutsideScroll && !modal) {
        io.MousePos = savedMousePos;
    }

    // 4. Render Sticky CTA Dock using rects already solved by paneFx.
    ctl::hairlineRule(dl, inspRect.x, inspRect.right(), inspSeamY, t.outline);

    const flex::Rect priR = paneFx.rect(ctaPrimarySlot);
    const flex::Rect copyR = paneFx.rect(ctaCopySlot);
    const flex::Rect secR = paneFx.rect(ctaSecondarySlot);
    const flex::Rect icoR = paneFx.rect(ctaIconSlot);

    // Resolve active primary CTA target metadata uniformly so mode & label changes morph smoothly.
    const bool isCancelMode = (ctaMode == CtaMode::CancelRunning);
    bool priEnabled = true;
    const char* priLabel = "";
    const char* priIcon = nullptr;
    if (ctaMode == CtaMode::CancelRunning) {
        priEnabled = (snap.job.phase == upix::gui::JobPhase::Running);
        priLabel = priEnabled ? tr(Key::InspectorCtaCancel) : tr(Key::WbPhaseCancelling);
    } else if (ctaMode == CtaMode::DownloadMissingModel) {
        priLabel = tr(Key::ModelsDownload);
        priIcon = "download";
    } else if (ctaMode == CtaMode::DisabledPrereq) {
        priEnabled = false;
        priLabel = snap.inputs.empty() ? tr(Key::InspectorCtaAddImageFirst) : tr(Key::InspectorCtaSelectModelFirst);
    } else if (ctaMode == CtaMode::CompareChanged) {
        priEnabled = !sizeResInvalid;
        priLabel = rerunLabel;
    } else if (ctaMode == CtaMode::CompareReady) {
        priEnabled = hasOut && !sizeResInvalid;
        priLabel = cmpOpenLabel;
    } else if (ctaMode == CtaMode::RetryFailed) {
        priEnabled = !sizeResInvalid;
        priLabel = retryFailedLabel;
    } else {
        priEnabled = !sizeResInvalid;
        const size_t doneCnt = snap.done_count;
        const bool resuming = !activeSkipped &&
            ((doneCnt > 0) || (snap.job.phase == upix::gui::JobPhase::Cancelled) || isError);
        priLabel = activeSkipped
            ? rerunLabel
            : (resuming ? tr(Key::InspectorCtaResume) : tr(Key::InspectorCtaStart));
    }
    const bool isDisabledMode = (ctaMode == CtaMode::DisabledPrereq) || (!priEnabled && !isCancelMode);

    if (state.curCtaLabel.empty()) {
        state.curCtaLabel = priLabel;
    } else if (state.curCtaLabel != priLabel) {
        state.prevCtaLabel = state.curCtaLabel;
        state.curCtaLabel = priLabel;
        state.ctaSwapStartSec = ImGui::GetTime();
    }
    float swapT = 1.0f;
    if (!motion::reduceMotion() && state.ctaSwapStartSec >= 0.0) {
        constexpr double kCtaSwapSec = 0.13;
        const double elapsed = ImGui::GetTime() - state.ctaSwapStartSec;
        if (elapsed < kCtaSwapSec) {
            const float u = std::clamp(static_cast<float>(elapsed / kCtaSwapSec), 0.0f, 1.0f);
            swapT = motion::settle(u);
            motion::markMotionActive();
        } else {
            state.ctaSwapStartSec = -1.0;
        }
    }

    const float cancelT = std::clamp(
        motion::springTo(ImGui::GetID("##cta_cancel_t"), isCancelMode ? 1.0f : 0.0f,
                         motion::fitted(145.0f, 0.88f), isCancelMode ? 1.0f : 0.0f),
        0.0f, 1.0f);
    const float disabledT = std::clamp(
        motion::springTo(ImGui::GetID("##cta_disabled_t"), isDisabledMode ? 1.0f : 0.0f,
                         motion::fitted(135.0f, 0.90f), isDisabledMode ? 1.0f : 0.0f),
        0.0f, 1.0f);

    bool priClicked = false;
    {
        const ImVec2 p0 = snapPt(priR.p0());
        const ImVec2 p1 = snapPt(priR.p1());
        const ImGuiID priId = ImGui::GetID("##inspector_primary_cta");
        const ctl::detail::Hit h = ctl::detail::hit(priId, p0, p1, priEnabled);
        const float hovT = motion::hoverFactor(ctl::detail::salt(priId, 5), priEnabled && h.hovered);
        const float pressT = motion::springTo(ctl::detail::salt(priId, 2),
                                              (priEnabled && h.held) ? 1.0f : 0.0f, motion::PRESS, 0.0f);
        const float pressClamp = std::clamp(pressT, 0.0f, 1.0f);
        const float sinkPx = snapPx(pressT * dp(1.4f) * (1.0f - cancelT) * (1.0f - disabledT));
        const float scaleMix = 1.0f - 0.025f * pressT * cancelT;
        ImVec2 q0, q1;
        ctl::detail::scaled(ImVec2(p0.x, p0.y + sinkPx), ImVec2(p1.x, p1.y + sinkPx),
                            priEnabled ? scaleMix : 1.0f, q0, q1);

        const bool darkCta = (geist::mode() == geist::Mode::Dark);
        const float primaryFactor = (1.0f - cancelT) * (1.0f - disabledT);
        if (primaryFactor > 0.08f && pressClamp < 0.85f) {
            ctl::detail::drawOuter(
                dl, q0, q1, rMd,
                ctl::shadowBlack(1.0f, 1.0f, 0.0f,
                                 (darkCta ? 0.30f : 0.18f) * primaryFactor * (1.0f - pressClamp)));
        }
        const ImU32 priBg = motion::mix(motion::mix(t.ink, t.inkHover, hovT), t.inkPress, pressClamp);
        const ImU32 cancelBg = motion::mix(motion::mix(t.dangerBg, t.dangerBgHover, hovT), t.dangerBgPress, pressClamp);
        const ImU32 activeBg = motion::mix(priBg, cancelBg, cancelT);
        const ImU32 finalBg = motion::mix(activeBg, t.ctaDisabledBg, disabledT);
        dl->AddRectFilled(q0, q1, finalBg, rMd);
        if (disabledT > 0.01f) {
            dl->AddRect(q0, q1, withAlpha(t.outline, disabledT), rMd, 0, hairlinePx());
        }

        const ImU32 priInk = t.onInk;
        const ImU32 cancelInk = priEnabled
            ? motion::mix(t.error, t.errorHover, std::max(hovT, pressClamp))
            : t.faint;
        const ImU32 finalInk = motion::mix(motion::mix(priInk, cancelInk, cancelT), t.ctaDisabledFg, disabledT);

        const float swapSlide = dp(6.0f);
        dl->PushClipRect(q0, q1, true);
        if (swapT < 0.99f && !state.prevCtaLabel.empty()) {
            const float outDy = snapPx(-swapT * swapSlide);
            drawIconLabelCentered(dl, ImVec2(q0.x, q0.y + outDy), ImVec2(q1.x, q1.y + outDy),
                                  mediumFont, bodyFs, nullptr, 0.0f, 0.0f,
                                  withAlpha(finalInk, 1.0f - swapT), state.prevCtaLabel.c_str());
        }
        const float inDy = snapPx((1.0f - swapT) * swapSlide);
        drawIconLabelCentered(dl, ImVec2(q0.x, q0.y + inDy), ImVec2(q1.x, q1.y + inDy),
                              mediumFont, bodyFs, priIcon, dp(15.0f), dp(8.0f),
                              withAlpha(finalInk, swapT), priLabel);
        dl->PopClipRect();
        ctl::detail::focusRing(dl, p0, p1, rMd, h.focused);
        priClicked = h.clicked;
    }

    switch (ctaMode) {
    case CtaMode::CancelRunning:
        if (priClicked) app.cancelJob();
        break;
    case CtaMode::DownloadMissingModel:
        if (priClicked) {
            app.downloadModel(snap.job.missing_model);
            ui.activeTab = 1;
        }
        break;
    case CtaMode::DisabledPrereq:
        break;
    case CtaMode::CompareChanged:
        if (priClicked) {
            state.doneParamSig.clear();
            state.prevDoneOutputs.clear();
            app.startJob(skipNeedsForce, skipPolicyOverride);
        }
        if (hasOut && ctl::secondaryButton(dl, ImGui::GetID("##cta_open_img"), tr(Key::CommonOpenImage), sansFont,
                                           secR.p0(), secR.p1(), nullptr, true)) {
            openFileInSystem(outPath);
        }
        break;
    case CtaMode::CompareReady:
        if (priClicked) openFileInSystem(outPath);
        if (ctl::secondaryButton(dl, ImGui::GetID("##cta_copy_img"), tr(Key::CommonCopyImage), sansFont,
                                 copyR.p0(), copyR.p1(), "copy", hasOut)) {
            upix::app::copyImageFileToClipboard(outPath, app);
        }
        if (ctl::secondaryButton(dl, ImGui::GetID("##cta_reveal_file"), tr(Key::CommonRevealFile), sansFont,
                                 secR.p0(), secR.p1(), nullptr, hasOut)) {
            revealFileParentInSystem(outPath);
        }
        if (ctl::iconAction(dl, ImGui::GetID("##cta_rerun_icon"), icoR.p0(), icoR.w,
                            "refresh", rerunLabel, sansFont, dp(17.0f), rMd, !sizeResInvalid, true)) {
            state.doneParamSig.clear();
            state.prevDoneOutputs.clear();
            app.startJob(skipNeedsForce, skipPolicyOverride);
        }
        break;
    case CtaMode::RetryFailed:
        if (priClicked) {
            state.doneParamSig.clear();
            state.prevDoneOutputs.clear();
            app.retryFailedItems();
        }
        if (hasOut && ctl::secondaryButton(dl, ImGui::GetID("##cta_retry_open_img"), tr(Key::CommonOpenImage), sansFont,
                                           secR.p0(), secR.p1(), nullptr, true)) {
            openFileInSystem(outPath);
        }
        if (ctl::iconAction(dl, ImGui::GetID("##cta_retry_rerun_icon"), icoR.p0(), icoR.w,
                            "refresh", rerunLabel, sansFont, dp(17.0f), rMd, !sizeResInvalid, true)) {
            state.doneParamSig.clear();
            state.prevDoneOutputs.clear();
            app.startJob(skipNeedsForce, skipPolicyOverride);
        }
        break;
    case CtaMode::StartOrResume: {
        if (priClicked) app.startJob(skipNeedsForce, skipPolicyOverride);
        if (hasActiveDone && ctl::secondaryButton(dl, ImGui::GetID("##cta_open_done"), tr(Key::CommonOpenImage), sansFont,
                                                  secR.p0(), secR.p1(), nullptr, true)) {
            openFileInSystem(outPath);
        }
        break;
    }
    }
}

} // namespace wb
} // namespace upix::views::detail
