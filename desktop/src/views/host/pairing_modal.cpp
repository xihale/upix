// views/host/pairing_modal.cpp — incoming device pairing approval modal laid out via flex::Layout.
#include "views/host/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>

namespace upix::views {
namespace {

struct PairingModalSlots {
    upix::ui::flex::Container modal;
    upix::ui::flex::Slot icon;
    upix::ui::flex::Slot heading;
    upix::ui::flex::Slot device;
    upix::ui::flex::Slot pairTag;
    upix::ui::flex::Slot body;
    std::array<upix::ui::flex::Slot, 4> pills;
    upix::ui::flex::Slot deny;
    upix::ui::flex::Slot allow;
};

} // namespace

void renderPairingModal(ImDrawList* /*dl*/, ImVec2 winSize, UiViewState& ui,
                        upix::gui::AppState& app, const upix::gui::Snapshot& snap) {
    if (snap.host.pending_device.empty()) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansMed = ui.fontSansMedium ? ui.fontSansMedium : ui.fontSans;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(winSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##pairing_modal_layer", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
    ImDrawList* mdl = ImGui::GetWindowDrawList();

    // Smooth spring reveal when modal opens.
    const float enterT = std::clamp(
        motion::springTo(ImGui::GetID("host.pairing_modal_enter"), 1.0f, motion::fitted(165.0f, 0.88f), 0.0f),
        0.0f, 1.0f);

    // Scrim using t.scrim and t.scrimAlpha.
    mdl->AddRectFilled(ImVec2(0.0f, 0.0f), winSize, withAlpha(t.scrim, t.scrimAlpha * enterT));

    // Esc before layout: a dismissed frame draws scrim only, no dialog pixels.
    if (ctl::modalDismiss(ImGui::GetID("host.pairing_modal"), {.onEscape = true})) {
        app.hostDecide(false);
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
        app.hostDecide(true);
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);
    const float rSm = dp(geist::radius::SM);
    const float spSm = dp(geist::space::SM);
    const float spMd = dp(geist::space::MD);
    const float spLg = dp(geist::space::LG);
    const float spXxl = dp(geist::space::XXL);

    const float kMarginX = dp(16.0f);
    const float kMarginY = dp(16.0f);
    const float mw = std::min(dp(432.0f), std::max(dp(280.0f), winSize.x - kMarginX * 2.0f));

    using upix::i18n::Key;
    using upix::i18n::tr;
    const char* heading = tr(Key::HostPairHeading);
    const char* body = tr(Key::HostPairBody);
    const char* pairTag = "PAIR";
    const char* denyLabel = tr(Key::HostPairDeny);
    const char* allowLabel = tr(Key::HostPairAllow);
    const auto groups = host_detail::fpGroups(snap.host.pending_fp);

    const ImVec2 hsz = calcText(sansMed, bodyFs, heading);
    const ImVec2 dsz = calcText(ui.fontMono, monoFs, snap.host.pending_device.c_str());
    const float tagW = ctl::metaChipWidth(ui.fontMono, pairTag, false, dp(6.0f));
    const float grid4 = dp(4.0f);
    const float denyW = std::max(
        dp(88.0f), std::ceil((calcText(sansMed, bodyFs, denyLabel).x + spLg * 2.0f) / grid4) * grid4);
    const float allowW = host_detail::ctaWidth(sansMed, allowLabel, true);
    const float btnH = std::max(dp(40.0f), std::ceil(calcText(sansMed, bodyFs, allowLabel).y) + dp(18.0f));

    auto measureWrapped = [](ImFont* font, float fontPx, const char* text) {
        return [=](float availW, float /*availH*/) -> flex::IntrinsicSize {
            if (!text || !text[0]) return {0.0f, 0.0f};
            if (!font) return {0.0f, fontPx};
            const float wrapW = flex::detail::isDefinite(availW) ? std::max(1.0f, availW) : FLT_MAX;
            const ImVec2 sz = font->CalcTextSizeA(fontPx, FLT_MAX, wrapW, text);
            return {std::min(wrapW, std::ceil(sz.x) + dp(2.0f)), std::ceil(sz.y) + dp(1.0f)};
        };
    };

    static flex::Context modalCtx;
    flex::Layout fx(modalCtx);
    auto overlay = fx.col({
        .padding = flex::Edges::xy(kMarginX, kMarginY),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(winSize.x),
        .height = flex::Fixed(winSize.y),
    });

    PairingModalSlots s;
    s.modal = overlay.col({
        .padding = flex::Edges::xy(spXxl, spXxl),
        .gap = spLg,
        .align = flex::Align::Stretch,
        .width = flex::Fixed(mw),
        .height = flex::Auto(),
    });

    auto hdr = s.modal.row({
        .gap = spMd,
        .align = flex::Align::Center,
    });
    const float iconBox = dp(38.0f);
    s.icon = hdr.slot(flex::Fixed(iconBox), flex::Fixed(iconBox));
    auto titleCol = hdr.col({
        .gap = dp(3.0f),
        .width = flex::Grow(1.0f, dp(40.0f)).min(dp(40.0f)),
    });
    s.heading = titleCol.slot(flex::Grow(1.0f), flex::Fixed(hsz.y));
    s.device = titleCol.slot(flex::Grow(1.0f), flex::Fixed(dsz.y));
    s.pairTag = hdr.slot(flex::Fixed(tagW), flex::Fixed(dp(ctl::geom::META_CHIP_H)), flex::AlignSelf::Start);

    s.body = s.modal.measured(measureWrapped(ui.fontSans, smallFs, body),
                              flex::Grow(1.0f), flex::Auto());

    // Single clean row of 4 borderless fingerprint pills (no nested box).
    auto pillsRow = s.modal.row({
        .padding = flex::Edges::xy(0.0f, dp(geist::space::XS)),
        .gap = spSm,
        .rowGap = spSm,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
    });
    const float pillH = std::max(dp(32.0f), std::ceil(calcText(ui.fontMono, bodyFs, "0000").y) + dp(12.0f));
    for (size_t i = 0; i < 4; ++i) {
        const float pw = std::max(dp(64.0f), std::ceil(calcText(ui.fontMono, bodyFs, groups[i].c_str()).x) + dp(24.0f));
        s.pills[i] = pillsRow.slot(flex::Fixed(pw), flex::Fixed(pillH));
    }

    auto btnRow = s.modal.row({
        .gap = spSm,
        .rowGap = spSm,
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
    });
    s.deny = btnRow.slot(flex::Fixed(denyW), flex::Fixed(btnH));
    s.allow = btnRow.slot(flex::Fixed(allowW), flex::Fixed(btnH));

    const float slideY = motion::reduceMotion() ? 0.0f : snapPx((1.0f - enterT) * dp(12.0f));
    fx.solve(flex::Rect{0.0f, slideY, winSize.x, winSize.y});
    const flex::Rect modalRect = s.modal.rect();

    if (ctl::modalDismiss(ImGui::GetID("host.pairing_modal"), modalRect.p0(), modalRect.p1(),
                          {.onReleaseOutside = true})) {
        app.hostDecide(false);
        ImGui::End();
        ImGui::PopStyleVar(2);
        return;
    }

    // Single Finish::Menu modal (radius 12dp LG, 1px t.outlineInput border, no double-nested card).
    const float modalScale = motion::reduceMotion() ? 1.0f : (0.94f + 0.06f * enterT);
    ImVec2 animP0, animP1;
    ctl::detail::scaled(modalRect.p0(), modalRect.p1(), modalScale, animP0, animP1);
    ctl::finish(mdl, animP0, animP1, ctl::Finish::Menu, rLg, false);
    mdl->PushClipRect(animP0, animP1, true);

    const flex::Rect iconR = fx.rect(s.icon);
    mdl->AddRectFilled(iconR.p0(), iconR.p1(), t.accentSoft, rMd);
    drawIcon(mdl, "smartphone", iconR.center(), dp(16.0f), t.accent, dp(1.6f));

    const flex::Rect hdrR = fx.rect(s.heading);
    ellipsisText(mdl, sansMed, bodyFs, hdrR.p0(), hdrR.w, t.ink, heading);
    const flex::Rect devR = fx.rect(s.device);
    ellipsisText(mdl, ui.fontMono, monoFs, devR.p0(), devR.w, t.body,
                 snap.host.pending_device.c_str());

    ctl::metaChip(mdl, ui.fontMono, fx.p0(s.pairTag), pairTag, 0, t.mute, t.tagBg);

    const flex::Rect bodyR = fx.rect(s.body);
    if (ui.fontSans) {
        const float fs = snapFontPx(smallFs);
        mdl->AddText(ui.fontSans, fs, snapTextPt(ui.fontSans, fs, bodyR.p0()), t.mute, body, nullptr,
                     std::max(1.0f, bodyR.w));
    }

    for (size_t i = 0; i < 4; ++i) {
        const flex::Rect pr = fx.rect(s.pills[i]);
        mdl->AddRectFilled(pr.p0(), pr.p1(), t.tagBg, rSm);
        drawTextCentered(mdl, ui.fontMono, bodyFs, pr.p0(), pr.p1(), t.ink, groups[i].c_str());
    }

    if (ctl::secondaryButton(mdl, ImGui::GetID("pair.deny"), denyLabel, sansMed,
                             fx.p0(s.deny), fx.p1(s.deny), nullptr, true, false)) {
        app.hostDecide(false);
    }
    if (ctl::primaryCta(mdl, ImGui::GetID("pair.allow"), allowLabel, sansMed,
                        fx.p0(s.allow), fx.p1(s.allow), true, "check")) {
        app.hostDecide(true);
    }

    const float contentReveal = motion::reduceMotion()
        ? 1.0f
        : std::clamp((enterT - 0.30f) / 0.70f, 0.0f, 1.0f);
    if (contentReveal < 0.99f) {
        mdl->AddRectFilled(animP0, animP1, withAlpha(t.popupBg, 1.0f - contentReveal), rLg);
    }
    mdl->PopClipRect();
    mdl->AddRect(animP0, animP1, withAlpha(t.outlineInput, enterT), rLg, 0, hairlinePx());

    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace upix::views
