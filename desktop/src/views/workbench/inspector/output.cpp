// views/workbench/inspector/output.cpp — Inspector Section 2 (format, sizing, bit depth & encoder knobs).
#include "views/workbench/inspector/internal.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string_view>

namespace upix::views::detail {
inline namespace wb {

OutputSectionSlots buildInspectorOutput(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                        const OutputFormatSpec& fmtSpec,
                                        bool sizeModeScale, bool sizeModeCustom, bool hasActiveDims,
                                        const char* sizeResLabel, bool sizeResInvalid,
                                        float scrollViewportW) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& snap = *ctx.snap;
    const auto* activeItem = ctx.activeItem;

    static StaticTextCache hdr2Cache, qlCache, clCache, slCache;
    static StaticTextCache bitDepthLblCache, pngLblCache, webpLosslessCache, webpEffortCache;
    static StaticTextCache sizeLblCache, wLblCache, hLblCache, lockLblCache, doubleLblCache, ttaLblCache;

    OutputSectionSlots s;
    s.sizeModeScale = sizeModeScale;
    s.sizeModeCustom = sizeModeCustom;
    s.hasActiveDims = hasActiveDims;
    s.sizeResLabel = sizeResLabel;
    s.sizeResInvalid = sizeResInvalid;

    const ImVec2 hdr2Sz = hdr2Cache.get(ctx.mediumFont, ctx.smallFs, tr(Key::InspectorSecOutput));
    const float hdr2H = std::max(ctx.smallFs, hdr2Sz.y);

    const ImVec2 sizeLblSz = sizeLblCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::InspectorOutputSize));
    const ImVec2 sizeResSz = sizeResLabel ? calcText(ctx.monoFont, ctx.monoFs, sizeResLabel) : ImVec2{};
    const ImVec2 wLblSz = sizeModeCustom ? wLblCache.get(ctx.sansFont, ctx.smallFs, tr(Key::InspectorWidth)) : ImVec2{};
    const ImVec2 hLblSz = sizeModeCustom ? hLblCache.get(ctx.sansFont, ctx.smallFs, tr(Key::InspectorHeight)) : ImVec2{};
    const ImVec2 lockLblSz = sizeModeCustom ? lockLblCache.get(ctx.sansFont, ctx.smallFs, tr(Key::InspectorLockAspect)) : ImVec2{};
    const ImVec2 doubleLblSz = doubleLblCache.get(ctx.sansFont, ctx.smallFs, tr(Key::InspectorDoubleUpscale));
    const ImVec2 ttaLblSz = ttaLblCache.get(ctx.sansFont, ctx.smallFs, tr(Key::SettingsTtaMode));

    const ImVec2 bitDepthLblSz = fmtSpec.showBitDepth ? bitDepthLblCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsBitDepth)) : ImVec2{};
    const ImVec2 pngLblSz = fmtSpec.showPngLevel ? pngLblCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsPngCompression)) : ImVec2{};
    const ImVec2 webpLosslessSz = fmtSpec.showWebpLossless ? webpLosslessCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsWebpLossless)) : ImVec2{};
    const ImVec2 webpEffortSz = fmtSpec.showWebpMethod ? webpEffortCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsWebpEffort)) : ImVec2{};
    const ImVec2 qlSz = fmtSpec.showQuality ? qlCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::InspectorQuality)) : ImVec2{};
    const ImVec2 clSz = (fmtSpec.showJpegChroma || fmtSpec.showAvifChroma)
        ? clCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsChroma))
        : ImVec2{};
    const ImVec2 slSz = fmtSpec.showSpeed ? slCache.get(ctx.sansFont, ctx.bodyFs, tr(Key::SettingsEncodeSpeed)) : ImVec2{};

    auto calcSegW = [&](ImFont* font, float fontPx, const char* const* labels, int count, float minCellW) {
        float maxW = 0.0f;
        for (int i = 0; i < count; ++i) {
            maxW = std::max(maxW, calcText(font, fontPx, labels[i]).x);
        }
        const float cellW = std::max(minCellW, std::ceil(maxW + dp(28.0f)));
        return cellW * static_cast<float>(count) + ctx.segPad * 2.0f;
    };
    static constexpr const char* kAvifChromaLabels[2] = {"4:2:0", "4:4:4"};
    const char* kSpeedLabels[3] = {
        tr(Key::SettingsSpeedFine),
        tr(Key::SettingsSpeedBalanced),
        tr(Key::SettingsSpeedFast),
    };
    const float avifChromaSegW = calcSegW(ctx.monoFont, ctx.smallFs, kAvifChromaLabels, 2, dp(64.0f));
    const float speedSegW = calcSegW(ctx.sansFont, ctx.smallFs, kSpeedLabels, 3, dp(58.0f));

    auto sec2 = body.col({.gap = dp(14.0f)});
    s.hdrSlot = sec2.slot(flex::Auto(), flex::Fixed(hdr2H));
    s.fmtSegSlot = sec2.slot(flex::Auto(), flex::Fixed(dp(34.0f)));

    const bool activeIsAnimated = activeItem && activeItem->is_animated;
    const bool effIsAnimatedFmt = (fmtSpec.effectiveFmt == "gif" || fmtSpec.effectiveFmt == "webp");
    const bool showAnimHint = activeIsAnimated && effIsAnimatedFmt;
    const bool showAnimFlattenWarn = activeIsAnimated && !effIsAnimatedFmt && !fmtSpec.effectiveFmt.empty();
    const char* srcFmtLbl = activeIsAnimated ? inferInputFormatLabel(activeItem) : "";
    s.switchTargetFmt = (std::string_view(srcFmtLbl) == "WebP") ? "webp" : "gif";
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
    if (showAnimHint) {
        formatKeyInto(s.animHintBuf, Key::AnimAllFramesHintFmt, animFramesDisplay, effFmtUpper);
    } else if (showAnimFlattenWarn) {
        formatKeyInto(s.animWarnBuf, Key::AnimFlattenWarnFmt, effFmtUpper);
        formatKeyInto(s.animSwitchBtnBuf, Key::AnimSwitchFormatBtnFmt, switchTargetLbl);
    }
    const float animInnerW = std::max(dp(120.0f), scrollViewportW - dp(40.0f));
    const ImVec2 animHintSz = showAnimHint
        ? ctx.sansFont->CalcTextSizeA(snapFontPx(ctx.labelFs), FLT_MAX, animInnerW, s.animHintBuf)
        : ImVec2{};
    const ImVec2 animWarnSz = showAnimFlattenWarn
        ? ctx.sansFont->CalcTextSizeA(snapFontPx(ctx.labelFs), FLT_MAX,
                                      std::max(dp(80.0f), animInnerW - dp(20.0f)), s.animWarnBuf)
        : ImVec2{};
    const float animSwitchBtnH = dp(26.0f);
    s.animHintSlot = sec2.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(std::max(ctx.labelFs, std::ceil(animHintSz.y) + dp(2.0f))),
        .visible = showAnimHint,
    });
    auto animWarnCard = sec2.col({
        .padding = flex::Edges::xy(dp(10.0f), dp(8.0f)),
        .gap = dp(8.0f),
        .visible = showAnimFlattenWarn,
    });
    s.animWarnCard = animWarnCard.handle();
    s.animWarnTxtSlot = animWarnCard.slot(
        flex::Auto(), flex::Fixed(std::max(ctx.labelFs, std::ceil(animWarnSz.y) + dp(2.0f))));
    s.animWarnBtnSlot = animWarnCard.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(animSwitchBtnH),
        .visible = showAnimFlattenWarn && !snap.overwrite_original,
    });

    auto sizeGroup = sec2.col({.gap = dp(8.0f)});
    auto sizeHeadRow = sizeGroup.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.sizeLblSlot = sizeHeadRow.slot(flex::Grow(1.0f), flex::Fixed(sizeLblSz.y));
    s.sizeResSlot = sizeHeadRow.slot({
        .width = flex::Fixed(sizeResSz.x),
        .height = flex::Fixed(std::max(sizeResSz.y, ctx.monoFs)),
        .visible = (sizeResLabel != nullptr),
    });
    s.sizeModeSegSlot = sizeGroup.slot(flex::Auto(), flex::Fixed(ctx.segHCompact));
    s.sizeScaleSegSlot = sizeGroup.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(ctx.segHCompact),
        .visible = sizeModeScale,
    });
    auto sizeCustomCol = sizeGroup.col({.gap = dp(8.0f), .visible = sizeModeCustom});
    s.sizeCustomCol = sizeCustomCol.handle();
    auto sizeDimsRow = sizeCustomCol.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.wLblSlot = sizeDimsRow.slot(flex::Fixed(wLblSz.x), flex::Fixed(wLblSz.y));
    s.wInSlot = sizeDimsRow.slot(flex::Grow(1.0f).min(dp(56.0f)), flex::Fixed(dp(26.0f)));
    s.hLblSlot = sizeDimsRow.slot(flex::Fixed(hLblSz.x), flex::Fixed(hLblSz.y));
    s.hInSlot = sizeDimsRow.slot(flex::Grow(1.0f).min(dp(56.0f)), flex::Fixed(dp(26.0f)));
    auto lockRow = sizeCustomCol.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.lockLblSlot = lockRow.slot(flex::Grow(1.0f), flex::Fixed(lockLblSz.y));
    s.lockSwSlot = lockRow.slot(flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    auto doubleRow = sizeGroup.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.doubleLblSlot = doubleRow.slot(flex::Grow(1.0f), flex::Fixed(doubleLblSz.y));
    s.doubleSwSlot = doubleRow.slot(flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    auto ttaRow = sizeGroup.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.ttaLblSlot = ttaRow.slot(flex::Grow(1.0f), flex::Fixed(ttaLblSz.y));
    s.ttaSwSlot = ttaRow.slot(flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));

    auto bitDepthGroup = sec2.col({.gap = dp(8.0f), .visible = fmtSpec.showBitDepth});
    s.bitDepthGroup = bitDepthGroup.handle();
    s.bitDepthLblSlot = bitDepthGroup.slot(flex::Auto(), flex::Fixed(bitDepthLblSz.y));
    s.bitDepthSegSlot = bitDepthGroup.slot(flex::Auto(), flex::Fixed(ctx.segHCompact));

    auto pngRow = sec2.row({.gap = ctx.spSm, .align = flex::Align::Center, .visible = fmtSpec.showPngLevel});
    s.pngRow = pngRow.handle();
    s.pngLblSlot = pngRow.slot(flex::Grow(1.0f), flex::Fixed(pngLblSz.y));
    s.pngSelSlot = pngRow.slot(flex::Fixed(dp(116.0f)), flex::Fixed(dp(34.0f)));

    auto webpLosslessRow = sec2.row({
        .gap = ctx.spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showWebpLossless,
    });
    s.webpLosslessRow = webpLosslessRow.handle();
    s.webpLosslessLblSlot = webpLosslessRow.slot(flex::Grow(1.0f), flex::Fixed(webpLosslessSz.y));
    s.webpLosslessSwSlot = webpLosslessRow.slot(
        flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));

    auto qGroup = sec2.col({.gap = dp(8.0f), .visible = fmtSpec.showQuality});
    s.qGroup = qGroup.handle();
    auto qRow = qGroup.row({.gap = ctx.spSm, .align = flex::Align::Center});
    s.qLblSlot = qRow.slot(flex::Grow(1.0f), flex::Fixed(qlSz.y));
    s.qInSlot = qRow.slot(flex::Fixed(dp(56.0f)), flex::Fixed(dp(26.0f)));
    s.qSliderSlot = qGroup.slot(flex::Auto(), flex::Fixed(dp(ctl::geom::SLIDER_H)));

    auto webpEffortGroup = sec2.col({.gap = dp(8.0f), .visible = fmtSpec.showWebpMethod});
    s.webpEffortGroup = webpEffortGroup.handle();
    s.webpEffortLblSlot = webpEffortGroup.slot(flex::Auto(), flex::Fixed(webpEffortSz.y));
    s.webpEffortSegSlot = webpEffortGroup.slot(flex::Auto(), flex::Fixed(ctx.segHCompact));

    auto jpegChromaGroup = sec2.col({.gap = dp(8.0f), .visible = fmtSpec.showJpegChroma});
    s.jpegChromaGroup = jpegChromaGroup.handle();
    s.jpegChromaLblSlot = jpegChromaGroup.slot(flex::Auto(), flex::Fixed(clSz.y));
    s.jpegChromaSegSlot = jpegChromaGroup.slot(flex::Auto(), flex::Fixed(ctx.segHCompact));

    auto avifChromaRow = sec2.row({
        .gap = ctx.spSm,
        .align = flex::Align::Center,
        .visible = fmtSpec.showAvifChroma,
    });
    s.avifChromaRow = avifChromaRow.handle();
    s.avifChromaLblSlot = avifChromaRow.slot(flex::Grow(1.0f), flex::Fixed(clSz.y));
    s.avifChromaSegSlot = avifChromaRow.slot(
        flex::Shrink(avifChromaSegW, 1.0f).min(dp(116.0f)), flex::Fixed(ctx.segHCompact));

    auto speedRow = sec2.row({.gap = ctx.spSm, .align = flex::Align::Center, .visible = fmtSpec.showSpeed});
    s.speedRow = speedRow.handle();
    s.speedLblSlot = speedRow.slot(flex::Grow(1.0f), flex::Fixed(slSz.y));
    s.speedSegSlot = speedRow.slot(
        flex::Shrink(speedSegW, 1.0f).min(dp(144.0f)), flex::Fixed(ctx.segHCompact));

    return s;
}

void drawInspectorOutput(const InspectorCtx& ctx, const ActiveModelInfo& mod,
                         const OutputSectionSlots& s) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& t = geist::tokens();
    const auto& fx = *ctx.fx;
    const auto& snap = *ctx.snap;
    const auto* activeItem = ctx.activeItem;
    auto& app = *ctx.app;
    ImDrawList* dl = ctx.dl;

    const flex::Rect hdr2R = fx.rect(s.hdrSlot);
    const flex::Rect fmtSegR = fx.rect(s.fmtSegSlot);
    const flex::Rect animHintR = fx.rect(s.animHintSlot);
    const flex::Rect animWarnCardR = fx.rect(s.animWarnCard);
    const flex::Rect animWarnTxtR = fx.rect(s.animWarnTxtSlot);
    const flex::Rect animWarnBtnR = fx.rect(s.animWarnBtnSlot);
    const flex::Rect sizeLblR = fx.rect(s.sizeLblSlot);
    const flex::Rect sizeResR = fx.rect(s.sizeResSlot);
    const flex::Rect sizeModeSegR = fx.rect(s.sizeModeSegSlot);
    const flex::Rect sizeScaleSegR = fx.rect(s.sizeScaleSegSlot);
    const flex::Rect wLblR = fx.rect(s.wLblSlot);
    const flex::Rect wInR = fx.rect(s.wInSlot);
    const flex::Rect hLblR = fx.rect(s.hLblSlot);
    const flex::Rect hInR = fx.rect(s.hInSlot);
    const flex::Rect lockLblR = fx.rect(s.lockLblSlot);
    const flex::Rect lockSwR = fx.rect(s.lockSwSlot);
    const flex::Rect doubleLblR = fx.rect(s.doubleLblSlot);
    const flex::Rect doubleSwR = fx.rect(s.doubleSwSlot);
    const flex::Rect ttaLblR = fx.rect(s.ttaLblSlot);
    const flex::Rect ttaSwR = fx.rect(s.ttaSwSlot);
    const flex::Rect bitDepthLblR = fx.rect(s.bitDepthLblSlot);
    const flex::Rect bitDepthSegR = fx.rect(s.bitDepthSegSlot);
    const flex::Rect pngLblR = fx.rect(s.pngLblSlot);
    const flex::Rect pngSelR = fx.rect(s.pngSelSlot);
    const flex::Rect webpLosslessLblR = fx.rect(s.webpLosslessLblSlot);
    const flex::Rect webpLosslessSwR = fx.rect(s.webpLosslessSwSlot);
    const flex::Rect qLblR = fx.rect(s.qLblSlot);
    const flex::Rect qInR = fx.rect(s.qInSlot);
    const flex::Rect qSliderR = fx.rect(s.qSliderSlot);
    const flex::Rect webpEffortLblR = fx.rect(s.webpEffortLblSlot);
    const flex::Rect webpEffortSegR = fx.rect(s.webpEffortSegSlot);
    const flex::Rect jpegChromaLblR = fx.rect(s.jpegChromaLblSlot);
    const flex::Rect jpegChromaSegR = fx.rect(s.jpegChromaSegSlot);
    const flex::Rect avifChromaLblR = fx.rect(s.avifChromaLblSlot);
    const flex::Rect avifChromaSegR = fx.rect(s.avifChromaSegSlot);
    const flex::Rect speedLblR = fx.rect(s.speedLblSlot);
    const flex::Rect speedSegR = fx.rect(s.speedSegSlot);

    ctl::eyebrowHeader(dl, ctx.mediumFont, hdr2R.p0(), tr(Key::InspectorSecOutput));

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
                                             fmtIdx, ctx.sansFont, !snap.overwrite_original, ctx.labelFs);
    if (snap.overwrite_original) {
        ctl::tooltip(dl, ImGui::GetID("fmt_locked_tip"), fmtSegR.p0(), fmtSegR.p1(),
                     tr(Key::InspectorFmtLockedTip), ctx.sansFont, ctl::mouseIn(fmtSegR.p0(), fmtSegR.p1()), false);
    }
    if (fmtChanged && !snap.overwrite_original) {
        app.setFormat(fmtVals[fmtIdx]);
    }

    if (fx.isVisible(s.animHintSlot)) {
        dl->AddText(ctx.sansFont, snapFontPx(ctx.labelFs), snapPt(animHintR.p0()),
                    t.mute, s.animHintBuf, nullptr, animHintR.w);
    }
    if (fx.isVisible(s.animWarnCard)) {
        const ImVec2 w0 = snapPt(animWarnCardR.p0());
        const ImVec2 w1 = snapPt(animWarnCardR.p1());
        dl->AddRectFilled(w0, w1, withAlpha(t.warning, ctx.dark ? 0.12f : 0.09f), ctx.rMd);
        dl->AddRect(w0, w1, withAlpha(t.warning, 0.55f), ctx.rMd, 0, hairlinePx());
        dl->AddText(ctx.sansFont, snapFontPx(ctx.labelFs), snapPt(animWarnTxtR.p0()),
                    t.ink, s.animWarnBuf, nullptr, animWarnTxtR.w);
        if (fx.isVisible(s.animWarnBtnSlot)) {
            if (ctl::secondaryButton(dl, ImGui::GetID("##anim_switch_fmt"), s.animSwitchBtnBuf, ctx.mediumFont,
                                     animWarnBtnR.p0(), animWarnBtnR.p1(), nullptr, !ctx.isRunning, false, ctx.labelFs)) {
                app.setFormat(s.switchTargetFmt);
            }
            ctx.ensureVisibleOnFocus(animWarnBtnR);
        }
    }

    drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, sizeLblR.x, sizeLblR.y, sizeLblR.bottom(),
                      t.body, tr(Key::InspectorOutputSize));
    if (s.sizeResLabel && fx.isVisible(s.sizeResSlot)) {
        drawTextCenteredY(dl, ctx.monoFont, ctx.monoFs, sizeResR.x, sizeResR.y, sizeResR.bottom(),
                          s.sizeResInvalid ? t.error : t.mute, s.sizeResLabel);
    }
    {
        const char* sizeModeLabels[3] = {
            tr(Key::InspectorSizeNative),
            tr(Key::InspectorSizeScale),
            tr(Key::InspectorSizeCustom),
        };
        const char* sizeModeVals[3] = {"native", "scale", "custom"};
        int sizeModeIdx = s.sizeModeScale ? 1 : (s.sizeModeCustom ? 2 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##size_mode"), sizeModeSegR.p0(), sizeModeSegR.size(),
                           sizeModeLabels, 3, sizeModeIdx, ctx.sansFont, ctx.smallFs, ctx.isRunning, true)) {
            app.setOutputSizeMode(sizeModeVals[sizeModeIdx]);
            if (sizeModeIdx == 2 && s.hasActiveDims && snap.output_width == 0 && snap.output_height == 0) {
                const int effScale = snap.double_upscale ? (mod.scale * mod.scale) : mod.scale;
                app.setOutputWidth(std::clamp(activeItem->width * effScale, 1, upix::kOutputDimMax));
                app.setOutputHeight(std::clamp(activeItem->height * effScale, 1, upix::kOutputDimMax));
            }
        }
    }
    if (fx.isVisible(s.sizeScaleSegSlot)) {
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
                           kScaleLabels, 5, scaleIdx, ctx.monoFont, ctx.smallFs, ctx.isRunning, true)) {
            app.setOutputScale(kScaleVals[scaleIdx]);
        }
    }
    if (fx.isVisible(s.sizeCustomCol)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.smallFs, wLblR.x, wLblR.y, wLblR.bottom(),
                          t.mute, tr(Key::InspectorWidth));
        int wVal = snap.output_width;
        if (ctl::dimensionInput(dl, ImGui::GetID("##out_w_input"), wInR.p0(), wInR.w,
                                wVal, 0, upix::kOutputDimMax, ctx.monoFont, !ctx.isRunning)) {
            app.setOutputWidth(wVal);
            if (snap.lock_aspect && s.hasActiveDims && wVal > 0) {
                const int linkedH = std::clamp(
                    static_cast<int>(std::llround(
                        static_cast<double>(activeItem->height) * wVal /
                        static_cast<double>(activeItem->width))),
                    1, upix::kOutputDimMax);
                app.setOutputHeight(linkedH);
            }
        }
        ctx.ensureVisibleOnFocus(wInR);

        drawTextCenteredY(dl, ctx.sansFont, ctx.smallFs, hLblR.x, hLblR.y, hLblR.bottom(),
                          t.mute, tr(Key::InspectorHeight));
        int hVal = snap.output_height;
        if (ctl::dimensionInput(dl, ImGui::GetID("##out_h_input"), hInR.p0(), hInR.w,
                                hVal, 0, upix::kOutputDimMax, ctx.monoFont, !ctx.isRunning)) {
            app.setOutputHeight(hVal);
            if (snap.lock_aspect && s.hasActiveDims && hVal > 0) {
                const int linkedW = std::clamp(
                    static_cast<int>(std::llround(
                        static_cast<double>(activeItem->width) * hVal /
                        static_cast<double>(activeItem->height))),
                    1, upix::kOutputDimMax);
                app.setOutputWidth(linkedW);
            }
        }
        ctx.ensureVisibleOnFocus(hInR);

        drawTextCenteredY(dl, ctx.sansFont, ctx.smallFs, lockLblR.x, lockLblR.y, lockLblR.bottom(),
                          t.body, tr(Key::InspectorLockAspect));
        bool nextLock = snap.lock_aspect;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_lock_aspect"), lockSwR.p0(), nextLock, !ctx.isRunning)) {
            app.setLockAspect(nextLock);
        }
        ctx.ensureVisibleOnFocus(lockSwR);
    }
    {
        drawTextCenteredY(dl, ctx.sansFont, ctx.smallFs, doubleLblR.x, doubleLblR.y, doubleLblR.bottom(),
                          t.body, tr(Key::InspectorDoubleUpscale));
        bool nextDouble = snap.double_upscale;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_double_upscale"), doubleSwR.p0(), nextDouble, !ctx.isRunning)) {
            app.setDoubleUpscale(nextDouble);
        }
        ctx.ensureVisibleOnFocus(doubleSwR);
    }
    {
        drawTextCenteredY(dl, ctx.sansFont, ctx.smallFs, ttaLblR.x, ttaLblR.y, ttaLblR.bottom(),
                          t.body, tr(Key::SettingsTtaMode));
        bool nextTta = snap.tta_mode;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_tta_mode"), ttaSwR.p0(), nextTta, !ctx.isRunning)) {
            app.setTtaMode(nextTta);
        }
        ctx.ensureVisibleOnFocus(ttaSwR);
    }

    if (fx.isVisible(s.bitDepthGroup)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, bitDepthLblR.x, bitDepthLblR.y, bitDepthLblR.bottom(),
                          t.body, tr(Key::SettingsBitDepth));
        const char* bdLabels[3] = {tr(Key::CommonAuto), tr(Key::BitDepth8), tr(Key::BitDepth16)};
        static constexpr upix::BitDepth bdVals[3] = {
            upix::BitDepth::Auto,
            upix::BitDepth::Bit8,
            upix::BitDepth::Bit16,
        };
        int bdIdx = (snap.bit_depth == upix::BitDepth::Bit8) ? 1
                  : (snap.bit_depth == upix::BitDepth::Bit16 ? 2 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##bit_depth"), bitDepthSegR.p0(), bitDepthSegR.size(),
                           bdLabels, 3, bdIdx, ctx.sansFont, ctx.smallFs, ctx.isRunning, true)) {
            app.setBitDepth(bdVals[bdIdx]);
        }
        ctx.ensureVisibleOnFocus(bitDepthSegR);
    }

    if (fx.isVisible(s.pngRow)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, pngLblR.x, pngLblR.y, pngLblR.bottom(),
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
                             pngLabels, 11, pngIdx, ctx.sansFont, true, ctx.smallFs)) {
            app.setPngLevel(pngVals[pngIdx]);
        }
        ctx.ensureVisibleOnFocus(pngSelR);
    }

    if (fx.isVisible(s.webpLosslessRow)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs,
                          webpLosslessLblR.x, webpLosslessLblR.y, webpLosslessLblR.bottom(),
                          t.body, tr(Key::SettingsWebpLossless));
        bool nextLossless = snap.webp_lossless;
        if (ctl::toggleSwitch(dl, ImGui::GetID("##sw_webp_lossless"), webpLosslessSwR.p0(), nextLossless, true)) {
            app.setWebpLossless(nextLossless);
        }
        ctx.ensureVisibleOnFocus(webpLosslessSwR);
    }

    if (fx.isVisible(s.qGroup)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, qLblR.x, qLblR.y, qLblR.bottom(), t.body,
                          tr(Key::InspectorQuality));
        int q = snap.quality;
        if (ctl::qualityInput(dl, ImGui::GetID("##q_input"), qInR.p0(), q, 1, 100, ctx.monoFont)) {
            app.setQuality(q);
        }
        ctx.ensureVisibleOnFocus(qInR);
        if (ctl::qualitySlider(dl, ImGui::GetID("##q_slider"), qSliderR.p0(), qSliderR.w, q, 1, 100)) {
            app.setQuality(q);
        }
        ctx.ensureVisibleOnFocus(qSliderR);
    }

    if (fx.isVisible(s.webpEffortGroup)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs,
                          webpEffortLblR.x, webpEffortLblR.y, webpEffortLblR.bottom(),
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
                           effortLabels, 4, effortIdx, ctx.sansFont, ctx.smallFs, false, true)) {
            app.setWebpMethod(effortVals[effortIdx]);
        }
        ctx.ensureVisibleOnFocus(webpEffortSegR);
    }

    if (fx.isVisible(s.jpegChromaGroup)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs,
                          jpegChromaLblR.x, jpegChromaLblR.y, jpegChromaLblR.bottom(),
                          t.body, tr(Key::SettingsChroma));
        static constexpr const char* jpegChromaLabels[3] = {"4:2:0", "4:2:2", "4:4:4"};
        static constexpr int jpegChromaVals[3] = {420, 422, 444};
        int chromaIdx = (snap.jpeg_subsampling == 444) ? 2 : (snap.jpeg_subsampling == 422 ? 1 : 0);
        if (ctl::segmented(dl, ImGui::GetID("##jpeg_chroma"), jpegChromaSegR.p0(), jpegChromaSegR.size(),
                           jpegChromaLabels, 3, chromaIdx, ctx.monoFont, ctx.smallFs, false, true)) {
            app.setJpegSubsampling(jpegChromaVals[chromaIdx]);
        }
        ctx.ensureVisibleOnFocus(jpegChromaSegR);
    }

    if (fx.isVisible(s.avifChromaRow)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs,
                          avifChromaLblR.x, avifChromaLblR.y, avifChromaLblR.bottom(),
                          t.body, tr(Key::SettingsChroma));
        static constexpr const char* avifChromaLabels[2] = {"4:2:0", "4:4:4"};
        static constexpr int avifChromaVals[2] = {420, 444};
        int chromaIdx = (snap.avif_subsampling == 444) ? 1 : 0;
        if (ctl::segmented(dl, ImGui::GetID("##avif_chroma"), avifChromaSegR.p0(), avifChromaSegR.size(),
                           avifChromaLabels, 2, chromaIdx, ctx.monoFont, ctx.smallFs, false, true)) {
            app.setAvifSubsampling(avifChromaVals[chromaIdx]);
        }
        ctx.ensureVisibleOnFocus(avifChromaSegR);
    }

    if (fx.isVisible(s.speedRow)) {
        drawTextCenteredY(dl, ctx.sansFont, ctx.bodyFs, speedLblR.x, speedLblR.y, speedLblR.bottom(),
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
                           spdLabels, 3, spdIdx, ctx.sansFont, ctx.smallFs, false, true)) {
            app.setAvifSpeed(spdVals[spdIdx]);
        }
    }
}

} // namespace wb
} // namespace upix::views::detail
