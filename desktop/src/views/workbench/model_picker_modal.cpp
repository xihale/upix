// views/workbench/model_picker_modal.cpp — Centered searchable model catalog modal.
#include "views/workbench/internal.hpp"
#include "views/models/grouping.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

namespace {

constexpr const char* kSourceLabels[3] = {"HF-Mirror", "Hugging Face", "GitHub"};
constexpr const char* kSourceValues[3] = {"hf-mirror", "hf", "github"};

int resolveSourceIndex(const std::string& modelSource) {
    for (int i = 0; i < 3; ++i) {
        if (modelSource == kSourceValues[i]) return i;
    }
    return 0;
}

struct PickerErrorCardSlots {
    upix::ui::flex::Container card;
    upix::ui::flex::Slot icon;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot detail;
    upix::ui::flex::Slot sourceSeg;
    upix::ui::flex::Slot retryBtn;
};

} // namespace

void renderModelPickerModal(ImVec2 winSize, UiViewState& ui, upix::gui::AppState& app,
                            const upix::gui::Snapshot& snap, ModelPickerState& state,
                            bool justOpened) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;

    static int kbCursor = -1;
    static std::string lastQuery;

    const bool interactive = ui.showModelPicker;
    const float rawBoxT = motion::reduceMotion() ? 1.0f : ui.modelPickerAnimT;
    const float clampedT = std::clamp(rawBoxT, 0.0f, 1.0f);
    // Keep box coordinates clean inside [0..1] (no edge clipping on slight bounce).
    const float boxT = rawBoxT;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(winSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGuiWindowFlags modalFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground;
    if (!interactive) {
        modalFlags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                      ImGuiWindowFlags_NoBringToFrontOnFocus;
    }
    ImGui::Begin("##model_picker_modal_layer", nullptr, modalFlags);
    ImDrawList* mdl = ImGui::GetWindowDrawList();

    // Full-window backdrop scrim fading cleanly with morph progress.
    mdl->AddRectFilled(ImVec2(0.0f, 0.0f), winSize, withAlpha(t.scrim, t.scrimAlpha * clampedT));

    const std::string qLower = models_detail::toLowerTrimmed(state.search);
    if (justOpened || qLower != lastQuery) {
        kbCursor = -1;
        if (qLower != lastQuery) {
            state.scroll = 0.0f;
            state.scrollTarget = 0.0f;
        }
        lastQuery = qLower;
    }

    static std::vector<models_detail::MergedModelGroup> gCachedGroups;
    static std::vector<const upix::gui::ModelItem*> gCachedFlatItems;
    static std::uint64_t gCachedModelsSeq = UINT64_MAX;
    static std::string gCachedQuery;
    static upix::i18n::Locale gCachedLocale = upix::i18n::Locale::En;
    static std::uint64_t gCachedFilterVer = 0;
    static bool gHasCache = false;

    using upix::i18n::Key;
    using upix::i18n::tr;
    const auto curLocale = upix::i18n::current_locale();
    if (!gHasCache || gCachedModelsSeq != snap.models_seq || gCachedQuery != qLower || gCachedLocale != curLocale) {
        gCachedGroups = models_detail::buildUnifiedFilteredGroups(snap, "all", qLower);
        gCachedFlatItems.clear();
        size_t totalHits = 0;
        for (const auto& g : gCachedGroups) totalHits += g.items.size();
        gCachedFlatItems.reserve(totalHits);
        for (const auto& g : gCachedGroups) {
            for (const auto& m : g.items) gCachedFlatItems.push_back(&m);
        }

        gCachedModelsSeq = snap.models_seq;
        gCachedQuery = qLower;
        gCachedLocale = curLocale;
        ++gCachedFilterVer;
        gHasCache = true;
    }
    const auto& groups = gCachedGroups;
    const auto& flatItems = gCachedFlatItems;
    const size_t totalHits = flatItems.size();
    if (kbCursor >= static_cast<int>(totalHits)) {
        kbCursor = -1;
    }

    const bool hasQuery = !qLower.empty();
    if (snap.remote_error.empty()) {
        state.dismissedRemoteError.clear();
        state.showSourceSwitcher = false;
    }
    const bool showCatalogErrorCard = (totalHits == 0) && !snap.remote_error.empty() &&
                                      (!hasQuery || snap.installed.empty());
    const bool showCatalogErrorBanner = !showCatalogErrorCard && !snap.remote_error.empty() &&
                                        snap.remote_error != state.dismissedRemoteError;
    if (!showCatalogErrorBanner) {
        state.showSourceSwitcher = false;
    }

    const int sourceIdx = resolveSourceIndex(snap.model_source);

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float labelFs = dp(geist::type::LABEL);
    const float monoFs = dp(geist::type::MONO);
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);
    const float rSm = dp(geist::radius::SM);
    const float spSm = dp(geist::space::SM);
    const float spMd = dp(geist::space::MD);
    const float spLg = dp(geist::space::LG);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);

    const float dlgW = std::min(dp(660.0f), std::max(dp(320.0f), winSize.x - dp(48.0f)));
    const float dlgH = std::min(dp(560.0f), std::max(dp(280.0f), winSize.y - dp(64.0f)));

    const char* manageLabel = tr(Key::PickerManageModels);
    const ImVec2 msz = calcText(mediumFont, smallFs, manageLabel);
    const float inputH = std::max(dp(30.0f), std::ceil(bodyFs) + dp(8.0f));
    const float kBarH = std::max(dp(50.0f), inputH + dp(18.0f));
    const float kFootH = std::max(dp(44.0f), std::ceil(msz.y) + dp(20.0f));
    const float kHdrH = std::max(dp(32.0f), std::ceil(calcText(mediumFont, bodyFs, tr(Key::ModelsProbeText)).y) + dp(12.0f));
    const float kRowH = std::max({dp(52.0f), dp(ctl::geom::ROW_MIN_H),
                                  std::ceil(calcText(mediumFont, bodyFs, tr(Key::ModelsProbeText)).y) + dp(28.0f)});
    const float kGrpGap = dp(6.0f);

    float maxSrcLblW = 0.0f;
    for (int i = 0; i < 3; ++i) {
        maxSrcLblW = std::max(maxSrcLblW, calcText(sansFont, labelFs, kSourceLabels[i]).x);
    }
    const float sourceSegW = std::max(dp(48.0f), std::ceil(maxSrcLblW + dp(24.0f))) * 3.0f + dp(ctl::geom::SEG_PAD) * 2.0f;
    const float segH = dp(ctl::geom::SEG_H_COMPACT);

    const std::string errBannerText = showCatalogErrorBanner
        ? std::format("{} · {}", tr(Key::ModelsCatalogErrBannerTitle), snap.remote_error)
        : std::string();
    const ImVec2 errBannerMsgSz = showCatalogErrorBanner ? calcText(sansFont, smallFs, errBannerText.c_str()) : ImVec2(0.0f, 0.0f);
    const float errBannerBtnH = std::max(dp(26.0f), std::ceil(calcText(mediumFont, labelFs, tr(Key::ModelsRetry)).y) + dp(8.0f));
    const float errRetryBtnW = std::max(dp(58.0f), std::ceil(calcText(mediumFont, labelFs, tr(Key::ModelsRetry)).x) + dp(18.0f));
    const float errSourceBtnW = std::max(dp(90.0f), std::ceil(calcText(mediumFont, labelFs, tr(Key::ModelsSwitchSource)).x) + dp(18.0f));
    const float errCloseSz = dp(26.0f);
    const float errBannerH = std::max(dp(40.0f), std::ceil(std::max(errBannerMsgSz.y, errBannerBtnH)) + dp(12.0f));
    const ImVec2 srcLblSz = calcText(mediumFont, smallFs, tr(Key::ModelsSourceLabel));
    const float errSourceRowH = std::max(dp(44.0f), segH + dp(12.0f));

    static flex::Context modalCtx;
    flex::Layout fx(modalCtx);
    auto screen = fx.col({
        .padding = flex::Edges::xy(dp(24.0f), dp(32.0f)),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    auto dlg = screen.col({
        .width = flex::Fixed(dlgW),
        .height = flex::Fixed(dlgH),
    });
    auto bar = dlg.row({
        .padding = flex::Edges::xy(spLg, 0.0f),
        .gap = spMd,
        .align = flex::Align::Center,
        .height = flex::Fixed(kBarH),
    });
    const float sIconSz = dp(18.0f);
    const float barBtnSz = dp(28.0f);
    const flex::Slot sIconSlot = bar.slot(flex::Fixed(sIconSz), flex::Fixed(sIconSz));
    const flex::Slot inputSlot = bar.slot(flex::Grow(1.0f).min(dp(60.0f)), flex::Fixed(inputH));
    const flex::Slot clearSlot = bar.slot({
        .width = flex::Fixed(barBtnSz),
        .height = flex::Fixed(barBtnSz),
        .visible = (state.search[0] != '\0'),
    });
    const flex::Slot closeSlot = bar.slot(flex::Fixed(barBtnSz), flex::Fixed(barBtnSz));

    auto errBannerWrap = dlg.col({
        .padding = flex::Edges::only(spLg, spMd, spLg, dp(4.0f)),
        .gap = dp(6.0f),
        .visible = showCatalogErrorBanner,
    });
    auto errBanner = errBannerWrap.row({
        .padding = flex::Edges::only(dp(12.0f), dp(6.0f), dp(8.0f), dp(6.0f)),
        .gap = dp(8.0f),
        .align = flex::Align::Center,
        .height = flex::Fixed(errBannerH),
    });
    const flex::Slot errIconSlot = errBanner.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    const flex::Slot errMsgSlot = errBanner.slot(flex::Grow(1.0f, dp(40.0f)).min(dp(40.0f)),
                                                 flex::Fixed(std::max(smallFs, errBannerMsgSz.y)));
    const flex::Slot errRetrySlot = errBanner.slot(flex::Fixed(errRetryBtnW), flex::Fixed(errBannerBtnH));
    const flex::Slot errSourceSlot = errBanner.slot(flex::Fixed(errSourceBtnW), flex::Fixed(errBannerBtnH));
    const flex::Slot errCloseSlot = errBanner.slot(flex::Fixed(errCloseSz), flex::Fixed(errCloseSz));

    auto errSourceRow = errBannerWrap.row({
        .padding = flex::Edges::only(dp(12.0f), dp(6.0f), dp(12.0f), dp(6.0f)),
        .gap = spMd,
        .align = flex::Align::Center,
        .height = flex::Fixed(errSourceRowH),
        .visible = state.showSourceSwitcher,
    });
    const flex::Slot errSrcLblSlot = errSourceRow.slot(flex::Fixed(std::ceil(srcLblSz.x) + dp(2.0f)),
                                                       flex::Fixed(srcLblSz.y));
    const flex::Slot errSrcSegSlot = errSourceRow.slot(flex::Grow(1.0f), flex::Fixed(segH));

    const flex::Slot listSlot = dlg.slot(flex::Auto(), flex::Grow(1.0f));

    auto foot = dlg.row({
        .padding = flex::Edges::xy(spLg, 0.0f),
        .gap = spMd,
        .align = flex::Align::Center,
        .height = flex::Fixed(kFootH),
    });
    foot.spacer(1.0f);
    const flex::Slot mngSlot = foot.slot(
        flex::Fixed(std::ceil(msz.x) + dp(16.0f)),
        flex::Fixed(std::max(dp(28.0f), std::ceil(msz.y) + dp(10.0f))));

    fx.solve(flex::Rect{0.0f, 0.0f, winSize.x, winSize.y});
    const flex::Rect targetDlgRect = fx.rect(dlg);

    float srcX0 = targetDlgRect.x + targetDlgRect.w * 0.06f;
    float srcY0 = targetDlgRect.y + targetDlgRect.h * 0.06f;
    float srcX1 = targetDlgRect.right() - targetDlgRect.w * 0.06f;
    float srcY1 = targetDlgRect.bottom() - targetDlgRect.h * 0.06f;
    const float minOriginSz = dp(10.0f);
    const auto hasBox = [&](const TopbarHitRegion& r) {
        return (r.x1 - r.x0) > minOriginSz && (r.y1 - r.y0) > minOriginSz;
    };
    if (!interactive && hasBox(ui.modelTriggerRect)) {
        srcX0 = ui.modelTriggerRect.x0;
        srcY0 = ui.modelTriggerRect.y0;
        srcX1 = ui.modelTriggerRect.x1;
        srcY1 = ui.modelTriggerRect.y1;
    } else if (ui.modelPickerHasOrigin && hasBox(ui.modelPickerOriginRect)) {
        srcX0 = ui.modelPickerOriginRect.x0;
        srcY0 = ui.modelPickerOriginRect.y0;
        srcX1 = ui.modelPickerOriginRect.x1;
        srcY1 = ui.modelPickerOriginRect.y1;
    } else if (hasBox(ui.modelTriggerRect)) {
        srcX0 = ui.modelTriggerRect.x0;
        srcY0 = ui.modelTriggerRect.y0;
        srcX1 = ui.modelTriggerRect.x1;
        srcY1 = ui.modelTriggerRect.y1;
    }

    ImVec2 curP0, curP1;
    motion::morphRect(ImVec2(srcX0, srcY0), ImVec2(srcX1, srcY1),
                      targetDlgRect.p0(), targetDlgRect.p1(), boxT, curP0, curP1);
    curP0 = snapPt(curP0);
    curP1 = snapPt(curP1);
    const float curRadius = rMd + (rLg - rMd) * clampedT;

    // Box leads, text follows: content stays tucked behind surface until the
    // container has mostly reached target width/height, and fades out early on close.
    const float revealT = motion::reduceMotion()
        ? 1.0f
        : (interactive
            ? std::clamp((clampedT - 0.35f) / 0.65f, 0.0f, 1.0f)
            : std::clamp((clampedT - 0.50f) / 0.50f, 0.0f, 1.0f));

    // Anchor inner dialog layout to the morphing card's top-left corner so text
    // glides together with the container instead of sitting frozen in the center.
    const float shiftX = (clampedT < 0.999f) ? snapPx(curP0.x - targetDlgRect.x) : 0.0f;
    const float shiftY = (clampedT < 0.999f) ? snapPx(curP0.y - targetDlgRect.y) : 0.0f;
    if (shiftX != 0.0f || shiftY != 0.0f) {
        fx.solve(flex::Rect{shiftX, shiftY, winSize.x, winSize.y});
    }

    const flex::Rect dlgRect = fx.rect(dlg);
    const flex::Rect barR = fx.rect(bar);
    const flex::Rect searchIconR = fx.rect(sIconSlot);
    const flex::Rect inputR = fx.rect(inputSlot);
    const flex::Rect clearSearchR = fx.rect(clearSlot);
    const flex::Rect closeR = fx.rect(closeSlot);
    const flex::Rect listR = fx.rect(listSlot);
    const flex::Rect footR = fx.rect(foot);
    const flex::Rect mngR = fx.rect(mngSlot);

    ctl::finish(mdl, curP0, curP1, ctl::Finish::Menu, curRadius);
    mdl->AddRectFilled(curP0, curP1, t.surface, curRadius);
    mdl->PushClipRect(curP0, curP1, true);

    if (revealT > 0.01f) {
    // ── Top search bar ──
    drawIcon(mdl, "search", searchIconR.center(), dp(17.0f), t.mute, dp(1.5f));
    if (interactive && clampedT > 0.85f) {
        const float snappedBodyFs = snapFontPx(bodyFs);
        const ImVec2 cursorPos = snapPt(inputR.x, inputR.y);
        const float padY = std::max(0.0f, drawTextPosYCentered(sansFont, snappedBodyFs, inputR.y, inputR.bottom(),
                                                               state.search[0] ? state.search : tr(Key::ModelsSearchHint)) - cursorPos.y);
        ImGui::PushID("##picker_modal_input");
        ImGui::SetCursorScreenPos(cursorPos);
        if (sansFont) ImGui::PushFont(sansFont, snappedBodyFs);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, t.ink);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, t.faint);
        ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, t.accentSoft);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(dpI(2.0f), padY));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::SetNextItemWidth(inputR.w);
        if (justOpened || ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputTextWithHint("##pk_q", tr(Key::ModelsSearchHint), state.search, sizeof(state.search));
        ctl::hoverCursor(ImGui::IsItemHovered(), ctl::HitKind::text);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(5);
        if (sansFont) ImGui::PopFont();
        ImGui::PopID();
    } else if (revealT > 0.01f) {
        const char* previewText = state.search[0] ? state.search : tr(Key::ModelsSearchHint);
        const ImU32 previewCol = state.search[0] ? t.ink : t.faint;
        ellipsisTextCentered(mdl, sansFont, bodyFs, inputR.x + dp(2.0f), inputR.y, inputR.bottom(),
                             std::max(dp(8.0f), inputR.w - dp(4.0f)), previewCol, previewText);
    }
    if (interactive && state.search[0] != '\0') {
        if (ctl::iconAction(mdl, ImGui::GetID("##picker_clear_q"), clearSearchR.p0(), clearSearchR.w, "x",
                            tr(Key::PickerClearSearch), sansFont, dp(13.0f), rSm, true, false)) {
            state.search[0] = '\0';
        }
    }
    if (ctl::iconAction(mdl, ImGui::GetID("##picker_close"), closeR.p0(), closeR.w, "x",
                        tr(Key::PickerCloseEsc), sansFont, dp(15.0f), rSm, interactive, false)) {
        ui.showModelPicker = false;
    }
    ctl::hHairline(mdl, dlgRect.x + hairlinePx(), dlgRect.right() - hairlinePx(),
                   barR.bottom() - hairlinePx(), t.outline);

    // ── Slim dismissible inline remote catalog error banner (when installed models remain visible) ──
    if (showCatalogErrorBanner) {
        const flex::Rect ebR = fx.rect(errBanner);
        ctl::flatSection(mdl, ebR.p0(), ebR.p1(), rMd, t.errorSoft, t.errorBorder);
        drawIcon(mdl, "alert-circle", fx.rect(errIconSlot).center(), dp(15.0f), t.error, dp(1.6f));

        const flex::Rect emR = fx.rect(errMsgSlot);
        ellipsisTextCentered(mdl, sansFont, smallFs, emR.x, emR.y, emR.bottom(),
                             emR.w, t.ink, errBannerText.c_str());

        if (ctl::secondaryButton(mdl, ImGui::GetID("##picker_err_banner_retry"), tr(Key::ModelsRetry), mediumFont,
                                 fx.p0(errRetrySlot), fx.p1(errRetrySlot), nullptr, interactive, false, labelFs)) {
            state.dismissedRemoteError.clear();
            state.showSourceSwitcher = false;
            app.refreshModels();
        }
        if (ctl::secondaryButton(mdl, ImGui::GetID("##picker_err_banner_source_toggle"), tr(Key::ModelsSwitchSource),
                                 mediumFont, fx.p0(errSourceSlot), fx.p1(errSourceSlot), nullptr, interactive, false,
                                 labelFs)) {
            state.showSourceSwitcher = !state.showSourceSwitcher;
        }
        if (ctl::iconAction(mdl, ImGui::GetID("##picker_err_banner_dismiss"), fx.p0(errCloseSlot), errCloseSz,
                            "x", tr(Key::ModelsCloseBanner), sansFont, dp(11.5f), rMd, interactive, false)) {
            state.dismissedRemoteError = snap.remote_error;
            state.showSourceSwitcher = false;
        }

        if (state.showSourceSwitcher && fx.isVisible(errSourceRow)) {
            const flex::Rect srR = fx.rect(errSourceRow);
            ctl::flatSection(mdl, srR.p0(), srR.p1(), rMd, t.panelBg, t.outline);
            const flex::Rect slR = fx.rect(errSrcLblSlot);
            drawTextCenteredY(mdl, mediumFont, smallFs, slR.x, slR.y, slR.bottom(),
                              t.body, tr(Key::ModelsSourceLabel));
            const flex::Rect segR = fx.rect(errSrcSegSlot);
            int bannerSourceIdx = sourceIdx;
            if (ctl::segmented(mdl, ImGui::GetID("##picker_err_banner_source_seg"), segR.p0(), segR.size(),
                               kSourceLabels, 3, bannerSourceIdx, sansFont, labelFs, !interactive, true)) {
                state.dismissedRemoteError.clear();
                state.showSourceSwitcher = false;
                app.setModelSource(kSourceValues[bannerSourceIdx]);
            }
        }
    }

    // ── Precompute scrollable catalog layout & item positions via Flexbox (cached) ──
    static flex::Context listCtx;
    static std::vector<flex::Rect> cachedHdrRects;
    static std::vector<flex::Rect> cachedRowRects;
    static std::vector<float> cachedFlatItemTop;
    static float cachedListContentH = 0.0f;
    static std::uint64_t cachedLayoutFilterVer = 0;
    static float cachedListW = -1.0f;
    static float cachedListH = -1.0f;
    static float cachedDpi = -1.0f;

    static flex::Context errCardCtx;
    flex::Layout errCardFx(errCardCtx);
    PickerErrorCardSlots errCardSlots{};
    float errCardContentH = 0.0f;

    const float frameInset = hairlinePx();
    const float dpi = currentDpiScale();
    if (showCatalogErrorCard) {
        cachedHdrRects.clear();
        cachedRowRects.clear();
        cachedFlatItemTop.clear();

        const float snappedSmallFs = snapFontPx(smallFs);
        const float cardW = std::min(dp(440.0f), std::max(dp(240.0f), listR.w - spLg * 2.0f));
        const float padX = dp(24.0f);
        const float padY = dp(22.0f);
        const float innerW = std::max(dp(160.0f), cardW - padX * 2.0f);

        const char* titleStr = tr(Key::ModelsCatalogErrTitle);
        const char* detailStr = snap.remote_error.c_str();
        const char* retryStr = tr(Key::ModelsRetry);

        const ImVec2 titleSz = calcText(mediumFont, bodyFs, titleStr);
        const ImVec2 detailSz = (sansFont && detailStr[0])
            ? sansFont->CalcTextSizeA(snappedSmallFs, FLT_MAX, innerW, detailStr)
            : ImVec2(0.0f, 0.0f);
        const float retryBtnH = std::max(dp(34.0f), std::ceil(calcText(mediumFont, bodyFs, retryStr).y) + dp(14.0f));
        const float retryBtnW = std::max(dp(96.0f), std::ceil(calcText(mediumFont, bodyFs, retryStr).x) + dp(36.0f));
        const float cardSegW = std::min(innerW, sourceSegW);

        auto wrap = errCardFx.col({
            .padding = flex::Edges::xy(spLg, spLg),
            .justify = flex::Justify::Center,
            .align = flex::Align::Center,
        });
        auto card = wrap.col({
            .padding = flex::Edges::xy(padX, padY),
            .gap = spSm,
            .justify = flex::Justify::Center,
            .align = flex::Align::Center,
            .width = flex::Fixed(cardW),
        });
        const auto iconSlot = card.slot(flex::Fixed(dp(38.0f)), flex::Fixed(dp(38.0f)),
                                        flex::AlignSelf::Center,
                                        flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::XS)));
        const auto titleSlot = card.slot(flex::Fixed(innerW), flex::Fixed(std::ceil(titleSz.y) + dp(2.0f)));
        const auto detailSlot = card.slot(flex::Fixed(innerW),
                                          flex::Fixed(detailStr[0] ? (std::ceil(detailSz.y) + dp(2.0f)) : 0.0f),
                                          flex::AlignSelf::Center,
                                          flex::Edges::only(0.0f, 0.0f, 0.0f, spSm),
                                          detailStr[0] != '\0');
        const auto sourceSegSlot = card.slot(flex::Fixed(cardSegW), flex::Fixed(segH),
                                             flex::AlignSelf::Center,
                                             flex::Edges::only(0.0f, 0.0f, 0.0f, spSm));
        const auto retrySlot = card.slot(flex::Fixed(retryBtnW), flex::Fixed(retryBtnH), flex::AlignSelf::Center);
        errCardSlots = {card, iconSlot, titleSlot, detailSlot, sourceSegSlot, retrySlot};

        const float cardAvailW = std::max(1.0f, listR.w - frameInset * 2.0f);
        errCardContentH = errCardFx.solveWidth(ImVec2(0.0f, 0.0f), cardAvailW, false).h;
        cachedListContentH = errCardContentH;
    } else if (totalHits == 0) {
        cachedHdrRects.clear();
        cachedRowRects.clear();
        cachedFlatItemTop.clear();
        cachedListContentH = dp(96.0f);
    } else if (cachedLayoutFilterVer != gCachedFilterVer ||
               std::fabs(cachedListW - listR.w) > 0.25f ||
               std::fabs(cachedListH - listR.h) > 0.25f ||
               std::fabs(cachedDpi - dpi) > 1e-4f) {
        flex::Layout listFx(listCtx);
        std::vector<flex::Slot> grpHdrSlots;
        std::vector<flex::Slot> rowSlots;
        grpHdrSlots.reserve(groups.size());
        rowSlots.reserve(totalHits);

        auto listCol = listFx.col({
            .padding = flex::Edges::only(0.0f, dp(4.0f), 0.0f, dp(10.0f)),
            .gap = kGrpGap,
        });
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            const bool cjkHdr = ctl::hasNonAsciiUtf8(g.title.c_str());
            ImFont* hdrFont = cjkHdr ? mediumFont : monoFont;
            const float hdrBoxH = std::ceil(calcText(hdrFont, bodyFs, g.title.c_str()).y);

            auto gCol = listCol.col({.gap = 0.0f});
            auto hdrRow = gCol.row({
                .padding = flex::Edges::xy(spLg, 0.0f),
                .align = flex::Align::Center,
                .height = flex::Fixed(kHdrH),
            });
            grpHdrSlots.push_back(hdrRow.slot(flex::Grow(1.0f), flex::Fixed(hdrBoxH)));
            for (size_t mi = 0; mi < g.items.size(); ++mi) {
                rowSlots.push_back(gCol.slot(flex::Fraction(1.0f), flex::Fixed(kRowH)));
            }
        }
        cachedListContentH = listFx.solveWidth(ImVec2(0.0f, 0.0f), listR.w, false).h;
        cachedFlatItemTop.clear();
        cachedFlatItemTop.reserve(totalHits);
        for (const auto& rs : rowSlots) {
            cachedFlatItemTop.push_back(listFx.rect(rs).y);
        }
        const float maxScrollPre = std::max(0.0f, cachedListContentH - listR.h);
        const float rowWPre = std::max(1.0f, listR.w - frameInset * 2.0f - (maxScrollPre > 0.0f ? dp(10.0f) : 0.0f));
        listFx.solveWidth(ImVec2(0.0f, 0.0f), rowWPre);
        cachedHdrRects.clear();
        cachedHdrRects.reserve(grpHdrSlots.size());
        for (const auto& hs : grpHdrSlots) cachedHdrRects.push_back(listFx.rect(hs));
        cachedRowRects.clear();
        cachedRowRects.reserve(rowSlots.size());
        for (const auto& rs : rowSlots) cachedRowRects.push_back(listFx.rect(rs));

        cachedLayoutFilterVer = gCachedFilterVer;
        cachedListW = listR.w;
        cachedListH = listR.h;
        cachedDpi = dpi;
    }

    const float listContentH = cachedListContentH;
    const float maxScroll = std::max(0.0f, listContentH - listR.h);

    auto pickModelRow = [&](const upix::gui::ModelItem& item) {
        if (!item.remote || item.name == snap.downloading) {
            app.setModel(item.name);
            ui.showModelPicker = false;
            return;
        }
        if (snap.downloading.empty()) {
            app.setModel(item.name);
            app.downloadModel(item.name);
            ui.showModelPicker = false;
        }
    };

    // Keyboard navigation (↑↓ · ↵ · Esc) with auto-scroll
    bool kbMoved = false;
    if (interactive && !flatItems.empty()) {
        const int nItems = static_cast<int>(flatItems.size());
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
            kbCursor = (kbCursor < 0) ? 0 : (kbCursor + 1) % nItems;
            kbMoved = true;
        } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
            kbCursor = (kbCursor <= 0) ? (nItems - 1) : (kbCursor - 1);
            kbMoved = true;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
            const int pickIdx = (kbCursor >= 0 && kbCursor < nItems) ? kbCursor : 0;
            pickModelRow(*flatItems[static_cast<size_t>(pickIdx)]);
        }
    }
    if (kbMoved && kbCursor >= 0 && static_cast<size_t>(kbCursor) < cachedFlatItemTop.size() && maxScroll > 0.0f) {
        const float itemTop = cachedFlatItemTop[static_cast<size_t>(kbCursor)];
        const float itemBot = itemTop + kRowH;
        const float pad = dp(4.0f);
        if (itemTop - pad < state.scrollTarget) {
            state.scrollTarget = std::max(0.0f, itemTop - pad);
        } else if (itemBot + pad > state.scrollTarget + listR.h) {
            state.scrollTarget = std::min(maxScroll, itemBot + pad - listR.h);
        }
    }

    ImGuiIO& io = ImGui::GetIO();
    if (ctl::mouseIn(listR.p0(), listR.p1()) && std::fabs(io.MouseWheel) > 0.001f && maxScroll > 0.0f) {
        state.scrollTarget -= io.MouseWheel * dp(36.0f);
    }
    state.scrollTarget = std::clamp(state.scrollTarget, 0.0f, maxScroll);
    state.scroll = std::clamp(motion::smoothScroll(ImGui::GetID("wb.picker_scroll"), state.scrollTarget), 0.0f, maxScroll);

    const float listOrgX = listR.x + frameInset;
    const float listOrgY = listR.y - state.scroll;

    const ImVec2 listClipMin(listR.x + frameInset, listR.y);
    const ImVec2 listClipMax(listR.right() - frameInset, std::max(listR.y + dp(2.0f), listR.bottom() - frameInset));
    mdl->PushClipRect(listClipMin, listClipMax, true);
    if (showCatalogErrorCard) {
        const float cardAvailW = std::max(1.0f, listR.w - frameInset * 2.0f - (maxScroll > 0.0f ? dp(10.0f) : 0.0f));
        const float cardTopY = (errCardContentH <= listR.h)
            ? (listR.y + (listR.h - errCardContentH) * 0.5f)
            : (listR.y - state.scroll);
        errCardFx.solveWidth(ImVec2(listOrgX, cardTopY), cardAvailW);

        const flex::Rect cardR = errCardSlots.card.rect();
        ctl::flatSection(mdl, cardR.p0(), cardR.p1(), rLg, t.panelBg, t.errorBorder);

        const flex::Rect iconR = errCardFx.rect(errCardSlots.icon);
        ctl::flatSection(mdl, iconR.p0(), iconR.p1(), rMd, t.errorSoft, t.errorBorder);
        drawIcon(mdl, "alert-circle", iconR.center(), dp(18.0f), t.error, dp(1.7f));

        drawTextCentered(mdl, mediumFont, bodyFs, errCardFx.p0(errCardSlots.title), errCardFx.p1(errCardSlots.title),
                         t.ink, tr(Key::ModelsCatalogErrTitle));

        if (errCardFx.isVisible(errCardSlots.detail) && sansFont) {
            const flex::Rect detR = errCardFx.rect(errCardSlots.detail);
            const float snappedSmallFs = snapFontPx(smallFs);
            const float wrapW = std::max(1.0f, detR.w);
            const ImVec2 sz = sansFont->CalcTextSizeA(snappedSmallFs, FLT_MAX, wrapW, snap.remote_error.c_str());
            const float tx = detR.x + std::max(0.0f, (detR.w - std::min(detR.w, sz.x)) * 0.5f);
            mdl->AddText(sansFont, snappedSmallFs,
                         snapTextPt(sansFont, snappedSmallFs, ImVec2(tx, detR.y)),
                         t.body, snap.remote_error.c_str(), nullptr, wrapW);
        }

        const flex::Rect segR = errCardFx.rect(errCardSlots.sourceSeg);
        int cardSourceIdx = sourceIdx;
        if (ctl::segmented(mdl, ImGui::GetID("##picker_err_card_source"), segR.p0(), segR.size(),
                           kSourceLabels, 3, cardSourceIdx, sansFont, labelFs, !interactive, true)) {
            state.dismissedRemoteError.clear();
            state.showSourceSwitcher = false;
            app.setModelSource(kSourceValues[cardSourceIdx]);
        }

        if (ctl::primaryButton(mdl, ImGui::GetID("##picker_err_card_retry"), tr(Key::ModelsRetry), mediumFont,
                               errCardFx.p0(errCardSlots.retryBtn), errCardFx.p1(errCardSlots.retryBtn), interactive)) {
            state.dismissedRemoteError.clear();
            state.showSourceSwitcher = false;
            app.refreshModels();
        }
    } else if (totalHits == 0) {
        const char* emptyTitle = tr(hasQuery ? Key::ModelsEmptyFiltered : Key::ModelsEmptyCatalog);
        drawTextCentered(mdl, sansFont, bodyFs, listR.p0(), listR.p1(), t.mute, emptyTitle);
    } else {
        const float kActionBox = dp(28.0f);
        const float sizeColW = std::max(dp(78.0f), std::ceil(calcText(monoFont, monoFs, "999.99 MB").x) + dp(6.0f));
        const float pctMaxW = std::ceil(calcText(monoFont, monoFs, "100%").x) + dp(2.0f);
        bool anyDlInPicker = false;
        for (const auto* item : flatItems) {
            if (item->remote && snap.downloading == item->name && snap.download_pct >= 0) {
                anyDlInPicker = true;
                break;
            }
        }
        const float dlStatusMaxW = snap.download_cancelling
                                       ? (std::ceil(calcText(sansFont, monoFs, tr(Key::ModelsCancelling)).x) + dp(2.0f))
                                       : pctMaxW;
        const float trailColW = anyDlInPicker
                                    ? std::max(dp(54.0f), dp(8.0f) + dp(6.0f) + dlStatusMaxW + dp(6.0f) + kActionBox)
                                    : kActionBox;
        const float chipPadX = dp(6.0f);

        int flatIdx = 0;
        static flex::Context rowCtx;
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            flex::Rect hdrR = cachedHdrRects[gi];
            hdrR.x += listOrgX;
            hdrR.y += listOrgY;

            if (hdrR.bottom() >= listR.y && hdrR.y <= listR.bottom()) {
                char cntStr[16] = {};
                formatInto(cntStr, "{}", g.items.size());
                const bool cjkHdr = ctl::hasNonAsciiUtf8(g.title.c_str());
                ImFont* hdrFont = cjkHdr ? mediumFont : monoFont;
                ctl::familyGroupChip(mdl, hdrFont, hdrR.p0(), g.title.c_str(), cntStr, hdrR.h,
                                     bodyFs, nullptr, 0.0f, hdrR.w);
            }

            for (size_t mi = 0; mi < g.items.size(); ++mi, ++flatIdx) {
                const auto* m = &g.items[mi];
                flex::Rect rowR = cachedRowRects[static_cast<size_t>(flatIdx)];
                rowR.x += listOrgX;
                rowR.y += listOrgY;

                if (rowR.bottom() < listR.y || rowR.y > listR.bottom()) continue;

                ImGui::PushID(m->remote ? "r" : "i");
                ImGui::PushID(m->name.c_str());

                const bool isSel = (m->name == snap.model);
                const bool isDl = (m->remote && snap.downloading == m->name && snap.download_pct >= 0);
                const bool isDlBtn = (m->remote && !isDl);
                const bool showRemCurChip = (isSel && m->remote);

                const std::string displayTitleStr(models_detail::stripFamilyPrefixForDisplay(g.title, *m));
                const char* rowTitle = displayTitleStr.c_str();
                const bool nameShortened = (displayTitleStr != m->name);
                const ImVec2 nameSz = calcText(mediumFont, bodyFs, rowTitle);

                char scaleBuf[16] = {};
                formatInto(scaleBuf, "{}×", std::max(1, m->scale));
                const float scaleChipW = ctl::metaChipWidth(monoFont, scaleBuf, false, chipPadX);

                char sceneBuf[64] = {};
                const ctl::SceneTagList sceneTags = ctl::parseSceneTags(m->scene.c_str(), sceneBuf, sizeof(sceneBuf));
                std::array<float, ctl::SceneTagList::kMaxTags> sceneChipWs{};
                for (int ti = 0; ti < sceneTags.count; ++ti) {
                    sceneChipWs[static_cast<size_t>(ti)] = ctl::metaChipWidth(sansFont, sceneTags.tags[ti], false, chipPadX);
                }
                const float recChipW = m->recommended ? ctl::recChipWidth(sansFont, tr(Key::CommonRecommended), chipPadX) : 0.0f;
                const float curChipW = showRemCurChip ? ctl::metaChipWidth(mediumFont, tr(Key::CommonCurrent), true, chipPadX) : 0.0f;

                const char* sizeStr = m->size.empty() ? "—" : m->size.c_str();
                const ImVec2 sizeSz = calcText(monoFont, monoFs, sizeStr);
                const bool showSize = (rowR.w >= dp(420.0f));

                char pctStr[16] = {};
                const bool isCancelling = isDl && snap.download_cancelling;
                if (isDl && !isCancelling) formatInto(pctStr, "{}%", std::clamp(snap.download_pct, 0, 100));
                const char* dlStatusStr = isCancelling ? tr(Key::ModelsCancelling) : pctStr;
                ImFont* dlStatusFont = isCancelling ? sansFont : monoFont;
                const ImVec2 pctSz = isDl ? calcText(dlStatusFont, monoFs, dlStatusStr) : ImVec2{};

                flex::Layout rfx(rowCtx);
                auto rCol = rfx.col({
                    .padding = flex::Edges::xy(spLg, 0.0f),
                });
                auto r = rCol.row({
                    .gap = spSm,
                    .align = flex::Align::Center,
                    .height = flex::Grow(1.0f),
                });
                const flex::Slot nameSlot = r.slot(flex::Shrink(textBasis(nameSz.x), 1.0f).min(dp(52.0f)),
                                                   flex::Fixed(nameSz.y));
                const flex::Slot scaleSlot = r.slot(flex::Fixed(scaleChipW), flex::Fixed(metaChipH));
                std::array<flex::Slot, ctl::SceneTagList::kMaxTags> sceneSlots{};
                for (int ti = 0; ti < ctl::SceneTagList::kMaxTags; ++ti) {
                    sceneSlots[static_cast<size_t>(ti)] = r.slot({
                        .width = flex::Fixed(sceneChipWs[static_cast<size_t>(ti)]),
                        .height = flex::Fixed(metaChipH),
                        .visible = ti < sceneTags.count,
                    });
                }
                const flex::Slot recSlot = r.slot({
                    .width = flex::Fixed(recChipW),
                    .height = flex::Fixed(metaChipH),
                    .visible = m->recommended,
                });
                const flex::Slot curSlot = r.slot({
                    .width = flex::Fixed(curChipW),
                    .height = flex::Fixed(metaChipH),
                    .visible = showRemCurChip,
                });
                r.spacer(1.0f);
                auto sizeBox = r.row({
                    .justify = flex::Justify::End,
                    .align = flex::Align::Center,
                    .width = flex::Fixed(sizeColW),
                    .height = flex::Fixed(sizeSz.y),
                    .visible = showSize,
                });
                const flex::Slot sizeSlot = sizeBox.slot(flex::Fixed(textBasis(sizeSz.x)), flex::Fixed(sizeSz.y));
                auto actBox = r.row({
                    .gap = dp(6.0f),
                    .justify = flex::Justify::End,
                    .align = flex::Align::Center,
                    .width = flex::Fixed(trailColW),
                    .height = flex::Fixed(kActionBox),
                });
                const float busySz = dp(8.0f);
                const flex::Slot busySlot = actBox.slot({
                    .width = flex::Fixed(busySz),
                    .height = flex::Fixed(busySz),
                    .visible = isDl,
                });
                const flex::Slot pctSlot = actBox.slot({
                    .width = flex::Fixed(textBasis(pctSz.x)),
                    .height = flex::Fixed(pctSz.y),
                    .visible = isDl,
                });
                const flex::Slot btnSlot = actBox.slot({
                    .width = flex::Fixed(kActionBox),
                    .height = flex::Fixed(kActionBox),
                    .visible = true,
                });
                const flex::Slot dlBarSlot = rCol.slot({
                    .width = flex::Auto(),
                    .height = flex::Fixed(dp(2.0f)),
                    .visible = isDl,
                });

                rfx.solve(rowR);
                const flex::Rect nameR = rfx.rect(nameSlot);
                const flex::Rect scaleR = rfx.rect(scaleSlot);
                std::array<flex::Rect, ctl::SceneTagList::kMaxTags> sceneRs{};
                for (int ti = 0; ti < sceneTags.count; ++ti) {
                    sceneRs[static_cast<size_t>(ti)] = rfx.rect(sceneSlots[static_cast<size_t>(ti)]);
                }
                const flex::Rect recR = rfx.rect(recSlot);
                const flex::Rect curR = rfx.rect(curSlot);
                const flex::Rect sizeR = rfx.rect(sizeSlot);
                const flex::Rect busyR = rfx.rect(busySlot);
                const flex::Rect pctR = rfx.rect(pctSlot);
                const flex::Rect btnR = rfx.rect(btnSlot);
                const flex::Rect dlBarR = rfx.rect(dlBarSlot);

                const bool inListClip = ctl::mouseIn(listClipMin, listClipMax);
                const bool rowHov = inListClip && ctl::mouseIn(rowR.p0(), rowR.p1());
                const bool overActBtn = (isDlBtn || isDl) && inListClip && ctl::mouseIn(btnR.p0(), btnR.p1());
                const bool canPick = !m->remote || isDl || snap.downloading.empty();
                const bool isKb = (flatIdx == kbCursor);

                const float rowHovT =
                    motion::hoverFactor(ImGui::GetID("##pk_row_hov"), (rowHov && !overActBtn && canPick) || isKb);

                const ImVec2 bg0 = snapPt(rowR.x + dp(6.0f), rowR.y + dp(1.0f));
                const ImVec2 bg1 = snapPt(rowR.right() - dp(6.0f), rowR.bottom() - dp(1.0f));
                if (isSel) {
                    const ImU32 fill = (rowHovT > 0.01f) ? motion::mix(t.panelBg, t.container, rowHovT) : t.panelBg;
                    const ImU32 border = (rowHovT > 0.01f) ? motion::mix(t.outline, t.outlineStrong, rowHovT) : t.outline;
                    mdl->AddRectFilled(bg0, bg1, fill, rMd);
                    mdl->AddRect(bg0, bg1, border, rMd, 0, hairlinePx());
                } else if (rowHovT > 0.01f) {
                    mdl->AddRectFilled(bg0, bg1, withAlpha(t.container, rowHovT), rMd);
                }

                ctl::hoverCursor(rowHov && !overActBtn && canPick);

                drawTextFit(mdl, mediumFont, bodyFs, nameR, t.ink, rowTitle, nameSz.x);
                if (nameShortened) {
                    ctl::tooltip(mdl, ImGui::GetID("##pk_name_tip"), nameR.p0(), nameR.p1(),
                                 m->name.c_str(), sansFont, inListClip && ctl::mouseIn(nameR.p0(), nameR.p1()), false);
                }
                ctl::metaChip(mdl, monoFont, scaleR.p0(), scaleBuf, 0, t.ink, t.tagBg, metaChipH, chipPadX);
                for (int ti = 0; ti < sceneTags.count; ++ti) {
                    ctl::metaChip(mdl, sansFont, sceneRs[static_cast<size_t>(ti)].p0(), sceneTags.tags[ti],
                                  0, t.body, t.tagBg, metaChipH, chipPadX);
                }
                if (m->recommended) {
                    ctl::recChip(mdl, sansFont, recR.p0(), tr(Key::CommonRecommended), metaChipH, chipPadX);
                }
                if (showRemCurChip) {
                    ctl::metaChip(mdl, mediumFont, curR.p0(), tr(Key::CommonCurrent), t.accent, t.accent, t.accentSoft,
                                  metaChipH, chipPadX);
                }

                if (showSize) {
                    drawTextCenteredY(mdl, monoFont, monoFs, sizeR.x, sizeR.y, sizeR.bottom(),
                                      t.mute, sizeStr);
                }

                bool dlClicked = false;
                if (isDl) {
                    const ImU32 dlCol = isCancelling ? t.mute : t.accent;
                    mdl->AddCircleFilled(snapPt(busyR.center()), dp(3.0f), dlCol);
                    drawTextCenteredY(mdl, dlStatusFont, monoFs, pctR.x, pctR.y, pctR.bottom(), dlCol, dlStatusStr);
                    const ImVec2 savedPos = io.MousePos;
                    if (!inListClip) io.MousePos = ImVec2(-1.0e6f, -1.0e6f);
                    dlClicked = ctl::iconAction(mdl, ImGui::GetID("##pk_cancel_dl"), btnR.p0(), kActionBox, "x",
                                                tr(isCancelling ? Key::ModelsCancelling : Key::ModelsCancelDownload),
                                                sansFont, dp(12.5f), kActionBox * 0.5f, !isCancelling, false, true);
                    if (dlClicked) {
                        app.cancelModelDownload();
                    }
                    if (!inListClip) io.MousePos = savedPos;
                    ctl::progressBar(mdl, ImGui::GetID("##pk_dl_bar"), dlBarR.p0(), dlBarR.w,
                                     std::clamp(static_cast<float>(snap.download_pct) / 100.0f, 0.0f, 1.0f),
                                     dlBarR.h);
                } else if (isDlBtn) {
                    const bool canDl = snap.downloading.empty();
                    const ImVec2 savedPos = io.MousePos;
                    if (!inListClip) io.MousePos = ImVec2(-1.0e6f, -1.0e6f);
                    dlClicked = ctl::iconAction(mdl, ImGui::GetID("##pk_dl"), btnR.p0(), kActionBox,
                                                "download", tr(Key::ModelsDownload), sansFont, dp(15.0f),
                                                rMd, canDl, false);
                    if (!canDl && inListClip) {
                        ctl::tooltip(mdl, ImGui::GetID("##pk_dl_busy_tip"), btnR.p0(), btnR.p1(),
                                     tr(Key::ModelsBusyDownloadingTip), sansFont, ctl::mouseIn(btnR.p0(), btnR.p1()), false);
                    }
                    if (dlClicked) {
                        app.downloadModel(m->name);
                    }
                    if (!inListClip) io.MousePos = savedPos;
                } else if (isSel) {
                    drawIcon(mdl, "check", snapPt(btnR.center()), dp(16.0f), t.accent, dp(1.85f));
                }

                if (interactive && rowHov && !dlClicked && !overActBtn && canPick &&
                    ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    pickModelRow(*m);
                }

                ImGui::PopID();
                ImGui::PopID();
            }
        }
    }
    if (maxScroll > 0.0f) {
        const ImU32 fadeOpaque = t.surface;
        const ImU32 fadeClear = withAlpha(t.surface, 0.0f);
        const float fadeH = std::min(dp(14.0f), listR.h * 0.15f);
        if (fadeH > 1.0f) {
            if (state.scroll > 1.0f) {
                mdl->AddRectFilledMultiColor(
                    snapPt(listClipMin.x, listClipMin.y),
                    snapPt(listClipMax.x, listClipMin.y + fadeH),
                    fadeOpaque, fadeOpaque, fadeClear, fadeClear);
            }
            if (state.scroll < maxScroll - 1.0f) {
                mdl->AddRectFilledMultiColor(
                    snapPt(listClipMin.x, listClipMax.y - fadeH),
                    snapPt(listClipMax.x, listClipMax.y),
                    fadeClear, fadeClear, fadeOpaque, fadeOpaque);
            }
        }
    }
    mdl->PopClipRect();

    ctl::scrollThumb(mdl, ImGui::GetID("wb.picker_thumb"), listR.p0(), listR.p1(), state.scroll, state.scrollTarget, listContentH);

    // ── Bottom footer (t.panelBg, 1px t.outline top border, inset from outer border) ──
    mdl->AddRectFilled(
        snapPt(footR.x + frameInset, footR.y),
        snapPt(footR.right() - frameInset, footR.bottom() - frameInset),
        t.panelBg, std::max(0.0f, rLg - frameInset), ImDrawFlags_RoundCornersBottom);
    ctl::hHairline(mdl, footR.x + frameInset, footR.right() - frameInset, footR.y, t.outline);

    if (ctl::quietButton(mdl, ImGui::GetID("##picker_manage_models"), manageLabel, mediumFont,
                         mngR.p0(), mngR.p1(), nullptr, interactive, false, smallFs)) {
        ui.showModelPicker = false;
        ui.activeTab = 1;
    }
    } // if (revealT > 0.01f)

    if (revealT > 0.01f && revealT < 0.999f) {
        mdl->AddRectFilled(curP0, curP1, withAlpha(t.surface, 1.0f - revealT), curRadius);
    }
    if (clampedT < 0.58f && !snap.model.empty()) {
        const float ghostA = std::clamp(1.0f - clampedT / 0.58f, 0.0f, 1.0f);
        const char* activeLabel = snap.model.c_str();
        for (const auto* m : flatItems) {
            if (m && m->name == snap.model) {
                activeLabel = m->short_name.empty() ? m->name.c_str() : m->short_name.c_str();
                break;
            }
        }
        drawTextCenteredY(mdl, mediumFont, bodyFs,
                          curP0.x + dp(12.0f), curP0.y + dp(10.0f), curP0.y + dp(34.0f),
                          withAlpha(t.ink, ghostA), activeLabel);
    }
    mdl->PopClipRect();

    // Outer 1px frame drawn last so scrolled content and footer never clip the
    // border. The stroke path is inset by the hairline width (ImGui centers
    // strokes on the path), so the outer half-pixel never pokes past the
    // dialog's rounded silhouette onto the scrim — matching the footer inset.
    const float frameInsetFinal = hairlinePx();
    mdl->AddRect(snapPt(curP0.x + frameInsetFinal, curP0.y + frameInsetFinal),
                 snapPt(curP1.x - frameInsetFinal, curP1.y - frameInsetFinal),
                 t.outline, std::max(0.0f, curRadius - frameInsetFinal), 0, frameInsetFinal);

    // Scrim click or Esc closes modal (the close button advertises "Close (Esc)")
    if (interactive && ctl::modalDismiss(ImGui::GetID("wb.model_picker"), dlgRect.p0(), dlgRect.p1(),
                                         {.onEscape = true, .onClickOutside = true})) {
        ui.showModelPicker = false;
    }

    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace wb
} // namespace upix::views::detail
