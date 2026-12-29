// views/settings/about.cpp — Storage & about section for Settings.
#include "views/settings/internal.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace upix::views::detail::settings {

AboutSection buildAboutSection(upix::ui::flex::Container& page, const UiViewState& ui,
                               const upix::gui::Snapshot& snap, ImFont* sansMed) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    AboutSection out;
    out.sec = addSection(page, sansMed, tr(Key::SettingsSecAbout));
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansMed;
    const float bodyFs = dp(geist::type::BODY);
    const float monoFs = dp(geist::type::MONO);
    const float rowPadY = dp(kRowPadY);
    const float rowGap = dp(ctl::geom::ROW_GAP);

    const ImVec2 btnSz = calcText(subFont, bodyFs, tr(Key::CommonOpenDir));
    const float dirBtnW = std::max(dp(84.0f), std::ceil(btnSz.x) + dp(28.0f));
    const float dirBtnH = std::max(dp(32.0f), std::ceil(btnSz.y) + dp(12.0f));
    const char* dirPath = snap.models_dir.empty() ? "—" : snap.models_dir.c_str();
    const ImVec2 dirPathSz = calcText(monoFont, monoFs, dirPath);
    const float dirWellH = std::max(dp(32.0f), std::ceil(dirPathSz.y) + dp(12.0f));

    out.dirRow = out.sec.list.col({
        .padding = flex::Edges::xy(0.0f, rowPadY),
        .gap = dp(6.0f),
        .width = flex::Grow(1.0f),
        .height = flex::Auto(),
    });
    auto dirTop = out.dirRow.row({
        .gap = rowGap,
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Auto(),
    });
    out.dirText = addTitleSubCol(dirTop, sansMed, subFont, tr(Key::SettingsModelsDir),
                                 tr(Key::SettingsModelsDirSub));
    out.dirBtn = dirTop.slot(flex::Fixed(dirBtnW), flex::Fixed(dirBtnH), flex::AlignSelf::Center);
    out.dirWell = out.dirRow.row({
        .padding = flex::Edges::xy(dp(10.0f), 0.0f),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Fixed(dirWellH),
    });
    out.dirIcon = out.dirWell.slot(flex::Fixed(dp(13.0f)), flex::Fixed(dp(13.0f)), flex::AlignSelf::Center);
    out.dirPath = out.dirWell.slot(flex::Grow(1.0f).min(dp(24.0f)), flex::Fixed(dirPathSz.y),
                                   flex::AlignSelf::Center);

    out.verStr = "v";
    out.verStr += snap.version.empty() ? "0.2.0" : snap.version;
    out.verStr += " · ncnn · Vulkan";
    const ImVec2 aboutTsz = calcText(sansMed, bodyFs, "Upix");
    const ImVec2 verSz = calcText(monoFont, monoFs, out.verStr.c_str());

    out.aboutRow = out.sec.list.row({
        .padding = flex::Edges::xy(0.0f, rowPadY),
        .gap = rowGap,
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Auto().min(dp(44.0f)),
    });
    out.aboutTitle = out.aboutRow.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(aboutTsz.y));
    out.aboutVer = out.aboutRow.slot(flex::Shrink(std::ceil(verSz.x) + dp(1.0f), 1.0f).min(dp(40.0f)),
                                     flex::Fixed(verSz.y));
    return out;
}

void drawAboutSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const AboutSection& s,
                      const UiViewState& ui, const upix::gui::Snapshot& snap,
                      ImFont* sansMed, const ScrollCtx& sc) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    const auto& t = geist::tokens();
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansMed;
    const float bodyFs = dp(geist::type::BODY);
    const float monoFs = dp(geist::type::MONO);

    drawSectionCard(dl, s.sec);
    drawSectionTitle(dl, sansMed, fx, s.sec.header, tr(Key::SettingsSecAbout));

    drawRowHover(dl, fx, s.dirRow, "row-dir", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.dirText, tr(Key::SettingsModelsDir),
                 tr(Key::SettingsModelsDirSub));
    if (ctl::secondaryButton(dl, ImGui::GetID("btn-open-mdir"), tr(Key::CommonOpenDir), subFont,
                             fx.p0(s.dirBtn), fx.p1(s.dirBtn))) {
        std::error_code ec;
        if (!snap.models_dir.empty()) {
            std::filesystem::create_directories(snap.models_dir, ec);
            openLocalPathInSystem(snap.models_dir);
        }
    }
    keepNavFocusInView(fx.rect(s.dirBtn), sc);

    ctl::flatSection(dl, s.dirWell.p0(), s.dirWell.p1(), dp(geist::radius::MD), t.recessed, t.outline);
    drawIcon(dl, "folder", fx.rect(s.dirIcon).center(), dp(13.0f), t.mute, dp(1.5f));
    const flex::Rect dr = fx.rect(s.dirPath);
    const char* dirPath = snap.models_dir.empty() ? "—" : snap.models_dir.c_str();
    ellipsisTextCentered(dl, monoFont, monoFs, dr.x, dr.y, dr.bottom(), dr.w, t.body, dirPath);

    const flex::Rect atr = fx.rect(s.aboutTitle);
    ellipsisTextCentered(dl, sansMed, bodyFs, atr.x, atr.y, atr.bottom(), atr.w, t.ink, "Upix");
    const flex::Rect avr = fx.rect(s.aboutVer);
    ellipsisTextCentered(dl, monoFont, monoFs, avr.x, avr.y, avr.bottom(), avr.w,
                         t.mute, s.verStr.c_str());
}

} // namespace upix::views::detail::settings
