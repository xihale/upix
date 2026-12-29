// views/workbench/inspector/model.cpp — Inspector Section 1 (active model picker trigger & download progress).
#include "views/workbench/inspector/internal.hpp"

#include <algorithm>
#include <array>

namespace upix::views::detail {
inline namespace wb {

ModelSectionSlots buildInspectorModel(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                      const ActiveModelInfo& mod) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& snap = *ctx.snap;
    static StaticTextCache hdr1Cache;
    ModelSectionSlots s;

    if (mod.downloading) {
        s.headRight = snap.download_cancelling ? tr(Key::ModelsCancelling)
                                               : formatInto(s.headRightBuf, "{}%", snap.download_pct);
    } else if (!snap.model.empty() && !mod.installed && !mod.size.empty()) {
        s.headRight = mod.size.c_str();
    }

    formatInto(s.scaleBuf, "{}×", mod.scale);
    s.sceneTags = ctl::parseSceneTags(mod.scene, s.sceneBuf, sizeof(s.sceneBuf));
    s.chipPadX = dp(6.0f);
    const float scaleChipW = ctl::metaChipWidth(ctx.monoFont, s.scaleBuf, false, s.chipPadX);
    std::array<float, ctl::SceneTagList::kMaxTags> sceneChipWs{};
    for (int ti = 0; ti < s.sceneTags.count; ++ti) {
        sceneChipWs[static_cast<size_t>(ti)] =
            ctl::metaChipWidth(ctx.sansFont, s.sceneTags.tags[ti], false, s.chipPadX);
    }
    const float recChipW = mod.recommended
        ? ctl::recChipWidth(ctx.sansFont, tr(Key::CommonRecommended), s.chipPadX)
        : 0.0f;

    s.nameSz = calcText(ctx.mediumFont, ctx.bodyFs, mod.displayShort);
    const ImVec2 hdr1Sz = hdr1Cache.get(ctx.mediumFont, ctx.smallFs, tr(Key::InspectorSecModel));
    const float hdr1RightH = s.headRight ? calcText(ctx.mediumFont, ctx.smallFs, s.headRight).y : 0.0f;
    const float hdr1H = std::max({ctx.smallFs, hdr1Sz.y, hdr1RightH});

    auto sec1 = body.col({.gap = dp(12.0f)});
    s.dlCancelBox = dp(22.0f);
    auto hdr1Row = sec1.row({
        .gap = dp(6.0f),
        .align = flex::Align::Center,
    });
    s.hdrSlot = hdr1Row.slot(flex::Grow(1.0f), flex::Fixed(hdr1H));
    s.cancelSlot = hdr1Row.slot({
        .width = flex::Fixed(s.dlCancelBox),
        .height = flex::Fixed(s.dlCancelBox),
        .visible = mod.downloading,
    });
    auto trigCol = sec1.col({
        .padding = flex::Edges::xy(dp(12.0f), dp(12.0f)),
        .gap = dp(8.0f),
    });
    s.trigCol = trigCol.handle();
    auto trigTop = trigCol.row({
        .gap = ctx.spSm,
        .align = flex::Align::Center,
    });
    s.nameSlot = trigTop.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(s.nameSz.y));
    s.chevSlot = trigTop.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    auto trigTags = trigCol.row({
        .gap = dp(6.0f),
        .rowGap = dp(6.0f),
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
    });
    s.scaleSlot = trigTags.slot(flex::Fixed(scaleChipW), flex::Fixed(ctx.metaChipH));
    for (int ti = 0; ti < ctl::SceneTagList::kMaxTags; ++ti) {
        s.sceneSlots[static_cast<size_t>(ti)] = trigTags.slot({
            .width = flex::Fixed(sceneChipWs[static_cast<size_t>(ti)]),
            .height = flex::Fixed(ctx.metaChipH),
            .visible = ti < s.sceneTags.count,
        });
    }
    s.recSlot = trigTags.slot({
        .width = flex::Fixed(recChipW),
        .height = flex::Fixed(ctx.metaChipH),
        .visible = mod.recommended,
    });
    s.dlBarH = dp(3.0f);
    s.barSlot = sec1.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(s.dlBarH),
        .visible = mod.downloading,
    });

    return s;
}

void drawInspectorModel(const InspectorCtx& ctx, const ActiveModelInfo& mod, const ModelSectionSlots& s) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& t = geist::tokens();
    const auto& fx = *ctx.fx;
    const auto& snap = *ctx.snap;
    auto& ui = *ctx.ui;
    auto& app = *ctx.app;
    auto& pickerState = *ctx.pickerState;
    ImDrawList* dl = ctx.dl;

    const flex::Rect hdr1R = fx.rect(s.hdrSlot);
    const flex::Rect mpCancelR = fx.rect(s.cancelSlot);
    const flex::Rect mpR = fx.rect(s.trigCol);
    const flex::Rect mpNameR = fx.rect(s.nameSlot);
    const flex::Rect mpChevR = fx.rect(s.chevSlot);
    const flex::Rect mpScaleR = fx.rect(s.scaleSlot);
    const flex::Rect mpRecR = fx.rect(s.recSlot);
    const flex::Rect mpBarR = fx.rect(s.barSlot);

    ctl::eyebrowHeader(dl, ctx.mediumFont, hdr1R.p0(), hdr1R.w, tr(Key::InspectorSecModel), s.headRight, t.mute,
                       (mod.downloading && !snap.download_cancelling) ? t.ink : t.mute);
    if (fx.isVisible(s.cancelSlot)) {
        const bool cancelling = snap.download_cancelling;
        if (ctl::iconAction(dl, ImGui::GetID("##mp_cancel_dl"), mpCancelR.p0(), s.dlCancelBox, "x",
                            tr(cancelling ? Key::ModelsCancelling : Key::ModelsCancelDownload),
                            ctx.sansFont, dp(11.5f), s.dlCancelBox * 0.5f, !cancelling, false, true)) {
            app.cancelModelDownload();
        }
        ctx.ensureVisibleOnFocus(mpCancelR);
    }

    ui.modelTriggerRect = {mpR.x, mpR.y, mpR.right(), mpR.bottom()};
    ImGui::SetCursorScreenPos(mpR.p0());
    const bool trigClicked = ImGui::InvisibleButton("##model_picker_btn", mpR.size());
    const bool trigHov = ImGui::IsItemHovered();
    const bool trigHeld = ImGui::IsItemActive();
    const bool trigFocused = ImGui::IsItemFocused();
    ctx.ensureVisibleOnFocus(mpR);
    ctl::hoverCursor(trigHov);

    const float press = motion::pressScale(ImGui::GetID("##mp_press"), trigHeld, motion::PRESS_SCALE);
    ImVec2 card0, card1;
    ctl::detail::scaled(mpR.p0(), mpR.p1(), press, card0, card1);

    const float hovT = motion::hoverFactor(ImGui::GetID("##mp_hov"), trigHov || ui.showModelPicker);
    const float liftT = trigHeld ? 1.0f : hovT;
    const float detachT = std::clamp(ui.modelPickerAnimT, 0.0f, 1.0f);
    const float restAlpha = 1.0f - detachT * 0.72f;
    const ImU32 trigHovBg = ctx.dark ? (trigHeld ? t.highest : t.high) : (trigHeld ? t.high : t.container);
    const ImU32 trigFill = motion::mix(t.surface, trigHovBg, liftT);
    const ImU32 trigBorder = motion::mix(t.outline, t.outlineStrong, liftT);
    dl->AddRectFilled(card0, card1, withAlpha(trigFill, restAlpha), ctx.rMd);
    dl->AddRect(card0, card1, withAlpha(trigBorder, restAlpha), ctx.rMd, 0, hairlinePx());
    ctl::detail::focusRing(dl, mpR.p0(), mpR.p1(), ctx.rMd, trigFocused);

    const ImU32 nameCol = withAlpha((mod.installed || snap.model.empty())
        ? t.ink
        : motion::mix(t.mute, t.ink, liftT * 0.6f), restAlpha);
    drawTextFit(dl, ctx.mediumFont, ctx.bodyFs, mpNameR, nameCol, mod.displayShort, s.nameSz.x);
    constexpr float kPi = 3.14159265f;
    drawChevronRotated(dl, mpChevR.center(), dp(15.0f), detachT * kPi,
                       withAlpha(motion::mix(t.mute, t.ink, liftT), restAlpha), dp(1.6f));

    ctl::metaChip(dl, ctx.monoFont, mpScaleR.p0(), s.scaleBuf, 0, withAlpha(t.ink, restAlpha),
                  withAlpha(t.tagBg, restAlpha), ctx.metaChipH, s.chipPadX);
    for (int ti = 0; ti < s.sceneTags.count; ++ti) {
        const flex::Rect sceneR = fx.rect(s.sceneSlots[static_cast<size_t>(ti)]);
        ctl::metaChip(dl, ctx.sansFont, sceneR.p0(), s.sceneTags.tags[ti],
                      0, withAlpha(t.body, restAlpha), withAlpha(t.tagBg, restAlpha),
                      ctx.metaChipH, s.chipPadX);
    }
    if (mod.recommended) {
        ctl::recChip(dl, ctx.sansFont, mpRecR.p0(), tr(Key::CommonRecommended), ctx.metaChipH, s.chipPadX);
    }

    if (trigClicked) {
        ui.showModelPicker = !ui.showModelPicker;
        if (ui.showModelPicker) {
            ui.modelPickerOriginRect = ui.modelTriggerRect;
            ui.modelPickerHasOrigin = true;
            pickerState.reset();
        }
    }

    if (fx.isVisible(s.barSlot)) {
        ctl::progressBar(dl, ImGui::GetID("##mp_dl_bar"), mpBarR.p0(), mpBarR.w,
                         static_cast<float>(snap.download_pct) / 100.0f, s.dlBarH);
    }
}

} // namespace wb
} // namespace upix::views::detail
