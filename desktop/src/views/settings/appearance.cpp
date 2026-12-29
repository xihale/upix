// views/settings/appearance.cpp — Appearance & behavior section for Settings.
#include "views/settings/internal.hpp"

namespace upix::views::detail::settings {

AppearanceSection buildAppearanceSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                         ImFont* sansMed) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    AppearanceSection out;
    out.sec = addSection(page, sansMed, tr(Key::SettingsSecAppearance));
    ImFont* subFont = subFontFor(ui, sansMed);
    const float ctrlW = dp(kCtrlW);

    out.language = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsLanguage),
                                 tr(Key::SettingsLanguageSub),
                                 flex::Fixed(ctrlW), flex::Fixed(dp(kSelectH)));
    out.theme = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsTheme),
                              tr(Key::SettingsThemeSub),
                              flex::Fixed(ctrlW), flex::Fixed(dp(ctl::geom::SEG_H_COMPACT)));
    out.motion = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsReduceMotion),
                               tr(Key::SettingsReduceMotionSub),
                               flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    return out;
}

void drawAppearanceSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const AppearanceSection& s,
                           UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                           ImFont* sansMed, const ScrollCtx& sc) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* ctlFont = ui.fontSans ? ui.fontSans : sansMed;

    drawSectionCard(dl, s.sec);
    drawSectionTitle(dl, sansMed, fx, s.sec.header, tr(Key::SettingsSecAppearance));

    const char* kLangLabels[3] = {
        tr(Key::SettingsLangAuto),
        tr(Key::SettingsLangZhCn),
        tr(Key::SettingsLangEn),
    };
    static constexpr const char* kLangVals[3] = {"auto", "zh-CN", "en"};
    drawRowHover(dl, fx, s.language.row, "row-lang", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.language.text, tr(Key::SettingsLanguage),
                 tr(Key::SettingsLanguageSub));
    const auto pref = upix::i18n::parse_lang_pref(snap.language);
    int langIdx = (pref == upix::i18n::LangPref::ZhCn) ? 1
                : ((pref == upix::i18n::LangPref::En) ? 2 : 0);
    if (ctl::selectField(dl, ImGui::GetID("sel-lang"), fx.p0(s.language.control),
                         fx.size(s.language.control), kLangLabels, 3, langIdx, ctlFont, true)) {
        app.setLanguage(kLangVals[langIdx]);
    }

    const char* kThemeLabels[2] = {tr(Key::SettingsThemeDark), tr(Key::SettingsThemeLight)};
    drawRowHover(dl, fx, s.theme.row, "row-theme", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.theme.text, tr(Key::SettingsTheme),
                 tr(Key::SettingsThemeSub));
    int themeIdx = snap.dark_mode ? 0 : 1;
    if (ctl::segmented(dl, ImGui::GetID("seg-theme"), fx.p0(s.theme.control), fx.size(s.theme.control),
                       kThemeLabels, 2, themeIdx, ctlFont, dp(geist::type::LABEL), false, true)) {
        ui.requestDarkMode = (themeIdx == 0) ? 1 : 0;
        ui.themeOrigin = fx.rect(s.theme.control).center();
    }
    keepNavFocusInView(fx.rect(s.theme.control), sc);

    drawRowHover(dl, fx, s.motion.row, "row-motion", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.motion.text, tr(Key::SettingsReduceMotion),
                 tr(Key::SettingsReduceMotionSub));
    bool rm = snap.reduce_motion;
    if (ctl::toggleSwitch(dl, ImGui::GetID("sw-rm"), fx.p0(s.motion.control), rm)) {
        app.setReduceMotion(rm);
        motion::reduceMotion() = rm;
    }
    keepNavFocusInView(fx.rect(s.motion.control), sc);
}

} // namespace upix::views::detail::settings
