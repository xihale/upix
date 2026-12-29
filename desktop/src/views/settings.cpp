// views/settings.cpp — Settings page shell & shared row/card helpers.
// Section implementations live under views/settings/{engine,encoding,appearance,diagnostics,about}.cpp.
#include "views/settings/internal.hpp"

#include <algorithm>
#include <cmath>

namespace upix::views {
namespace {

float gScroll = 0.0f;
float gScrollTarget = 0.0f;
float gContentH = 0.0f;
detail::settings::DiagViewState gDiagState;

} // namespace

namespace detail::settings {

ImU32 settingsPageBg() {
    using namespace upix::ui;
    return geist::tokens().bg;
}

ImU32 settingsCardBg() {
    using namespace upix::ui;
    return geist::tokens().surface;
}

ImFont* subFontFor(const UiViewState& ui, ImFont* fallback) {
    return ui.fontSans ? ui.fontSans : fallback;
}

TitleSubSlots addTitleSubCol(upix::ui::flex::Container& parent, ImFont* titleFont, ImFont* subFont,
                             const char* title, const char* sub,
                             upix::ui::flex::Len widthSpec) {
    using namespace upix::ui;
    const ImVec2 tsz = calcText(titleFont, dp(geist::type::BODY), title ? title : "");
    const bool hasSub = sub && sub[0] != '\0';
    const ImVec2 ssz = hasSub ? calcText(subFont, dp(ctl::geom::ROW_SUB), sub) : ImVec2(0.0f, 0.0f);
    auto c = parent.col({.gap = dp(2.0f), .width = widthSpec, .height = flex::Auto()});
    auto tSlot = c.slot(flex::Grow(1.0f), flex::Fixed(tsz.y));
    flex::Slot sSlot;
    if (hasSub) {
        sSlot = c.slot(flex::Grow(1.0f), flex::Fixed(ssz.y));
    }
    return {c, tSlot, sSlot};
}

void drawTitleSub(ImDrawList* dl, ImFont* titleFont, ImFont* subFont, const upix::ui::flex::Layout& fx,
                  const TitleSubSlots& slots, const char* title, const char* sub, bool enabled) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ellipsisText(dl, titleFont, dp(geist::type::BODY), fx.p0(slots.title), fx.size(slots.title).x,
                 enabled ? t.ink : t.mute, title ? title : "");
    if (slots.sub.valid() && sub && sub[0] != '\0') {
        ellipsisText(dl, subFont, dp(ctl::geom::ROW_SUB), fx.p0(slots.sub), fx.size(slots.sub).x,
                     enabled ? t.mute : t.faint, sub);
    }
}

ControlRowSlots addControlRow(upix::ui::flex::Container& list, ImFont* titleFont, ImFont* subFont,
                              const char* title, const char* sub,
                              upix::ui::flex::Len ctrlW, upix::ui::flex::Len ctrlH,
                              bool visible, bool enabled) {
    using namespace upix::ui;
    auto r = list.row({
        .padding = flex::Edges::xy(0.0f, dp(kRowPadY)),
        .gap = dp(ctl::geom::ROW_GAP),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Auto().min(dp(kRowMinH)),
        .visible = visible,
    });
    auto text = addTitleSubCol(r, titleFont, subFont, title, sub);
    auto ctrl = r.slot(ctrlW, ctrlH, flex::AlignSelf::Center);
    return {r, text, ctrl, enabled};
}

SectionSlots addSection(upix::ui::flex::Container& page, ImFont* headFont, const char* label) {
    using namespace upix::ui;
    const float secTitlePx = dp(kSectionTitlePx);
    auto card = page.col({
        .padding = flex::Edges::only(dp(kCardPadX), dp(kCardPadTop), dp(kCardPadX), dp(kCardPadBottom)),
        .gap = dp(kHeaderGap),
        .width = flex::Grow(1.0f),
        .height = flex::Auto(),
    });
    const ImVec2 hsz = calcText(headFont, secTitlePx, label ? label : "");
    auto hdr = card.slot(flex::Grow(1.0f), flex::Fixed(std::max(hsz.y, secTitlePx)));
    auto list = card.col({.width = flex::Grow(1.0f), .height = flex::Auto()});
    return {card, hdr, list};
}

void drawSectionCard(ImDrawList* dl, const SectionSlots& sec) {
    using namespace upix::ui;
    const flex::Rect r = sec.card.rect();
    const ImU32 border = geist::tokens().outline;
    ctl::flatSection(dl, r.p0(), r.p1(), dp(geist::radius::LG), settingsCardBg(), border);
}

void drawSectionTitle(ImDrawList* dl, ImFont* font, const upix::ui::flex::Layout& fx,
                      const upix::ui::flex::Slot& slot, const char* label) {
    using namespace upix::ui;
    ellipsisText(dl, font, dp(kSectionTitlePx), fx.p0(slot), fx.size(slot).x, geist::tokens().ink, label);
}

void drawRowHover(ImDrawList* dl, const upix::ui::flex::Layout& fx, upix::ui::flex::Slot row,
                  const char* idKey, const ScrollCtx& sc, bool enabled) {
    using namespace upix::ui;
    if (!enabled) return;
    const flex::Rect r = fx.rect(row);
    const ImVec2 p0 = snapPt(r.x - dp(10.0f), r.y + dp(1.0f));
    const ImVec2 p1 = snapPt(r.right() + dp(10.0f), r.bottom() - dp(1.0f));
    const bool hovered = sc.interactive && ctl::mouseIn(p0, p1);
    const float hovT = motion::hoverFactor(ImGui::GetID(idKey), hovered);
    if (hovT > 0.01f) {
        ctl::hoverWashAlpha(dl, p0, p1, dp(geist::radius::MD), hovT, 0.04f);
    }
}

void keepNavFocusInView(const upix::ui::flex::Rect& r, const ScrollCtx& sc) {
    if (!(ImGui::IsItemFocused() && ImGui::GetIO().NavVisible)) return;
    const float pad = upix::ui::dp(kPagePad);
    const float top = (r.y - sc.paneY) + gScroll;
    const float bot = (r.bottom() - sc.paneY) + gScroll;
    if (top - gScrollTarget < pad) {
        gScrollTarget = std::clamp(top - pad, 0.0f, sc.maxScroll);
    } else if (bot - gScrollTarget > sc.paneH - pad) {
        gScrollTarget = std::clamp(bot - (sc.paneH - pad), 0.0f, sc.maxScroll);
    }
}

} // namespace detail::settings

void renderSettingsPage(ImDrawList* /*dl*/, ImVec2 winSize, UiViewState& ui,
                        upix::gui::AppState& app, const upix::gui::Snapshot& snap) {
    using namespace upix::ui;
    using namespace detail::settings;

    if (snap.gpu) {
        app.ensureGpuDevicesLoaded();
    }

    const float paneX = 0.0f;
    const float paneY = dp(kTopbarH);
    const float paneW = std::max(0.0f, winSize.x);
    const float paneH = std::max(0.0f, winSize.y - paneY);
    const float colW = std::min(dp(kColMax), std::max(dp(320.0f), paneW - dp(64.0f)));
    const float colX = snapPx(paneX + (paneW - colW) * 0.5f);
    const float pagePad = dp(kPagePad);

    ImGui::SetCursorScreenPos(ImVec2(paneX, paneY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##settings_pane", ImVec2(paneW, paneH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::SetScrollY(0.0f);
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    cdl->AddRectFilled(ImVec2(paneX, paneY), winSize, settingsPageBg());

    const ImGuiIO& io = ImGui::GetIO();
    const bool modal = !snap.host.pending_device.empty();
    const bool overPage = !modal && io.MousePos.x >= paneX && io.MousePos.x < winSize.x &&
                          io.MousePos.y >= paneY && io.MousePos.y < winSize.y;
    const float prevMaxScroll = std::max(0.0f, gContentH - paneH);
    const bool overDiagWell = gDiagState.logsExpanded && gDiagState.wellLastScrollable &&
                              ctl::mouseIn(gDiagState.wellLastRect.p0(), gDiagState.wellLastRect.p1());
    if (overPage && !overDiagWell && !ctl::menuLayerActive() && io.MouseWheel != 0.0f) {
        gScrollTarget -= io.MouseWheel * dp(48.0f);
    }
    gScrollTarget = std::clamp(gScrollTarget, 0.0f, prevMaxScroll);
    gScroll = std::clamp(motion::smoothScroll(ImGui::GetID("settings.scroll"), gScrollTarget), 0.0f, prevMaxScroll);

    ImFont* sansMed = ui.fontSansMedium ? ui.fontSansMedium : ui.fontSans;

    static flex::Context sCtx;
    flex::Layout fx(sCtx);
    auto page = fx.col({.gap = dp(kSectionGap), .width = flex::Fixed(colW), .height = flex::Auto()});

    const EngineSection secEngine = buildEngineSection(page, ui, snap, sansMed);
    const EncodingSection secEncoding = buildEncodingSection(page, ui, snap, sansMed);
    const AppearanceSection secAppearance = buildAppearanceSection(page, ui, sansMed);
    const DiagnosticsSection secDiagnostics = buildDiagnosticsSection(page, ui, sansMed, gDiagState);
    const AboutSection secAbout = buildAboutSection(page, ui, snap, sansMed);

    const flex::Rect pageRect = fx.solveWidth(ImVec2(colX, paneY + pagePad - gScroll), colW);
    gContentH = pageRect.h + pagePad * 2.0f;
    const ScrollCtx sc{paneY, paneH, std::max(0.0f, gContentH - paneH), !modal && !ctl::menuLayerActive()};

    cdl->PushClipRect(ImVec2(paneX, paneY), winSize, true);

    drawEngineSection(cdl, fx, secEngine, ui, app, snap, sansMed, sc);
    drawEncodingSection(cdl, fx, secEncoding, ui, app, snap, sansMed, sc);
    drawAppearanceSection(cdl, fx, secAppearance, ui, app, snap, sansMed, sc);
    drawDiagnosticsSection(cdl, fx, secDiagnostics, ui, app, snap, sansMed, sc, gDiagState);
    drawAboutSection(cdl, fx, secAbout, ui, snap, sansMed, sc);

    cdl->PopClipRect();

    ctl::scrollThumb(cdl, ImGui::GetID("settings.thumb"),
                     ImVec2(paneX, paneY), ImVec2(paneX + paneW, paneY + paneH),
                     gScroll, gScrollTarget, gContentH);

    ImGui::EndChild();
    ImGui::PopStyleVar(1);
}

} // namespace upix::views
