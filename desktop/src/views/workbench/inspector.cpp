// views/workbench/inspector.cpp — Right-hand scrollable parameter inspector and sticky CTA dock.
#include "app/clipboard.hpp"
#include "views/workbench/inspector/internal.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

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

namespace {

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
    auto paneCol = paneFx.col({.align = flex::Align::Stretch});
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

    // 2. Build unified Inspector Scrollable Body Flexbox tree from focused sections.
    const OutputFormatSpec fmtSpec = resolveOutputFormat(snap, activeItem);

    InspectorCtx ctx;
    ctx.dl = dl;
    ctx.scrollViewport = &scrollViewport;
    ctx.modal = modal;
    ctx.isRunning = isRunning;
    ctx.dark = (geist::mode() == geist::Mode::Dark);
    ctx.sansFont = sansFont;
    ctx.mediumFont = mediumFont;
    ctx.monoFont = monoFont;
    ctx.bodyFs = bodyFs;
    ctx.smallFs = smallFs;
    ctx.labelFs = labelFs;
    ctx.monoFs = monoFs;
    ctx.rMd = rMd;
    ctx.spSm = spSm;
    ctx.spMd = spMd;
    ctx.metaChipH = metaChipH;
    ctx.segPad = dp(ctl::geom::SEG_PAD);
    ctx.segHCompact = dp(ctl::geom::SEG_H_COMPACT);
    ctx.ui = &ui;
    ctx.app = &app;
    ctx.snap = &snap;
    ctx.activeItem = activeItem;
    ctx.window = window;
    ctx.dlgOutDir = dlgOutDir;
    ctx.state = &state;
    ctx.pickerState = &pickerState;

    static flex::Context bodyCtx;
    flex::Layout fx(bodyCtx);
    ctx.fx = &fx;
    auto body = fx.col({
        .padding = flex::Edges::xy(dp(20.0f), dp(24.0f)),
        .gap = dp(26.0f),
    });

    const PresetsSectionSlots presetsSlots = buildInspectorPresets(body, ctx);
    const ModelSectionSlots modelSlots = buildInspectorModel(body, ctx, mod);
    const OutputSectionSlots outputSlots = buildInspectorOutput(
        body, ctx, fmtSpec, sizeModeScale, sizeModeCustom, hasActiveDims,
        sizeResLabel, sizeResInvalid, scrollViewport.w);
    const ExportSectionSlots exportSlots = buildInspectorExport(
        body, ctx, mod, sizeModeScale, sizeModeCustom, previewInW, previewInH, previewResolved);

    const float contentH = fx.solveWidth(scrollViewport.p0(), scrollViewport.w, false).h;
    const float maxInspScroll = std::max(0.0f, contentH - scrollViewport.h);
    ctx.maxInspScroll = maxInspScroll;
    if (!modal && ctl::mouseIn(scrollViewport.p0(), scrollViewport.p1()) &&
        std::fabs(io.MouseWheel) > 0.001f && maxInspScroll > 0.0f) {
        state.scrollTarget -= io.MouseWheel * dp(36.0f);
    }
    state.scrollTarget = std::clamp(state.scrollTarget, 0.0f, maxInspScroll);
    state.scroll = std::clamp(motion::smoothScroll(ImGui::GetID("wb.insp_scroll"), state.scrollTarget),
                              0.0f, maxInspScroll);

    fx.solveWidth(ImVec2(scrollViewport.x, scrollViewport.y - snapPx(state.scroll)), scrollViewport.w, true);

    const bool mouseOutsideScroll = !modal && !ctl::mouseIn(scrollViewport.p0(), scrollViewport.p1());
    ctx.mouseOutsideScroll = mouseOutsideScroll;
    if (mouseOutsideScroll) {
        io.MousePos = ImVec2(-1.0e6f, -1.0e6f);
    }

    dl->PushClipRect(scrollViewport.p0(), scrollViewport.p1(), true);

    drawInspectorPresets(ctx, presetsSlots);
    drawInspectorModel(ctx, mod, modelSlots);
    drawInspectorOutput(ctx, mod, outputSlots);
    drawInspectorExport(ctx, exportSlots);

    ctl::scrollThumb(dl, ImGui::GetID("wb.insp_thumb"), scrollViewport.p0(), scrollViewport.p1(),
                     state.scroll, state.scrollTarget, contentH);
    dl->PopClipRect();

    if (mouseOutsideScroll && !modal) {
        io.MousePos = savedMousePos;
    }

    // 3. Render Sticky CTA Dock using rects already solved by paneFx.
    ctl::hairlineRule(dl, inspRect.x, inspRect.right(), inspSeamY, t.outline);

    const flex::Rect priR = paneFx.rect(ctaPrimarySlot);
    const flex::Rect copyR = paneFx.rect(ctaCopySlot);
    const flex::Rect secR = paneFx.rect(ctaSecondarySlot);
    const flex::Rect icoR = paneFx.rect(ctaIconSlot);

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
