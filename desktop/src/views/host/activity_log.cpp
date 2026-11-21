// views/host/activity_log.cpp — Activity/Runtime Log flex section builder and renderer.
#include "views/host/internal.hpp"
#include "i18n.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace upix::views::host_detail {
namespace {

float gLogScroll = 0.0f;
float gLogScrollTarget = 0.0f;

std::vector<LogEntry> gCachedEntries;
std::uint64_t gCachedLogsSeq = UINT64_MAX;
bool gCachedWasEmpty = true;
upix::i18n::Locale gCachedLocale = upix::i18n::Locale::En;
ImFont* gCachedMonoFont = nullptr;
float gCachedMonoFs = 0.0f;
bool gCachedHasAnyTime = false;
float gCachedMaxTagW = 0.0f;
bool gHasLogCache = false;

LogEntry parseLogEntry(const std::string& raw) {
    const auto p1 = raw.find('|');
    if (p1 == std::string::npos) {
        if (raw.size() >= 3 && raw[0] == '[') {
            const auto close = raw.find(']', 1);
            if (close != std::string::npos && close > 1 && close <= 12) {
                const std::string tag = raw.substr(1, close - 1);
                if (tag.find_first_of(" \t") == std::string::npos) {
                    size_t pos = close + 1;
                    while (pos < raw.size() && raw[pos] == ' ') ++pos;
                    return {"", tag, raw.substr(pos), "", tag == "TASK"};
                }
            }
        }
        return {"", "HOST", raw, "", false};
    }
    const auto p2 = raw.find('|', p1 + 1);
    const auto p3 = (p2 == std::string::npos) ? std::string::npos : raw.find('|', p2 + 1);
    const std::string ts = raw.substr(0, p1);
    std::string tag = (p2 == std::string::npos) ? raw.substr(p1 + 1) : raw.substr(p1 + 1, p2 - p1 - 1);
    if (tag.empty()) tag = "HOST";
    std::string msg;
    std::string note;
    if (p2 != std::string::npos) {
        msg = (p3 == std::string::npos) ? raw.substr(p2 + 1) : raw.substr(p2 + 1, p3 - p2 - 1);
        if (p3 != std::string::npos) note = raw.substr(p3 + 1);
    }
    return {ts, std::move(tag), std::move(msg), std::move(note), false};
}

} // namespace

LogSlots buildActivityLog(upix::ui::flex::Container& page, float colW,
                          const upix::gui::Snapshot& snap,
                          ImFont* sansMed, ImFont* /*sans*/, ImFont* mono) {
    using namespace upix::ui;
    LogSlots s;
    const bool running = snap.host.running;
    s.visible = running || !snap.host.logs.empty();
    if (!s.visible) return s;

    const float monoFs = dp(geist::type::MONO);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float progressH = dp(ctl::geom::PROGRESS_H);
    const float monoH = std::ceil(calcText(mono, monoFs, "0").y);
    const float lineH = std::max(dp(26.0f), monoH + dp(10.0f));
    const float kBoxPadY = dp(12.0f);
    const float bodyH = std::max(dp(148.0f), lineH * 5.0f + kBoxPadY * 2.0f);
    s.scrollUsed = gLogScroll;

    const ImVec2 ts = calcText(sansMed, smallFs, upix::i18n::tr(upix::i18n::Key::HostLogTitle));

    s.hasTask = (snap.host.task_percent >= 0);
    s.frac = s.hasTask ? static_cast<float>(std::clamp(snap.host.task_percent, 0, 100)) / 100.0f : 0.0f;
    if (s.hasTask) {
        s.pctLabel = std::to_string(std::clamp(snap.host.task_percent, 0, 100)) + "%";
    }
    const ImVec2 ps = s.hasTask ? calcText(mono, monoFs, s.pctLabel.c_str()) : ImVec2(0.0f, 0.0f);
    const float pctBoxW = s.hasTask
        ? std::ceil(std::max(ps.x, calcText(mono, monoFs, "100%").x)) + dp(2.0f)
        : 0.0f;
    const float headH = std::max(dp(34.0f), std::ceil(ts.y) + dp(12.0f));

    auto sec = page.col({.gap = dp(geist::space::XS), .width = flex::Grow(1.0f)});
    auto head = sec.row({
        .gap = dp(geist::space::SM),
        .align = flex::Align::Center,
        .width = flex::Grow(1.0f),
        .height = flex::Fixed(headH),
    });
    s.title = head.slot(flex::Fixed(std::ceil(ts.x) + dp(4.0f)), flex::Fixed(ts.y));
    head.spacer(1.0f);
    s.bar = head.slot(flex::Shrink(dp(136.0f), 1.0f).min(dp(28.0f)), flex::Fixed(progressH),
                      flex::AlignSelf::Center, {}, s.hasTask);
    auto pctBox = head.row({
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
        .width = flex::Fixed(pctBoxW),
        .height = flex::Fixed(std::max(1.0f, ps.y)),
        .visible = s.hasTask,
    });
    s.pct = pctBox.slot(flex::Fixed(std::ceil(ps.x)), flex::Fixed(std::max(1.0f, ps.y)));

    s.viewport = sec.col({
        .padding = flex::Edges::xy(dp(14.0f), kBoxPadY),
        .width = flex::Grow(1.0f),
        .height = flex::Fixed(bodyH),
    });

    const auto curLocale = upix::i18n::current_locale();
    const bool emptyLogs = snap.host.logs.empty();
    if (!gHasLogCache || gCachedLogsSeq != snap.host.logs_seq || gCachedWasEmpty != emptyLogs ||
        gCachedLocale != curLocale || gCachedMonoFont != mono || std::fabs(gCachedMonoFs - monoFs) > 1e-3f) {
        gCachedEntries.clear();
        if (emptyLogs) {
            gCachedEntries.push_back({"", "HOST", upix::i18n::tr(upix::i18n::Key::HostLogWaiting), "", false});
        } else {
            gCachedEntries.reserve(snap.host.logs.size());
            for (const std::string& raw : snap.host.logs) {
                LogEntry e = parseLogEntry(raw);
                e.task = (e.tag == "TASK");
                gCachedEntries.push_back(std::move(e));
            }
        }
        gCachedHasAnyTime = false;
        gCachedMaxTagW = 0.0f;
        char tagBuf[32] = {};
        for (const LogEntry& e : gCachedEntries) {
            if (!e.ts.empty()) gCachedHasAnyTime = true;
            std::snprintf(tagBuf, sizeof(tagBuf), "[%s]", e.tag.c_str());
            gCachedMaxTagW = std::max(gCachedMaxTagW, calcText(mono, monoFs, tagBuf).x);
        }
        gCachedLogsSeq = snap.host.logs_seq;
        gCachedWasEmpty = emptyLogs;
        gCachedLocale = curLocale;
        gCachedMonoFont = mono;
        gCachedMonoFs = monoFs;
        gHasLogCache = true;
    }

    const bool showTime = (colW >= dp(460.0f)) && gCachedHasAnyTime;
    const ImVec2 timeSampleSz = calcText(mono, monoFs, "00:00:00");
    s.lineH = lineH;
    s.boxPadY = kBoxPadY;
    s.timeColW = std::ceil(timeSampleSz.x) + dp(4.0f);
    s.tagColW = std::ceil(gCachedMaxTagW) + dp(2.0f);
    s.timeSampleH = std::ceil(timeSampleSz.y);
    s.monoH = monoH;
    s.showTime = showTime;
    s.totalLogH = kBoxPadY * 2.0f + static_cast<float>(gCachedEntries.size()) * lineH;
    return s;
}

void drawActivityLog(ImDrawList* dl, const upix::ui::flex::Layout& fx, const LogSlots& s,
                     const UiViewState& ui, const upix::gui::Snapshot& snap,
                     ImFont* sansMed, ImFont* /*sans*/, ImFont* mono,
                     bool modal, bool& wheelConsumed) {
    if (!s.visible) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    const ImU32 sig = snap.host.running ? t.accent : t.mute;
    const float monoFs = dp(geist::type::MONO);
    const float smallFs = dp(geist::type::BODY_SMALL);

    {
        const flex::Rect tr = fx.rect(s.title);
        drawTextCenteredY(dl, sansMed, smallFs, tr.x, tr.y, tr.bottom(), t.mute,
                          upix::i18n::tr(upix::i18n::Key::HostLogTitle));
    }
    if (s.hasTask) {
        const flex::Rect barR = fx.rect(s.bar);
        if (barR.w >= dp(16.0f)) {
            ctl::progressBar(dl, ImGui::GetID("host.taskbar"), barR.p0(), barR.w, s.frac, dp(ctl::geom::PROGRESS_H));
        }
        const flex::Rect pctR = fx.rect(s.pct);
        drawTextCenteredY(dl, mono, monoFs, pctR.x, pctR.y, pctR.bottom(), sig,
                          s.pctLabel.c_str());
    }

    const flex::Rect bodyR = s.viewport.rect();
    const ImU32 drawerBg = dark ? t.panelBg : t.recessed;
    ctl::flatSection(dl, bodyR.p0(), bodyR.p1(), dp(geist::radius::MD), drawerBg, t.outline);

    const float totalLogH = s.totalLogH;
    const float maxLogScroll = std::max(0.0f, totalLogH - bodyR.h);
    const float curScroll = std::clamp(gLogScroll, 0.0f, maxLogScroll);

    const float clipYPad = dp(4.0f);
    const float clipXPad = hairlinePx();
    dl->PushClipRect(ImVec2(bodyR.x + clipXPad, bodyR.y + clipYPad),
                     ImVec2(bodyR.right() - clipXPad, bodyR.bottom() - clipYPad), true);

    const float innerX = bodyR.x + dp(14.0f);
    const float innerW = std::max(1.0f, bodyR.w - dp(28.0f));
    const float listTop = bodyR.y + s.boxPadY - curScroll;
    const int nEntries = static_cast<int>(gCachedEntries.size());
    if (nEntries > 0 && s.lineH > 0.0f) {
        const float visTopRel = curScroll - s.boxPadY;
        const float visBotRel = curScroll + bodyR.h - s.boxPadY;
        const int first = std::clamp(static_cast<int>(std::floor(visTopRel / s.lineH)), 0, nEntries - 1);
        const int last = std::clamp(static_cast<int>(std::ceil(visBotRel / s.lineH)), 0, nEntries - 1);

        static flex::Context rowCtx;
        const ImU32 hostTagCol = dark ? hex(0x6BA4E8) : hex(0x1D5FB8);
        for (int idx = first; idx <= last; ++idx) {
            const LogEntry& entry = gCachedEntries[static_cast<size_t>(idx)];
            const flex::Rect rowBounds{innerX, listTop + static_cast<float>(idx) * s.lineH, innerW, s.lineH};
            if (rowBounds.bottom() < bodyR.y + clipYPad || rowBounds.y > bodyR.bottom() - clipYPad) {
                continue;
            }
            const ImVec2 nsz = entry.note.empty() ? ImVec2(0.0f, 0.0f) : calcText(mono, monoFs, entry.note.c_str());

            flex::Layout rfx(rowCtx);
            auto lr = rfx.row({
                .gap = dp(10.0f),
                .align = flex::Align::Center,
            });
            const flex::Slot timeSlot = lr.slot(flex::Fixed(s.timeColW), flex::Fixed(s.timeSampleH),
                                                flex::AlignSelf::Center, {}, s.showTime);
            const flex::Slot tagSlot = lr.slot(flex::Fixed(s.tagColW), flex::Fixed(s.monoH));
            const flex::Slot msgSlot = lr.slot(flex::Grow(1.0f, dp(40.0f)).min(dp(40.0f)), flex::Fixed(s.monoH));
            auto noteBox = lr.row({
                .justify = flex::Justify::End,
                .align = flex::Align::Center,
                .alignSelf = flex::AlignSelf::Center,
                .width = flex::Fixed(std::ceil(nsz.x) + dp(2.0f)),
                .height = flex::Fixed(nsz.y),
                .visible = !entry.note.empty(),
            });
            const flex::Slot noteSlot = noteBox.slot(flex::Fixed(std::ceil(nsz.x)), flex::Fixed(nsz.y));
            rfx.solve(rowBounds);

            if (rfx.isVisible(timeSlot) && !entry.ts.empty()) {
                const flex::Rect tr = rfx.rect(timeSlot);
                drawTextCenteredY(dl, mono, monoFs, tr.x, tr.y, tr.bottom(), t.mute, entry.ts.c_str());
            }

            const bool isErr = (entry.tag == "ERR");
            const bool isHost = (entry.tag == "HOST");
            const ImU32 tagFg = entry.task ? t.accent : (isErr ? t.error : (isHost ? hostTagCol : t.mute));
            char tagBuf[32] = {};
            std::snprintf(tagBuf, sizeof(tagBuf), "[%s]", entry.tag.c_str());
            const flex::Rect br = rfx.rect(tagSlot);
            drawTextCenteredY(dl, mono, monoFs, br.x, br.y, br.bottom(), tagFg, tagBuf);

            const flex::Rect mr = rfx.rect(msgSlot);
            ellipsisTextCentered(dl, mono, monoFs, mr.x, mr.y, mr.bottom(), mr.w,
                                 entry.task ? t.ink : t.body, entry.msg.c_str());

            if (rfx.isVisible(noteSlot)) {
                const flex::Rect nr = rfx.rect(noteSlot);
                drawTextCenteredY(dl, mono, monoFs, nr.x, nr.y, nr.bottom(),
                                  entry.task ? t.accent : t.mute, entry.note.c_str());
            }
        }
    }
    dl->PopClipRect();

    ctl::scrollThumb(dl, ImGui::GetID("host.log_thumb"), bodyR.p0(), bodyR.p1(), gLogScroll, gLogScrollTarget, totalLogH);

    const ImGuiIO& io = ImGui::GetIO();
    if (!modal && !ui.showIpPicker && ctl::mouseIn(bodyR.p0(), bodyR.p1()) && io.MouseWheel != 0.0f &&
        maxLogScroll > 0.0f) {
        gLogScrollTarget = std::clamp(gLogScrollTarget - io.MouseWheel * dp(28.0f), 0.0f, maxLogScroll);
        wheelConsumed = true;
    } else {
        gLogScrollTarget = std::clamp(gLogScrollTarget, 0.0f, maxLogScroll);
    }
    gLogScroll = std::clamp(motion::smoothScroll(ImGui::GetID("host.log_scroll"), gLogScrollTarget),
                            0.0f, maxLogScroll);
}

} // namespace upix::views::host_detail
