// views/settings/diagnostics.cpp — Diagnostics & recent log viewer section for Settings.
#include "views/settings/internal.hpp"
#include "utils/logger.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace upix::views::detail::settings {
namespace {

struct ParsedDiagLine {
    std::string time;
    std::string tag;
    std::string level;
    std::string msg;
    bool isWarn = false;
    bool isErr = false;
};

std::vector<ParsedDiagLine> gDiagCache;
std::uint64_t gDiagCacheSeq = UINT64_MAX;
std::size_t gDiagRawCount = 0;

ParsedDiagLine parseDiagLine(std::string_view raw) {
    ParsedDiagLine out;
    auto readBracket = [&](std::size_t& pos, std::string& dst) -> bool {
        while (pos < raw.size() && raw[pos] == ' ') ++pos;
        if (pos >= raw.size() || raw[pos] != '[') return false;
        const std::size_t close = raw.find(']', pos + 1);
        if (close == std::string_view::npos) return false;
        dst.assign(raw.substr(pos + 1, close - pos - 1));
        pos = close + 1;
        return true;
    };

    std::size_t pos = 0;
    std::string ts;
    std::string tag;
    std::string lvl;
    if (readBracket(pos, ts) && readBracket(pos, tag) && readBracket(pos, lvl)) {
        while (pos < raw.size() && raw[pos] == ' ') ++pos;
        const std::size_t sp = ts.find(' ');
        const std::string_view shortTs = (sp != std::string::npos && sp + 1 < ts.size())
            ? std::string_view(ts).substr(sp + 1)
            : std::string_view(ts);
        out.time = std::format("[{}]", shortTs);
        out.tag = std::format("[{}]", tag);
        out.level = std::format("[{}]", lvl);
        out.msg.assign(raw.substr(pos));
        out.isWarn = (lvl == "WARN" || lvl == "WARNING");
        out.isErr = (lvl == "ERROR");
        return out;
    }

    out.msg.assign(raw);
    return out;
}

void refreshDiagCache() {
    const std::uint64_t seq = upix::Logger::instance().recent_lines_seq();
    if (seq == gDiagCacheSeq) return;
    const std::vector<std::string> lines = upix::Logger::instance().recent_lines();
    gDiagCache.clear();
    gDiagCache.reserve(lines.size());
    for (const auto& line : lines) {
        gDiagCache.push_back(parseDiagLine(line));
    }
    gDiagRawCount = lines.size();
    gDiagCacheSeq = seq;
}

} // namespace

DiagnosticsSection buildDiagnosticsSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                           ImFont* sansMed, const DiagViewState& diagState) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    refreshDiagCache();

    DiagnosticsSection out;
    out.sec = addSection(page, sansMed, tr(Key::SettingsSecDiagnostics));
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansMed;
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float rowPadY = dp(kRowPadY);

    const ImVec2 copySz = calcText(subFont, smallFs, tr(Key::SettingsDiagCopy));
    const ImVec2 openSz = calcText(subFont, smallFs, tr(Key::SettingsDiagOpenDir));
    const float btnH = std::max(dp(30.0f), std::ceil(std::max(copySz.y, openSz.y)) + dp(12.0f));
    const float copyBtnW = std::max(dp(116.0f), std::ceil(copySz.x) + dp(22.0f));
    const float openBtnW = std::max(dp(96.0f), std::ceil(openSz.x) + dp(22.0f));

    out.actionRow = out.sec.list.row({
        .padding = flex::Edges::xy(0.0f, rowPadY),
        .gap = dp(12.0f),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Auto().min(dp(kRowMinH)),
    });
    out.actionText = addTitleSubCol(out.actionRow, sansMed, subFont,
                                    tr(Key::SettingsDiagLogsTitle),
                                    tr(Key::SettingsDiagLogsSub));
    auto btnGroup = out.actionRow.row({
        .gap = dp(8.0f),
        .align = flex::Align::Center,
        .width = flex::Auto(),
        .height = flex::Fixed(btnH),
    });
    out.copyBtn = btnGroup.slot(flex::Fixed(copyBtnW), flex::Fixed(btnH), flex::AlignSelf::Center);
    out.openBtn = btnGroup.slot(flex::Fixed(openBtnW), flex::Fixed(btnH), flex::AlignSelf::Center);

    out.recentLabel = upix::i18n::fmt(Key::SettingsDiagRecentFmt, gDiagRawCount);
    const ImVec2 discSz = calcText(subFont, smallFs, out.recentLabel.c_str());
    const float discH = std::max(dp(26.0f), std::ceil(discSz.y) + dp(6.0f));

    const float monoH = std::ceil(calcText(monoFont, monoFs, "0").y);
    const float lineH = std::max(dp(24.0f), monoH + dp(8.0f));
    const float boxPadY = dp(10.0f);
    const float bodyH = std::max(dp(148.0f), lineH * 5.0f + boxPadY * 2.0f);
    const std::size_t displayRows = std::max<std::size_t>(1, gDiagCache.size());
    out.lineH = lineH;
    out.boxPadY = boxPadY;
    out.totalLogH = boxPadY * 2.0f + static_cast<float>(displayRows) * lineH;

    out.logsWrap = out.sec.list.col({
        .padding = flex::Edges::only(0.0f, dp(4.0f), 0.0f, rowPadY),
        .gap = dp(8.0f),
        .width = flex::Grow(1.0f),
        .height = flex::Auto(),
    });
    out.discRow = out.logsWrap.row({
        .padding = flex::Edges::xy(dp(4.0f), 0.0f),
        .gap = dp(6.0f),
        .align = flex::Align::Center,
        .width = flex::Fixed(std::ceil(discSz.x) + dp(28.0f)),
        .height = flex::Fixed(discH),
    });
    out.discIcon = out.discRow.slot(flex::Fixed(dp(14.0f)), flex::Fixed(dp(14.0f)), flex::AlignSelf::Center);
    out.discLabel = out.discRow.slot(flex::Grow(1.0f).min(dp(24.0f)), flex::Fixed(discSz.y),
                                     flex::AlignSelf::Center);

    out.logWell = out.logsWrap.col({
        .padding = flex::Edges::xy(dp(12.0f), boxPadY),
        .width = flex::Grow(1.0f),
        .height = flex::Fixed(bodyH),
        .visible = diagState.logsExpanded,
    });
    return out;
}

void drawDiagnosticsSection(ImDrawList* dl, const upix::ui::flex::Layout& fx,
                            const DiagnosticsSection& s, const UiViewState& ui,
                            upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                            ImFont* sansMed, const ScrollCtx& sc, DiagViewState& diagState) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansMed;
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);

    drawSectionCard(dl, s.sec);
    drawSectionTitle(dl, sansMed, fx, s.sec.header, tr(Key::SettingsSecDiagnostics));

    drawRowHover(dl, fx, s.actionRow, "row-diag-actions", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.actionText,
                 tr(Key::SettingsDiagLogsTitle), tr(Key::SettingsDiagLogsSub));

    if (ctl::secondaryButton(dl, ImGui::GetID("btn-diag-copy"), tr(Key::SettingsDiagCopy), subFont,
                             fx.p0(s.copyBtn), fx.p1(s.copyBtn), nullptr, true, false, smallFs)) {
        if (snap.gpu) {
            app.ensureGpuDevicesLoaded();
        }
        const std::string report = app.buildDiagnosticReport();
        SDL_SetClipboardText(report.c_str());
        app.setNotice(tr(Key::NoticeDiagCopied), upix::gui::NoticeSeverity::Info);
    }
    keepNavFocusInView(fx.rect(s.copyBtn), sc);

    if (ctl::secondaryButton(dl, ImGui::GetID("btn-diag-open"), tr(Key::SettingsDiagOpenDir), subFont,
                             fx.p0(s.openBtn), fx.p1(s.openBtn), nullptr, true, false, smallFs)) {
        std::error_code ec;
        if (!snap.logs_dir.empty()) {
            std::filesystem::create_directories(snap.logs_dir, ec);
            openLocalPathInSystem(snap.logs_dir);
        }
    }
    keepNavFocusInView(fx.rect(s.openBtn), sc);

    const flex::Rect discR = s.discRow.rect();
    const ImGuiID discId = ImGui::GetID("btn-diag-toggle");
    const auto discHit = ctl::detail::hit(discId, discR.p0(), discR.p1(), sc.interactive);
    const float discHovT = motion::hoverFactor(ctl::detail::salt(discId, 5), sc.interactive && discHit.hovered);
    if (discHit.held || discHovT > 0.01f) {
        ctl::hoverWashAlpha(dl, discR.p0(), discR.p1(), dp(geist::radius::MD),
                            discHit.held ? 1.0f : discHovT, discHit.held ? 0.12f : 0.07f);
    }
    const ImU32 discInk = motion::mix(t.body, t.ink, discHit.held ? 1.0f : discHovT);
    const ImU32 iconCol = motion::mix(t.mute, t.ink, discHit.held ? 1.0f : discHovT);
    drawIcon(dl, diagState.logsExpanded ? "chevron-down" : "chevron-right",
             fx.rect(s.discIcon).center(), dp(14.0f), iconCol, dp(1.5f));
    const flex::Rect dlr = fx.rect(s.discLabel);
    ellipsisTextCentered(dl, subFont, smallFs, dlr.x, dlr.y, dlr.bottom(), dlr.w,
                         discInk, s.recentLabel.c_str());
    ctl::detail::focusRing(dl, discR.p0(), discR.p1(), dp(geist::radius::MD), discHit.focused);
    if (discHit.clicked) {
        diagState.logsExpanded = !diagState.logsExpanded;
    }
    keepNavFocusInView(discR, sc);

    if (!diagState.logsExpanded || !fx.isVisible(s.logWell)) {
        diagState.wellLastScrollable = false;
        return;
    }

    const flex::Rect bodyR = s.logWell.rect();
    const ImU32 drawerBg = dark ? t.panelBg : t.recessed;
    ctl::flatSection(dl, bodyR.p0(), bodyR.p1(), dp(geist::radius::MD), drawerBg, t.outline);

    const float maxLogScroll = std::max(0.0f, s.totalLogH - bodyR.h);
    const float curScroll = std::clamp(diagState.logScroll, 0.0f, maxLogScroll);

    const float clipYPad = dp(4.0f);
    const float clipXPad = hairlinePx();
    dl->PushClipRect(ImVec2(bodyR.x + clipXPad, bodyR.y + clipYPad),
                     ImVec2(bodyR.right() - clipXPad, bodyR.bottom() - clipYPad), true);

    const float innerX = bodyR.x + dp(12.0f);
    const float innerW = std::max(1.0f, bodyR.w - dp(24.0f));
    const float listTop = bodyR.y + s.boxPadY - curScroll;

    if (gDiagCache.empty()) {
        const float y0 = listTop;
        const float y1 = y0 + s.lineH;
        ellipsisTextCentered(dl, monoFont, monoFs, innerX, y0, y1, innerW,
                             t.faint, tr(Key::SettingsDiagLogsEmpty));
    } else if (s.lineH > 0.0f) {
        const int nEntries = static_cast<int>(gDiagCache.size());
        const float visTopRel = curScroll - s.boxPadY;
        const float visBotRel = curScroll + bodyR.h - s.boxPadY;
        const int first = std::clamp(static_cast<int>(std::floor(visTopRel / s.lineH)), 0, nEntries - 1);
        const int last = std::clamp(static_cast<int>(std::ceil(visBotRel / s.lineH)), 0, nEntries - 1);
        const float tokGap = dp(6.0f);

        for (int idx = first; idx <= last; ++idx) {
            const ParsedDiagLine& entry = gDiagCache[static_cast<std::size_t>(idx)];
            const float y0 = listTop + static_cast<float>(idx) * s.lineH;
            const float y1 = y0 + s.lineH;
            if (y1 < bodyR.y + clipYPad || y0 > bodyR.bottom() - clipYPad) {
                continue;
            }
            float x = innerX;
            const float maxX = innerX + innerW;
            if (!entry.time.empty() && x < maxX) {
                const float tw = std::ceil(calcText(monoFont, monoFs, entry.time.c_str()).x);
                drawTextCenteredY(dl, monoFont, monoFs, x, y0, y1, t.mute, entry.time.c_str());
                x += tw + tokGap;
            }
            if (!entry.tag.empty() && x < maxX) {
                const float gw = std::ceil(calcText(monoFont, monoFs, entry.tag.c_str()).x);
                drawTextCenteredY(dl, monoFont, monoFs, x, y0, y1, t.mute, entry.tag.c_str());
                x += gw + tokGap;
            }
            if (!entry.level.empty() && x < maxX) {
                const ImU32 lvlCol = entry.isErr ? t.error : (entry.isWarn ? t.warning : t.mute);
                const float lw = std::ceil(calcText(monoFont, monoFs, entry.level.c_str()).x);
                drawTextCenteredY(dl, monoFont, monoFs, x, y0, y1, lvlCol, entry.level.c_str());
                x += lw + tokGap;
            }
            if (x < maxX && !entry.msg.empty()) {
                ellipsisTextCentered(dl, monoFont, monoFs, x, y0, y1, maxX - x,
                                     entry.isErr ? t.ink : t.body, entry.msg.c_str());
            }
        }
    }
    dl->PopClipRect();

    ctl::scrollThumb(dl, ImGui::GetID("settings.diag_log_thumb"), bodyR.p0(), bodyR.p1(),
                     diagState.logScroll, diagState.logScrollTarget, s.totalLogH);

    diagState.wellLastRect = bodyR;
    diagState.wellLastScrollable = (maxLogScroll > 0.0f);

    const ImGuiIO& io = ImGui::GetIO();
    if (sc.interactive && ctl::mouseIn(bodyR.p0(), bodyR.p1()) && io.MouseWheel != 0.0f &&
        maxLogScroll > 0.0f) {
        diagState.logScrollTarget = std::clamp(diagState.logScrollTarget - io.MouseWheel * dp(28.0f),
                                               0.0f, maxLogScroll);
    } else {
        diagState.logScrollTarget = std::clamp(diagState.logScrollTarget, 0.0f, maxLogScroll);
    }
    diagState.logScroll = std::clamp(
        motion::smoothScroll(ImGui::GetID("settings.diag_log_scroll"), diagState.logScrollTarget),
        0.0f, maxLogScroll);
}

} // namespace upix::views::detail::settings
