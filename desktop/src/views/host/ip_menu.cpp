// views/host/ip_menu.cpp — floating host IP selector popup laid out via flex::Layout.
#include "views/host/internal.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace upix::views::host_detail {

void drawIpMenuPopup(UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                     ImVec2 trig0, ImVec2 trig1, ImVec2 winSize) {
    using namespace upix::ui;
    const bool wantOpen = ui.showIpPicker && !snap.host.ips.empty();
    const float popT = motion::springTo(
        ImGui::GetID("host.ip_menu_anim"),
        wantOpen ? 1.0f : 0.0f,
        wantOpen ? motion::fitted(135.0f, 0.88f) : motion::fitted(95.0f, 0.96f),
        0.0f);
    if (!wantOpen && (motion::reduceMotion() || popT <= 0.01f || snap.host.ips.empty())) return;

    if (wantOpen && ctl::modalDismiss(ImGui::GetID("host.ip_menu"), {.onEscape = true})) {
        ui.showIpPicker = false;
        return;
    }

    struct IpRowSlots {
        flex::Container row;
        flex::Slot ip;
        flex::Slot kind;
        flex::Slot check;
    };

    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const float monoFs = dp(geist::type::MONO);
    const float metaChipH = dp(ctl::geom::META_CHIP_H);
    const float rMd = dp(geist::radius::MD);
    const float pad = dp(4.0f);
    const float monoH = std::ceil(calcText(ui.fontMono, monoFs, "0").y);
    const float rowH = std::max(dp(34.0f), std::max(monoH, metaChipH) + dp(10.0f));
    const float gap = dp(2.0f);
    const size_t count = snap.host.ips.size();
    const float menuW = std::min(std::max(trig1.x - trig0.x, dp(220.0f)), std::max(dp(180.0f), winSize.x - dp(16.0f)));

    static flex::Context menuCtx;
    flex::Layout menuFx(menuCtx);
    auto menuCol = menuFx.col({
        .padding = flex::Edges::all(pad),
        .gap = gap,
        .align = flex::Align::Stretch,
        .width = flex::Fixed(menuW),
    });

    std::vector<IpRowSlots> rows;
    rows.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const std::string& ip = snap.host.ips[i];
        const char* kind = ipKind(ip);
        const float kindW = kind[0] ? ctl::metaChipWidth(ui.fontMono, kind, false, dp(6.0f)) : 0.0f;
        const ImVec2 ipSz = calcText(ui.fontMono, monoFs, ip.c_str());

        auto r = menuCol.row({
            .padding = flex::Edges::xy(dp(8.0f), 0.0f),
            .gap = dp(8.0f),
            .align = flex::Align::Center,
            .width = flex::Grow(1.0f),
            .height = flex::Fixed(rowH),
        });
        const flex::Slot ipSlot = r.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(ipSz.y), flex::AlignSelf::Center);
        const flex::Slot kindSlot = r.slot(flex::Fixed(kindW), flex::Fixed(metaChipH),
                                           flex::AlignSelf::Center, {}, kind[0] != '\0');
        const flex::Slot checkSlot = r.slot(flex::Fixed(dp(14.0f)), flex::Fixed(dp(14.0f)), flex::AlignSelf::Center);
        rows.push_back({r, ipSlot, kindSlot, checkSlot});
    }

    const flex::Rect measured = menuFx.solveWidth(ImVec2(0.0f, 0.0f), menuW);
    const float menuH = measured.h;

    const float margin8 = dp(8.0f);
    const float margin12 = dp(12.0f);
    const float trigGap = dp(6.0f);
    const float mx0 = std::clamp(trig1.x - menuW, margin8, std::max(margin8, winSize.x - menuW - margin8));
    float my0 = trig1.y + trigGap;
    bool openBelow = true;
    if (my0 + menuH > winSize.y - margin12 && trig0.y - trigGap - menuH >= dp(kTopbarH) + margin12) {
        my0 = trig0.y - trigGap - menuH;
        openBelow = false;
    }

    const flex::Rect menuRect = menuFx.solveWidth(snapPt(mx0, my0), menuW);
    const ImVec2 m0 = menuRect.p0();
    const ImVec2 m1 = menuRect.p1();

    // Click outside both the menu and the trigger that opened it closes the menu;
    // the trigger's own click stays free for its toggle handler.
    if (wantOpen && ctl::modalDismiss(ImGui::GetID("host.ip_menu"), m0, m1,
                                      {.onClickOutside = true, .exclude0 = trig0, .exclude1 = trig1})) {
        ui.showIpPicker = false;
        return;
    }

    const float clT = motion::reduceMotion() ? 1.0f : std::clamp(popT, 0.0f, 1.0f);
    const float alpha = motion::reduceMotion() ? 1.0f : std::clamp(popT * 1.4f, 0.0f, 1.0f);
    ImVec2 curM0, curM1;
    motion::unfurlPopupRect(m0, m1, popT, openBelow, true, curM0, curM1);
    curM0 = snapPt(curM0);
    curM1 = snapPt(curM1);
    (void)clT;

    const float rPopup = dp(8.0f);
    const ImU32 menuBorder = dark ? t.outlineStrong : t.outlineInput;
    if (wantOpen) {
        ctl::finish(fg, curM0, curM1, ctl::Finish::Menu, rPopup, false);
        fg->AddRect(curM0, curM1, menuBorder, rPopup, 0, hairlinePx());
    } else {
        fg->AddRectFilled(curM0, curM1, withAlpha(t.popupBg, alpha * 0.96f), rPopup);
        fg->AddRect(curM0, curM1, withAlpha(menuBorder, alpha), rPopup, 0, hairlinePx());
    }
    fg->PushClipRect(curM0, curM1, true);

    int hoveredIdx = -1;
    for (size_t i = 0; i < count; ++i) {
        const flex::Rect rr = rows[i].row.rect();
        if (wantOpen && ctl::mouseIn(rr.p0(), rr.p1())) {
            hoveredIdx = static_cast<int>(i);
            break;
        }
    }
    const int pillIdx = (hoveredIdx >= 0) ? hoveredIdx : std::max(0, snap.host.selected_ip_idx);
    const float targetRelY = pad + (rowH + gap) * static_cast<float>(pillIdx);
    const float relY = snapPx(ctl::selectionSpring(ImGui::GetID("host.ip_pill_y"), targetRelY, 170.0f));
    if (wantOpen && hoveredIdx >= 0 && hoveredIdx != snap.host.selected_ip_idx &&
        hoveredIdx < static_cast<int>(count)) {
        const flex::Rect refR = rows[0].row.rect();
        const ImVec2 pr0 = snapPt(refR.x, m0.y + relY);
        const ImVec2 pr1 = snapPt(refR.right(), pr0.y + rowH);
        ctl::hoverWashAlpha(fg, pr0, pr1, rMd, alpha, dark ? 0.06f : 0.045f);
    }

    for (size_t i = 0; i < count; ++i) {
        const std::string& ip = snap.host.ips[i];
        const bool isSel = (static_cast<int>(i) == snap.host.selected_ip_idx);
        const IpRowSlots& rs = rows[i];
        const flex::Rect rr = rs.row.rect();

        const bool hov = wantOpen && ctl::mouseIn(rr.p0(), rr.p1());
        const float hovT = motion::hoverFactor(
            ctl::detail::salt(ImGui::GetID("host.ip_item"), static_cast<int>(i)), hov);
        if (wantOpen) ctl::hoverCursor(hov);

        if (isSel) {
            const ImU32 selRest = dark ? motion::mix(t.high, t.highest, 0.35f) : t.container;
            const ImU32 selHov = dark ? t.highest : t.high;
            fg->AddRectFilled(rr.p0(), rr.p1(), withAlpha(motion::mix(selRest, selHov, hovT), alpha), rMd);
        }

        const flex::Rect ir = menuFx.rect(rs.ip);
        ellipsisTextCentered(fg, ui.fontMono, monoFs, ir.x, rr.y, rr.bottom(), ir.w,
                             withAlpha(isSel ? t.ink : motion::mix(t.body, t.ink, hovT), alpha), ip.c_str());

        if (menuFx.isVisible(rs.kind)) {
            const ImU32 tagFill = withAlpha(t.ink, isSel ? (dark ? 0.08f : 0.06f) : (dark ? 0.05f : 0.04f));
            const ImU32 tagFg = isSel ? t.body : motion::mix(t.mute, t.body, hovT);
            ctl::metaChip(fg, ui.fontMono, menuFx.p0(rs.kind), ipKind(ip), 0,
                          withAlpha(tagFg, alpha), withAlpha(tagFill, alpha),
                          metaChipH, dp(6.0f));
        }

        if (isSel) {
            drawIcon(fg, "check", menuFx.rect(rs.check).center(), dp(12.0f), withAlpha(t.accent, alpha), dp(1.8f));
        }

        if (wantOpen && hov && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            app.selectHostIp(static_cast<int>(i));
            ui.showIpPicker = false;
            break;
        }
    }
    fg->PopClipRect();
}

} // namespace upix::views::host_detail
