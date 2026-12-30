// views/models/catalog_error_card.hpp — Shared remote catalog error card layout and renderer.
#pragma once

#include "i18n.hpp"
#include "ui/controls.hpp"
#include "ui/flex.hpp"
#include "ui/icons.hpp"
#include "views/models/grouping.hpp"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace upix::views::models_detail {

struct CatalogErrorCardSlots {
    upix::ui::flex::Container card;
    upix::ui::flex::Slot icon;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot detail;
    upix::ui::flex::Slot sourceSeg;
    upix::ui::flex::Slot retryBtn;
    upix::ui::flex::Slot importBtn;
};

struct CatalogErrorCardStyle {
    upix::ui::flex::Edges wrapPadding = {};
    float wrapWidth = 0.0f; // > 0 uses flex::Fixed(wrapWidth); <= 0 uses flex::Auto()
    float cardWidth = 0.0f;
    float cardPadX = 0.0f;
    float cardPadY = 0.0f;
    ImU32 cardBg = 0;
    float iconBoxSize = 0.0f;
    float iconGlyphSize = 0.0f;
    float retryFontSize = 0.0f;
    float retryMinWidth = 0.0f;
    float retryPadX = 0.0f;
    bool showImportButton = false;
};

struct CatalogErrorCardIds {
    ImGuiID sourceSeg = 0;
    ImGuiID retryBtn = 0;
    ImGuiID importBtn = 0;
};

struct CatalogErrorCardActions {
    int selectedSourceIdx = -1;
    bool retryClicked = false;
    bool importClicked = false;
};

namespace detail {

inline CatalogErrorCardSlots buildCatalogErrorCard(upix::ui::flex::Container& wrap, ImFont* sans, ImFont* sansMed,
                                                   float sourceSegW, const char* errorMsg,
                                                   const CatalogErrorCardStyle& style) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float snappedSmallFs = snapFontPx(smallFs);
    const float retryFs = (style.retryFontSize > 0.0f) ? style.retryFontSize : smallFs;
    const float cardW = style.cardWidth;
    const float innerW = std::max(dp(160.0f), cardW - style.cardPadX * 2.0f);

    const char* titleStr = tr(Key::ModelsCatalogErrTitle);
    const char* detailStr = (errorMsg && errorMsg[0]) ? errorMsg : "";
    const char* retryStr = tr(Key::ModelsRetry);
    const char* importStr = tr(Key::ModelsImportLocal);

    const ImVec2 titleSz = calcText(sansMed, bodyFs, titleStr);
    const ImVec2 detailSz =
        (sans && detailStr[0]) ? sans->CalcTextSizeA(snappedSmallFs, FLT_MAX, innerW, detailStr) : ImVec2(0.0f, 0.0f);
    const float btnH = std::max(dp(34.0f), std::ceil(calcText(sansMed, retryFs, retryStr).y) + dp(14.0f));
    const float retryW =
        std::max(style.retryMinWidth, std::ceil(calcText(sansMed, retryFs, retryStr).x) + style.retryPadX);
    const float importW = style.showImportButton
                              ? std::max(dp(120.0f), std::ceil(calcText(sansMed, smallFs, importStr).x) + dp(28.0f))
                              : 0.0f;
    const float segW = std::min(innerW, sourceSegW);
    const float segH = dp(ctl::geom::SEG_H_COMPACT);

    auto card = wrap.col({
        .padding = flex::Edges::xy(style.cardPadX, style.cardPadY),
        .gap = dp(geist::space::SM),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(cardW),
    });
    const auto iconSlot = card.slot(flex::Fixed(style.iconBoxSize), flex::Fixed(style.iconBoxSize),
                                    flex::AlignSelf::Center, flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::XS)));
    const auto titleSlot = card.slot(flex::Fixed(innerW), flex::Fixed(std::ceil(titleSz.y) + dp(2.0f)));
    const auto detailSlot = card.slot(
        flex::Fixed(innerW), flex::Fixed(detailStr[0] ? (std::ceil(detailSz.y) + dp(2.0f)) : 0.0f),
        flex::AlignSelf::Center, flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::SM)), detailStr[0] != '\0');
    const auto sourceSegSlot = card.slot(flex::Fixed(segW), flex::Fixed(segH), flex::AlignSelf::Center,
                                         flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::SM)));
    auto btnRow = card.row({
        .gap = dp(geist::space::SM),
        .rowGap = dp(geist::space::SM),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
        .width = flex::Fixed(innerW),
    });
    const auto retrySlot = btnRow.slot(flex::Fixed(retryW), flex::Fixed(btnH));
    const auto importSlot =
        btnRow.slot(flex::Fixed(importW), flex::Fixed(btnH), flex::AlignSelf::Auto, {}, style.showImportButton);

    return {card, iconSlot, titleSlot, detailSlot, sourceSegSlot, retrySlot, importSlot};
}

} // namespace detail

inline CatalogErrorCardSlots addCatalogErrorCard(upix::ui::flex::Container& parent, ImFont* sans, ImFont* sansMed,
                                                 float sourceSegW, const char* errorMsg,
                                                 const CatalogErrorCardStyle& style, bool visible = true) {
    using namespace upix::ui;
    auto wrap = parent.col({
        .padding = style.wrapPadding,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = (style.wrapWidth > 0.0f) ? flex::Fixed(style.wrapWidth) : flex::Auto(),
        .visible = visible,
    });
    return detail::buildCatalogErrorCard(wrap, sans, sansMed, sourceSegW, errorMsg, style);
}

inline CatalogErrorCardSlots addCatalogErrorCard(upix::ui::flex::Layout& layout, ImFont* sans, ImFont* sansMed,
                                                 float sourceSegW, const char* errorMsg,
                                                 const CatalogErrorCardStyle& style, bool visible = true) {
    using namespace upix::ui;
    auto wrap = layout.col({
        .padding = style.wrapPadding,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = (style.wrapWidth > 0.0f) ? flex::Fixed(style.wrapWidth) : flex::Auto(),
        .visible = visible,
    });
    return detail::buildCatalogErrorCard(wrap, sans, sansMed, sourceSegW, errorMsg, style);
}

inline CatalogErrorCardActions drawCatalogErrorCard(ImDrawList* dl, const upix::ui::flex::Layout& fx,
                                                    const CatalogErrorCardSlots& slots, ImFont* sans, ImFont* sansMed,
                                                    const char* errorMsg, int sourceIdx,
                                                    const CatalogErrorCardStyle& style, const CatalogErrorCardIds& ids,
                                                    bool interactive = true) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const auto& t = geist::tokens();
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float labelFs = dp(geist::type::LABEL);
    const float rMd = dp(geist::radius::MD);
    const float rLg = dp(geist::radius::LG);
    const char* detailStr = (errorMsg && errorMsg[0]) ? errorMsg : "";

    const flex::Rect cardR = slots.card.rect();
    ctl::flatSection(dl, cardR.p0(), cardR.p1(), rLg, style.cardBg, t.errorBorder);

    const flex::Rect iconR = fx.rect(slots.icon);
    ctl::flatSection(dl, iconR.p0(), iconR.p1(), rMd, t.errorSoft, t.errorBorder);
    drawIcon(dl, "alert-circle", iconR.center(), style.iconGlyphSize, t.error, dp(1.7f));

    drawTextCentered(dl, sansMed, bodyFs, fx.p0(slots.title), fx.p1(slots.title), t.ink,
                     tr(Key::ModelsCatalogErrTitle));

    if (fx.isVisible(slots.detail) && sans && detailStr[0]) {
        const flex::Rect detR = fx.rect(slots.detail);
        const float snappedSmallFs = snapFontPx(smallFs);
        const float wrapW = std::max(1.0f, detR.w);
        const ImVec2 sz = sans->CalcTextSizeA(snappedSmallFs, FLT_MAX, wrapW, detailStr);
        const float tx = detR.x + std::max(0.0f, (detR.w - std::min(detR.w, sz.x)) * 0.5f);
        dl->AddText(sans, snappedSmallFs, snapTextPt(sans, snappedSmallFs, ImVec2(tx, detR.y)), t.body, detailStr,
                    nullptr, wrapW);
    }

    CatalogErrorCardActions actions{};
    const flex::Rect segR = fx.rect(slots.sourceSeg);
    int cardSourceIdx = sourceIdx;
    if (ctl::segmented(dl, ids.sourceSeg, segR.p0(), segR.size(), kSourceLabels.data(), kSourceCount, cardSourceIdx,
                       sans, labelFs, !interactive, true)) {
        actions.selectedSourceIdx = cardSourceIdx;
    }

    if (ctl::primaryButton(dl, ids.retryBtn, tr(Key::ModelsRetry), sansMed, fx.p0(slots.retryBtn),
                           fx.p1(slots.retryBtn), interactive)) {
        actions.retryClicked = true;
    }

    if (style.showImportButton && fx.isVisible(slots.importBtn)) {
        if (ctl::secondaryButton(dl, ids.importBtn, tr(Key::ModelsImportLocal), sansMed, fx.p0(slots.importBtn),
                                 fx.p1(slots.importBtn), nullptr, interactive, false, smallFs)) {
            actions.importClicked = true;
        }
    }

    return actions;
}

} // namespace upix::views::models_detail
