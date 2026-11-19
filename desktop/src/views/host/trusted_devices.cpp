// views/host/trusted_devices.cpp — Trusted Devices flex section builder and renderer.
#include "views/host/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace upix::views::host_detail {

TrustedSlots buildTrustedDevices(upix::ui::flex::Container& page, float colW,
                                   const upix::gui::Snapshot& snap,
                                   ImFont* sansMed, ImFont* sans, ImFont* mono) {
    using namespace upix::ui;
    TrustedSlots s;
    const size_t nDev = snap.host.trusted_devices.size();
    s.countStr = std::to_string(nDev);
    s.clearId = ImGui::GetID("host.clear_trusted");
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float spSm = dp(geist::space::SM);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);

    using upix::i18n::Key;
    using upix::i18n::tr;
    const char* clrLabel = tr(Key::CommonClear);
    const char* clrConfirm = tr(Key::CommonConfirmClearQ);
    const char* activeClrLabel = ctl::isConfirmArmed(s.clearId) ? clrConfirm : clrLabel;
    const ImVec2 clrSz = calcText(sansMed, smallFs, activeClrLabel);
    const float cw = std::ceil(clrSz.x) + dp(20.0f);
    const float ch = std::max(dp(30.0f), std::ceil(clrSz.y) + dp(12.0f));

    const ImVec2 titleSz = calcText(sansMed, smallFs, tr(Key::HostTrustedTitle));
    const ImVec2 countSz = calcText(mono, monoFs, s.countStr.c_str());
    const ImVec2 dashSz = calcText(sans, smallFs, "—");
    const ImVec2 hintSz = calcText(sans, smallFs, tr(Key::HostNoTrustedHint));
    const float headH = std::max(dp(36.0f), std::ceil(std::max(titleSz.y, countSz.y)) + dp(14.0f));

    auto sec = page.col({.width = flex::Grow(1.0f)});
    auto head = sec.row({
        .gap = spSm,
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Fixed(headH),
    });
    s.title = head.slot(flex::Fixed(std::ceil(titleSz.x) + dp(4.0f)), flex::Fixed(titleSz.y));
    s.count = head.slot(flex::Fixed(std::ceil(countSz.x) + dp(2.0f)), flex::Fixed(countSz.y));
    if (nDev == 0) {
        const bool showHint = (colW >= dp(360.0f));
        s.emptyDash = head.slot(flex::Fixed(std::ceil(dashSz.x) + dp(2.0f)), flex::Fixed(dashSz.y),
                                flex::AlignSelf::Center, {}, showHint);
        s.emptyHint = head.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(hintSz.y),
                                flex::AlignSelf::Center, {}, showHint);
    } else {
        head.spacer(1.0f);
    }
    s.clear = head.slot(flex::Fixed(cw), flex::Fixed(ch), flex::AlignSelf::Center, {}, nDev > 0);
    s.headDiv = sec.slot(flex::Grow(1.0f), flex::Fixed(hairlinePx()));

    if (nDev == 0) {
        return s;
    }

    const float badgeW = ctl::metaChipWidth(sans, tr(Key::HostTrustedBadge), false, dp(6.0f));
    const float btnBox = dp(30.0f);
    const float dotSz = dp(8.0f);
    const float rowH = std::max(dp(46.0f), std::ceil(calcText(sansMed, bodyFs, "Ag").y) + dp(20.0f));
    s.rows.reserve(nDev);

    for (size_t i = 0; i < nDev; ++i) {
        const auto& d = snap.host.trusted_devices[i];
        TrustedRowSlots rs;
        rs.fpText = dottedFp(d.fingerprint);
        const ImVec2 fpSz = calcText(mono, monoFs, rs.fpText.c_str());
        const ImVec2 nameSz = calcText(sansMed, bodyFs, d.name.c_str());
        const float fpSlotW = std::ceil(fpSz.x) + dp(2.0f);
        const float minRowForFp = dotSz + dp(40.0f) + badgeW + fpSlotW + btnBox + spSm * 4.0f;
        const bool showFp = (colW >= minRowForFp);

        rs.row = sec.row({
            .gap = dp(10.0f),
            .align = flex::Align::Center,
            .width = flex::Grow(1.0f),
            .height = flex::Fixed(rowH),
        });
        rs.dot = rs.row.slot(flex::Fixed(dotSz), flex::Fixed(dotSz));
        rs.name = rs.row.slot(flex::Shrink(std::ceil(nameSz.x) + dp(2.0f), 1.0f).min(dp(40.0f)),
                              flex::Fixed(nameSz.y));
        rs.badge = rs.row.slot(flex::Fixed(badgeW), flex::Fixed(metaChipH));
        rs.row.spacer(1.0f);
        rs.fp = rs.row.slot(flex::Fixed(fpSlotW), flex::Fixed(fpSz.y),
                            flex::AlignSelf::Center, {}, showFp);
        rs.del = rs.row.slot(flex::Fixed(btnBox), flex::Fixed(btnBox));

        if (i + 1 < nDev) {
            rs.div = sec.slot(flex::Grow(1.0f), flex::Fixed(hairlinePx()));
        }
        s.rows.push_back(std::move(rs));
    }
    return s;
}

void drawTrustedDevices(ImDrawList* dl, const upix::ui::flex::Layout& fx, const TrustedSlots& s,
                        const UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                        ImFont* sansMed, ImFont* sans, ImFont* mono,
                        float rowOutset, bool modal) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float rMd = dp(geist::radius::MD);

    using upix::i18n::Key;
    using upix::i18n::tr;
    const flex::Rect trR = fx.rect(s.title);
    const flex::Rect cr = fx.rect(s.count);
    drawTextCenteredY(dl, sansMed, smallFs, trR.x, trR.y, trR.bottom(), t.mute, tr(Key::HostTrustedTitle));
    drawTextCenteredY(dl, mono, monoFs, cr.x, cr.y, cr.bottom(), t.mute, s.countStr.c_str());

    const size_t nDev = snap.host.trusted_devices.size();
    if (nDev == 0) {
        if (fx.isVisible(s.emptyDash)) {
            const flex::Rect dr = fx.rect(s.emptyDash);
            drawTextCenteredY(dl, sans, smallFs, dr.x, dr.y, dr.bottom(), t.faint, "—");
        }
        if (fx.isVisible(s.emptyHint)) {
            const flex::Rect hr = fx.rect(s.emptyHint);
            ellipsisTextCentered(dl, sans, smallFs, hr.x, hr.y, hr.bottom(), hr.w,
                                 t.mute, tr(Key::HostNoTrustedHint));
        }
    }

    if (fx.isVisible(s.clear)) {
        if (ctl::confirmButton(dl, s.clearId, tr(Key::CommonClear), tr(Key::CommonConfirmClearQ),
                               sansMed, fx.p0(s.clear), fx.p1(s.clear),
                               !modal && !ui.showIpPicker)) {
            app.clearTrustedDevices();
        }
    }
    const flex::Rect hd = fx.rect(s.headDiv);
    ctl::hairlineRule(dl, hd.x, hd.right(), hd.y);

    if (nDev == 0) {
        return;
    }

    for (size_t i = 0; i < nDev; ++i) {
        const auto& d = snap.host.trusted_devices[i];
        const TrustedRowSlots& rs = s.rows[i];
        const flex::Rect rr = rs.row.rect();

        const bool rowHov = !modal && !ui.showIpPicker && ctl::mouseIn(rr.p0(), rr.p1());
        const float rowHovT = motion::hoverFactor(
            ctl::detail::salt(ImGui::GetID("host.dev_row"), static_cast<int>(i)), rowHov);
        if (rowHovT > 0.005f) {
            dl->AddRectFilled(snapPt(rr.x - rowOutset, rr.y),
                              snapPt(rr.right() + rowOutset, rr.bottom()),
                              upix::ui::withAlpha(t.container, rowHovT), rMd);
        }

        dl->AddCircleFilled(snapPt(fx.rect(rs.dot).center()), dp(3.0f), d.online ? t.accent : t.mute);

        const flex::Rect nr = fx.rect(rs.name);
        ellipsisTextCentered(dl, sansMed, bodyFs, nr.x, nr.y, nr.bottom(), nr.w, t.ink, d.name.c_str());

        ctl::metaChip(dl, sans, fx.p0(rs.badge), tr(Key::HostTrustedBadge), 0, t.body, t.tagBg);

        if (fx.isVisible(rs.fp)) {
            const flex::Rect fpr = fx.rect(rs.fp);
            drawTextCenteredY(dl, mono, monoFs, fpr.x, fpr.y, fpr.bottom(), t.mute, rs.fpText.c_str());
        }

        ImGui::PushID(static_cast<int>(i));
        if (ctl::confirmButton(dl, ImGui::GetID("host.untrust"), nullptr, tr(Key::CommonConfirmQ), sansMed,
                               fx.p0(rs.del), fx.p1(rs.del),
                               !modal && !ui.showIpPicker, "trash", tr(Key::HostRemoveDevice), dp(13.5f))) {
            app.removeTrustedDevice(d.fingerprint);
        }
        ImGui::PopID();

        if (rs.div.valid()) {
            const flex::Rect rd = fx.rect(rs.div);
            ctl::hairlineRule(dl, rd.x, rd.right(), rd.y);
        }
    }
}

} // namespace upix::views::host_detail
