// views/settings.cpp — Settings page.
// Layout: one centered 640px column of rounded section cards. Every row shares
// a fixed 180px control column so dropdowns, segmented controls and toggles
// line up on a single vertical rail. State-dependent rows stay honest:
// idle timeout is disabled unless the resident engine is running, and quality
// is disabled for lossless PNG output.
#include "views/common.hpp"

#include "i18n.hpp"
#include "ui/flex.hpp"
#include "utils/logger.hpp"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace upix::views {
namespace {

constexpr float kPagePad = 32.0f;
constexpr float kColMax = 640.0f;
constexpr float kSectionGap = 24.0f;
constexpr float kHeaderGap = 4.0f;
constexpr float kRowPadY = 12.0f;
constexpr float kRowMinH = 56.0f;
constexpr float kCardPadX = 18.0f;
constexpr float kCardPadTop = 14.0f;
constexpr float kCardPadBottom = 6.0f;
constexpr float kCtrlW = 180.0f;
constexpr float kSelectH = 34.0f;
constexpr float kSectionTitlePx = 15.0f;

float gScroll = 0.0f;
float gScrollTarget = 0.0f;
float gContentH = 0.0f;

bool gDiagLogsExpanded = true;
float gDiagLogScroll = 0.0f;
float gDiagLogScrollTarget = 0.0f;
upix::ui::flex::Rect gDiagWellLastRect{};
bool gDiagWellLastScrollable = false;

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

struct TitleSubSlots {
    upix::ui::flex::Container col;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot sub;
};

TitleSubSlots addTitleSubCol(upix::ui::flex::Container& parent, ImFont* titleFont, ImFont* subFont,
                             const char* title, const char* sub,
                             upix::ui::flex::Len widthSpec = upix::ui::flex::Grow(1.0f).min(upix::ui::dp(48.0f))) {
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
                  const TitleSubSlots& slots, const char* title, const char* sub, bool enabled = true) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ellipsisText(dl, titleFont, dp(geist::type::BODY), fx.p0(slots.title), fx.size(slots.title).x,
                 enabled ? t.ink : t.mute, title ? title : "");
    if (slots.sub.valid() && sub && sub[0] != '\0') {
        ellipsisText(dl, subFont, dp(ctl::geom::ROW_SUB), fx.p0(slots.sub), fx.size(slots.sub).x,
                     enabled ? t.mute : t.faint, sub);
    }
}

struct ControlRowSlots {
    upix::ui::flex::Container row;
    TitleSubSlots text;
    upix::ui::flex::Slot control;
    bool enabled = true;
};

ControlRowSlots addControlRow(upix::ui::flex::Container& list, ImFont* titleFont, ImFont* subFont,
                              const char* title, const char* sub,
                              upix::ui::flex::Len ctrlW, upix::ui::flex::Len ctrlH,
                              bool visible = true, bool enabled = true) {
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

struct SectionSlots {
    upix::ui::flex::Container card;
    upix::ui::flex::Slot header;
    upix::ui::flex::Container list;
};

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

template <typename T, size_t N>
int findOptionIndex(const T (&vals)[N], const T& current, int fallback = 0) {
    for (size_t i = 0; i < N; ++i) {
        if (current == vals[i]) return static_cast<int>(i);
    }
    return fallback;
}

struct ScrollCtx {
    float paneY = 0.0f;
    float paneH = 0.0f;
    float maxScroll = 0.0f;
    bool interactive = true;
};

void drawRowHover(ImDrawList* dl, const upix::ui::flex::Layout& fx, upix::ui::flex::Slot row,
                  const char* idKey, const ScrollCtx& sc, bool enabled = true) {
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

bool isLosslessOnlyFormat(const upix::gui::Snapshot& snap) {
    return !snap.overwrite_original &&
           (snap.format == "png" || snap.format == "gif" || snap.format == "tiff" || snap.format == "tif" ||
            snap.format == "bmp" || (snap.format == "webp" && snap.webp_lossless));
}

const char* gpuDeviceSubtitle(const upix::gui::Snapshot& snap) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    return tr(snap.gpu ? Key::SettingsGpuDeviceSub : Key::SettingsGpuDeviceDisabledSub);
}

std::string daemonSubtitle(const upix::gui::Snapshot& snap) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    std::string status = snap.daemon.label;
    if (status.empty()) {
        if (snap.daemon.loading) {
            status = tr(snap.daemon.running ? Key::DaemonStopping : Key::DaemonStarting);
        } else {
            status = tr(snap.daemon.running ? Key::DaemonReady : Key::DaemonStopped);
        }
    }
    if (snap.daemon.running && !snap.daemon.loading && snap.daemon.pid > 0) {
        status += std::format(" · PID {}", snap.daemon.pid);
    }
    const std::string tail = (snap.daemon.running && !snap.daemon.loading && snap.daemon.gpu_id >= 0)
        ? upix::i18n::fmt(Key::SettingsDaemonPinnedGpuFmt, snap.daemon.gpu_id)
        : std::string(tr(Key::SettingsDaemonSub));
    return std::format("{} — {}", status, tail);
}

int currentGpuMode(const upix::gui::Snapshot& snap) {
    if (snap.auto_multi_gpu || !snap.gpu_ids.empty()) return 1;
    if (snap.gpu_id >= 0) return 2;
    return 0;
}

std::vector<int> effectiveAutoMultiGpuIds(const upix::gui::Snapshot& snap) {
    std::vector<int> discrete;
    std::vector<int> all;
    for (const auto& d : snap.gpu_devices) {
        if (d.device_index < 0) continue;
        all.push_back(d.device_index);
        if (d.vulkan_device_type == 0) {
            discrete.push_back(d.device_index);
        }
    }
    return !discrete.empty() ? discrete : all;
}

std::string formatGpuDeviceLabel(const upix::DeviceCapability& d) {
    if (d.memory_mb >= 1024) {
        const double gb = static_cast<double>(d.memory_mb) / 1024.0;
        if (std::fabs(gb - std::round(gb)) < 0.05) {
            return std::format("{}: {} ({:.0f} GB)", d.device_index, d.name, gb);
        }
        return std::format("{}: {} ({:.1f} GB)", d.device_index, d.name, gb);
    }
    if (d.memory_mb > 0) {
        return std::format("{}: {} ({} MB)", d.device_index, d.name, d.memory_mb);
    }
    return std::format("{}: {}", d.device_index, d.name);
}

const char* idleSubtitle(const upix::gui::Snapshot& snap) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    return tr(snap.daemon.running ? Key::SettingsIdleTimeSub : Key::SettingsIdleTimeDisabledSub);
}

const char* defaultFmtSubtitle(const upix::gui::Snapshot& snap) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    return tr(snap.overwrite_original ? Key::InspectorFmtLockedTip : Key::SettingsDefaultFmtSub);
}

const char* defaultQualitySubtitle(const upix::gui::Snapshot& snap) {
    using upix::i18n::Key;
    using upix::i18n::tr;
    if (!snap.overwrite_original && snap.format == "png") {
        return tr(Key::SettingsDefaultQualityPngSub);
    }
    if (isLosslessOnlyFormat(snap)) {
        return tr(Key::SettingsDefaultQualityLosslessSub);
    }
    return tr(Key::SettingsDefaultQualitySub);
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------
struct EngineSection {
    SectionSlots sec;
    ControlRowSlots gpu;
    ControlRowSlots gpu_mode;
    ControlRowSlots gpu_device;
    upix::ui::flex::Container gpu_multi_panel;
    upix::ui::flex::Container gpu_multi_head;
    upix::ui::flex::Slot gpu_multi_title;
    upix::ui::flex::Slot gpu_multi_auto_lbl;
    upix::ui::flex::Slot gpu_multi_auto_sw;
    std::vector<upix::ui::flex::Container> gpu_item_rows;
    std::vector<upix::ui::flex::Slot> gpu_item_checks;
    std::vector<upix::ui::flex::Slot> gpu_item_labels;
    std::vector<std::string> gpu_item_texts;
    upix::ui::flex::Slot gpu_multi_footer;
    std::string gpu_multi_footer_text;
    ControlRowSlots tile;
    ControlRowSlots tta;
    ControlRowSlots daemon;
    ControlRowSlots idle;
    std::string daemonSub;
    bool multiGpuHost = false;
    int gpuMode = 0;
};

EngineSection buildEngineSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                 const upix::gui::Snapshot& snap, ImFont* sansMed) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    EngineSection out;
    out.sec = addSection(page, sansMed, tr(Key::SettingsSecEngine));
    ImFont* subFont = subFontFor(ui, sansMed);
    const float ctrlW = dp(kCtrlW);
    const float selectH = dp(kSelectH);
    const float segH = dp(ctl::geom::SEG_H_COMPACT);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float labelFs = dp(geist::type::LABEL);
    const bool jobLocked = (snap.job.phase == upix::gui::JobPhase::Running ||
                            snap.job.phase == upix::gui::JobPhase::Cancelling);
    const bool gpuCtrlEnabled = snap.gpu && !jobLocked;
    out.daemonSub = daemonSubtitle(snap);
    out.multiGpuHost = snap.gpu_devices.size() > 1;
    out.gpuMode = out.multiGpuHost ? currentGpuMode(snap) : 0;

    out.gpu = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsComputeDevice),
                            tr(Key::SettingsComputeDeviceSub), flex::Fixed(ctrlW),
                            flex::Fixed(segH));
    out.gpu_mode = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsGpuMode),
                                 tr(snap.gpu ? Key::SettingsGpuModeSub : Key::SettingsGpuDeviceDisabledSub),
                                 flex::Fixed(dp(220.0f)), flex::Fixed(segH),
                                 out.multiGpuHost, gpuCtrlEnabled);
    out.gpu_device = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsGpuDevice),
                                   gpuDeviceSubtitle(snap), flex::Fixed(ctrlW), flex::Fixed(selectH),
                                   !out.multiGpuHost || out.gpuMode == 2, gpuCtrlEnabled);

    const bool showMultiPanel = out.multiGpuHost && out.gpuMode == 1;
    out.gpu_multi_panel = out.sec.list.col({
        .padding = flex::Edges::xy(dp(14.0f), dp(12.0f)),
        .margin = flex::Edges::only(0.0f, dp(2.0f), 0.0f, dp(8.0f)),
        .gap = dp(8.0f),
        .width = flex::Grow(1.0f),
        .height = flex::Auto(),
        .visible = showMultiPanel,
    });
    if (showMultiPanel) {
        const ImVec2 headTitleSz = calcText(sansMed, smallFs, tr(Key::SettingsGpuSelectedList));
        const ImVec2 autoLblSz = calcText(subFont, labelFs, tr(Key::SettingsGpuAutoMulti));
        out.gpu_multi_head = out.gpu_multi_panel.row({
            .gap = dp(8.0f),
            .align = flex::Align::Center,
            .width = flex::Grow(1.0f),
            .height = flex::Auto().min(dp(24.0f)),
        });
        out.gpu_multi_title = out.gpu_multi_head.slot(flex::Grow(1.0f).min(dp(48.0f)),
                                                      flex::Fixed(headTitleSz.y));
        out.gpu_multi_auto_lbl = out.gpu_multi_head.slot(flex::Fixed(std::ceil(autoLblSz.x)),
                                                         flex::Fixed(autoLblSz.y));
        out.gpu_multi_auto_sw = out.gpu_multi_head.slot(flex::Fixed(dp(ctl::geom::TOGGLE_W)),
                                                        flex::Fixed(dp(ctl::geom::TOGGLE_H)));

        out.gpu_item_rows.reserve(snap.gpu_devices.size());
        out.gpu_item_checks.reserve(snap.gpu_devices.size());
        out.gpu_item_labels.reserve(snap.gpu_devices.size());
        out.gpu_item_texts.reserve(snap.gpu_devices.size());
        for (const auto& d : snap.gpu_devices) {
            std::string lbl = formatGpuDeviceLabel(d);
            const ImVec2 lsz = calcText(subFont, smallFs, lbl.c_str());
            auto itemRow = out.gpu_multi_panel.row({
                .padding = flex::Edges::xy(dp(6.0f), dp(4.0f)),
                .gap = dp(8.0f),
                .align = flex::Align::Center,
                .width = flex::Grow(1.0f),
                .height = flex::Auto().min(dp(28.0f)),
            });
            auto chk = itemRow.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
            auto txt = itemRow.slot(flex::Grow(1.0f).min(dp(48.0f)), flex::Fixed(lsz.y));
            out.gpu_item_rows.push_back(itemRow);
            out.gpu_item_checks.push_back(chk);
            out.gpu_item_labels.push_back(txt);
            out.gpu_item_texts.push_back(std::move(lbl));
        }

        const int activeWorkers = snap.auto_multi_gpu
            ? static_cast<int>(effectiveAutoMultiGpuIds(snap).size())
            : static_cast<int>(snap.gpu_ids.size());
        out.gpu_multi_footer_text = upix::i18n::fmt(Key::SettingsGpuWorkersActiveFmt, std::max(1, activeWorkers));
        const ImVec2 footSz = calcText(subFont, labelFs, out.gpu_multi_footer_text.c_str());
        out.gpu_multi_footer = out.gpu_multi_panel.slot(flex::Grow(1.0f), flex::Fixed(footSz.y));
    }

    out.tile = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsTileSize),
                             tr(Key::SettingsTileSizeSub),
                             flex::Fixed(ctrlW), flex::Fixed(selectH));
    out.tta = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsTtaMode),
                            tr(Key::SettingsTtaModeSub),
                            flex::Fixed(dp(ctl::geom::TOGGLE_W)),
                            flex::Fixed(dp(ctl::geom::TOGGLE_H)));
    out.daemon = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsDaemonTitle),
                               out.daemonSub.c_str(), flex::Fixed(dp(ctl::geom::TOGGLE_W)),
                               flex::Fixed(dp(ctl::geom::TOGGLE_H)), true, !snap.daemon.loading);
    out.idle = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsIdleTime),
                             idleSubtitle(snap),
                             flex::Fixed(ctrlW), flex::Fixed(selectH), true, snap.daemon.running);
    return out;
}

void drawEngineSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const EngineSection& s,
                       const UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                       ImFont* sansMed, const ScrollCtx& sc) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* ctlFont = ui.fontSans ? ui.fontSans : sansMed;
    const float labelFs = dp(geist::type::LABEL);

    drawSectionCard(dl, s.sec);
    drawSectionTitle(dl, sansMed, fx, s.sec.header, tr(Key::SettingsSecEngine));

    static constexpr const char* kDevLabels[2] = {"GPU", "CPU"};
    drawRowHover(dl, fx, s.gpu.row, "row-gpu", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.gpu.text, tr(Key::SettingsComputeDevice),
                 tr(Key::SettingsComputeDeviceSub));
    int devIdx = snap.gpu ? 0 : 1;
    if (ctl::segmented(dl, ImGui::GetID("seg-gpu"), fx.p0(s.gpu.control), fx.size(s.gpu.control),
                       kDevLabels, 2, devIdx, ctlFont, labelFs, false, true)) {
        app.setGpu(devIdx == 0);
    }

    if (fx.isVisible(s.gpu_mode.row)) {
        const char* kModeLabels[3] = {
            tr(Key::CommonAuto),
            tr(Key::SettingsGpuModeMulti),
            tr(Key::SettingsGpuModeSingle),
        };
        drawRowHover(dl, fx, s.gpu_mode.row, "row-gpu-mode", sc, s.gpu_mode.enabled);
        drawTitleSub(dl, sansMed, subFont, fx, s.gpu_mode.text, tr(Key::SettingsGpuMode),
                     tr(snap.gpu ? Key::SettingsGpuModeSub : Key::SettingsGpuDeviceDisabledSub),
                     s.gpu_mode.enabled);
        int modeIdx = s.gpuMode;
        if (ctl::segmented(dl, ImGui::GetID("seg-gpu-mode"), fx.p0(s.gpu_mode.control),
                           fx.size(s.gpu_mode.control), kModeLabels, 3, modeIdx, ctlFont,
                           labelFs, !s.gpu_mode.enabled, true)) {
            if (modeIdx == 0) {
                app.setGpuId(-1);
            } else if (modeIdx == 1) {
                app.setAutoMultiGpu(true);
            } else if (modeIdx == 2) {
                const int firstId = !snap.gpu_devices.empty() ? snap.gpu_devices.front().device_index : 0;
                app.setGpuId(snap.gpu_id >= 0 ? snap.gpu_id : firstId);
            }
        }
    }

    if (fx.isVisible(s.gpu_device.row)) {
        std::vector<std::string> gpuLabels;
        std::vector<int> gpuVals;
        gpuLabels.reserve(1 + snap.gpu_devices.size());
        gpuVals.reserve(1 + snap.gpu_devices.size());
        gpuLabels.emplace_back(tr(Key::CommonAuto));
        gpuVals.push_back(-1);
        for (const auto& d : snap.gpu_devices) {
            gpuLabels.push_back(formatGpuDeviceLabel(d));
            gpuVals.push_back(d.device_index);
        }
        std::vector<const char*> gpuLabelPtrs;
        gpuLabelPtrs.reserve(gpuLabels.size());
        for (const auto& lbl : gpuLabels) {
            gpuLabelPtrs.push_back(lbl.c_str());
        }
        int gpuIdx = 0;
        if (snap.gpu_id >= 0) {
            for (size_t i = 1; i < gpuVals.size(); ++i) {
                if (gpuVals[i] == snap.gpu_id) {
                    gpuIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        drawRowHover(dl, fx, s.gpu_device.row, "row-gpu-device", sc, s.gpu_device.enabled);
        drawTitleSub(dl, sansMed, subFont, fx, s.gpu_device.text, tr(Key::SettingsGpuDevice),
                     gpuDeviceSubtitle(snap), s.gpu_device.enabled);
        if (ctl::selectField(dl, ImGui::GetID("sel-gpu-device"), fx.p0(s.gpu_device.control),
                             fx.size(s.gpu_device.control), gpuLabelPtrs.data(),
                             static_cast<int>(gpuLabelPtrs.size()), gpuIdx, ctlFont,
                             s.gpu_device.enabled)) {
            app.setGpuId(gpuVals[static_cast<size_t>(gpuIdx)]);
        }
    }

    if (fx.isVisible(s.gpu_multi_panel)) {
        const auto& t = geist::tokens();
        const bool dark = geist::mode() == geist::Mode::Dark;
        const float smallFs = dp(geist::type::BODY_SMALL);
        const flex::Rect panelR = s.gpu_multi_panel.rect();
        ctl::flatSection(dl, panelR.p0(), panelR.p1(), dp(geist::radius::MD),
                         dark ? t.panelBg : t.recessed, t.outline);

        const flex::Rect headTitleR = fx.rect(s.gpu_multi_title);
        ellipsisTextCentered(dl, sansMed, smallFs, headTitleR.x, headTitleR.y, headTitleR.bottom(),
                             headTitleR.w, s.gpu_mode.enabled ? t.ink : t.mute,
                             tr(Key::SettingsGpuSelectedList));
        const flex::Rect autoLblR = fx.rect(s.gpu_multi_auto_lbl);
        ellipsisTextCentered(dl, subFont, labelFs, autoLblR.x, autoLblR.y, autoLblR.bottom(),
                             autoLblR.w, s.gpu_mode.enabled ? t.mute : t.faint,
                             tr(Key::SettingsGpuAutoMulti));

        const std::vector<int> autoIds = effectiveAutoMultiGpuIds(snap);
        bool autoMulti = snap.auto_multi_gpu;
        if (ctl::toggleSwitch(dl, ImGui::GetID("sw-auto-multi-gpu"), fx.p0(s.gpu_multi_auto_sw),
                              autoMulti, s.gpu_mode.enabled)) {
            if (autoMulti) {
                app.setAutoMultiGpu(true);
            } else {
                app.setGpuIds(autoIds);
            }
        }
        keepNavFocusInView(fx.rect(s.gpu_multi_auto_sw), sc);

        const std::vector<int>& activeIds = snap.auto_multi_gpu ? autoIds : snap.gpu_ids;
        for (size_t i = 0; i < snap.gpu_devices.size() && i < s.gpu_item_rows.size(); ++i) {
            const auto& dev = snap.gpu_devices[i];
            const flex::Rect rowR = s.gpu_item_rows[i].rect();
            const flex::Rect chkR = fx.rect(s.gpu_item_checks[i]);
            const flex::Rect lblR = fx.rect(s.gpu_item_labels[i]);
            const bool checked = std::find(activeIds.begin(), activeIds.end(), dev.device_index) != activeIds.end();

            ImGui::PushID(static_cast<int>(i));
            const ImGuiID rowId = ImGui::GetID("gpu-item-row");
            bool clicked = false;
            bool hovered = false;
            bool held = false;
            bool focused = false;
            if (s.gpu_mode.enabled && sc.interactive) {
                ImGui::SetCursorScreenPos(snapPt(rowR.p0()));
                clicked = ImGui::InvisibleButton("##gpu_chk", rowR.size());
                hovered = ImGui::IsItemHovered();
                held = ImGui::IsItemActive();
                focused = ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
                ctl::hoverCursor(hovered);
                keepNavFocusInView(rowR, sc);
            }
            const float hovT = motion::hoverFactor(ctl::detail::salt(rowId, 1), hovered);
            if (held || hovT > 0.01f) {
                ctl::hoverWashAlpha(dl, rowR.p0(), rowR.p1(), dp(geist::radius::SM),
                                    held ? 1.0f : hovT, held ? 0.10f : 0.06f);
            }

            const ImVec2 cb0 = snapPt(chkR.p0());
            const ImVec2 cb1 = snapPt(chkR.p1());
            const float cbR = dp(4.0f);
            if (checked) {
                const ImU32 fillCol = s.gpu_mode.enabled ? t.accent : t.mute;
                dl->AddRectFilled(cb0, cb1, fillCol, cbR);
                drawIcon(dl, "check", chkR.center(), dp(11.0f), t.bg, dp(1.8f));
            } else {
                dl->AddRectFilled(cb0, cb1, t.surface, cbR);
                dl->AddRect(cb0, cb1, s.gpu_mode.enabled ? t.outlineInput : t.outline, cbR, 0, hairlinePx());
            }

            const ImU32 txtCol = s.gpu_mode.enabled ? (checked ? t.ink : t.body) : t.faint;
            ellipsisTextCentered(dl, subFont, smallFs, lblR.x, lblR.y, lblR.bottom(),
                                 lblR.w, txtCol, s.gpu_item_texts[i].c_str());
            ctl::detail::focusRing(dl, rowR.p0(), rowR.p1(), dp(geist::radius::SM), focused);

            if (clicked) {
                std::vector<int> nextIds = activeIds;
                auto it = std::find(nextIds.begin(), nextIds.end(), dev.device_index);
                if (it != nextIds.end()) {
                    if (nextIds.size() > 1) {
                        nextIds.erase(it);
                    }
                } else {
                    nextIds.push_back(dev.device_index);
                }
                app.setGpuIds(nextIds);
            }
            ImGui::PopID();
        }

        const flex::Rect footR = fx.rect(s.gpu_multi_footer);
        ellipsisTextCentered(dl, subFont, labelFs, footR.x, footR.y, footR.bottom(),
                             footR.w, t.mute, s.gpu_multi_footer_text.c_str());
    }

    const char* kTileLabels[4] = {tr(Key::CommonAuto), "512", "256", "128"};
    static constexpr int kTileVals[4] = {0, 512, 256, 128};
    drawRowHover(dl, fx, s.tile.row, "row-tile", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.tile.text, tr(Key::SettingsTileSize),
                 tr(Key::SettingsTileSizeSub));
    int tileIdx = findOptionIndex(kTileVals, snap.tile_size);
    if (ctl::selectField(dl, ImGui::GetID("sel-tile"), fx.p0(s.tile.control), fx.size(s.tile.control),
                         kTileLabels, 4, tileIdx, ctlFont, true)) {
        app.setTileSize(kTileVals[tileIdx]);
    }

    const bool ttaLocked = (snap.job.phase == upix::gui::JobPhase::Running ||
                            snap.job.phase == upix::gui::JobPhase::Cancelling);
    drawRowHover(dl, fx, s.tta.row, "row-tta", sc, !ttaLocked);
    drawTitleSub(dl, sansMed, subFont, fx, s.tta.text, tr(Key::SettingsTtaMode),
                 tr(Key::SettingsTtaModeSub), !ttaLocked);
    bool ttaOn = snap.tta_mode;
    if (ctl::toggleSwitch(dl, ImGui::GetID("sw-tta"), fx.p0(s.tta.control), ttaOn, !ttaLocked)) {
        app.setTtaMode(ttaOn);
    }
    keepNavFocusInView(fx.rect(s.tta.control), sc);

    drawRowHover(dl, fx, s.daemon.row, "row-daemon", sc, s.daemon.enabled);
    drawTitleSub(dl, sansMed, subFont, fx, s.daemon.text, tr(Key::SettingsDaemonTitle),
                 s.daemonSub.c_str(), true);
    bool daemonOn = snap.daemon.running || snap.daemon.loading;
    if (ctl::toggleSwitch(dl, ImGui::GetID("sw-daemon"), fx.p0(s.daemon.control), daemonOn,
                          !snap.daemon.loading)) {
        app.toggleDaemon();
    }
    keepNavFocusInView(fx.rect(s.daemon.control), sc);

    const char* kIdleLabels[4] = {
        tr(Key::SettingsIdle5m),
        tr(Key::SettingsIdle15m),
        tr(Key::SettingsIdle30m),
        tr(Key::SettingsIdleNever),
    };
    static constexpr int kIdleVals[4] = {300, 900, 1800, 0};
    drawRowHover(dl, fx, s.idle.row, "row-idle", sc, s.idle.enabled);
    drawTitleSub(dl, sansMed, subFont, fx, s.idle.text, tr(Key::SettingsIdleTime),
                 idleSubtitle(snap), s.idle.enabled);
    int idleIdx = findOptionIndex(kIdleVals, snap.daemon.idle_secs);
    if (ctl::selectField(dl, ImGui::GetID("sel-idle"), fx.p0(s.idle.control), fx.size(s.idle.control),
                         kIdleLabels, 4, idleIdx, ctlFont, s.idle.enabled)) {
        app.setDaemonIdleSecs(kIdleVals[idleIdx]);
    }
}

// ---------------------------------------------------------------------------
// Encoding & batch
// ---------------------------------------------------------------------------
struct EncodingSection {
    SectionSlots sec;
    ControlRowSlots fmt;
    ControlRowSlots bit_depth;
    ControlRowSlots webp_lossless;
    ControlRowSlots quality;
    ControlRowSlots png_level;
    ControlRowSlots webp_method;
    ControlRowSlots chroma;
    ControlRowSlots speed;
    ControlRowSlots rec;
    ControlRowSlots force;
};

EncodingSection buildEncodingSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                     const upix::gui::Snapshot& snap, ImFont* sansMed) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    EncodingSection out;
    out.sec = addSection(page, sansMed, tr(Key::SettingsSecEncoding));
    ImFont* subFont = subFontFor(ui, sansMed);

    const bool isPng = (snap.format == "png");
    const bool isWebp = (snap.format == "webp");
    const bool isLosslessOnly = isLosslessOnlyFormat(snap);
    const bool showBitDepth = !snap.overwrite_original && upix::format_supports_16bit(snap.format);
    const bool jobLocked = (snap.job.phase == upix::gui::JobPhase::Running ||
                            snap.job.phase == upix::gui::JobPhase::Cancelling);
    const bool showChroma = !snap.overwrite_original &&
                            (snap.format == "jpg" || snap.format == "jpeg" || snap.format == "avif");
    const bool showSpeed = !snap.overwrite_original && (snap.format == "avif");
    const float ctrlW = dp(kCtrlW);
    const float selectH = dp(kSelectH);
    const float segH = dp(ctl::geom::SEG_H_COMPACT);
    const float toggleW = dp(ctl::geom::TOGGLE_W);
    const float toggleH = dp(ctl::geom::TOGGLE_H);

    out.fmt = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsDefaultFmt),
                            defaultFmtSubtitle(snap),
                            flex::Fixed(ctrlW), flex::Fixed(selectH), true, !snap.overwrite_original);
    out.bit_depth = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsBitDepth),
                                  tr(Key::SettingsBitDepthSub),
                                  flex::Fixed(ctrlW), flex::Fixed(segH), showBitDepth, !jobLocked);
    out.webp_lossless = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsWebpLossless),
                                      nullptr, flex::Fixed(toggleW), flex::Fixed(toggleH), isWebp);
    out.quality = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsDefaultQuality),
                                defaultQualitySubtitle(snap), flex::Fixed(ctrlW), flex::Fixed(selectH),
                                true, !isLosslessOnly);
    out.png_level = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsPngCompression),
                                  nullptr, flex::Fixed(ctrlW), flex::Fixed(selectH), isPng);
    out.webp_method = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsWebpEffort),
                                    nullptr, flex::Fixed(ctrlW), flex::Fixed(selectH), isWebp);
    out.chroma = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsChroma),
                               tr(Key::SettingsChromaSub),
                               flex::Fixed(ctrlW), flex::Fixed(segH), showChroma);
    out.speed = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsEncodeSpeed),
                              tr(Key::SettingsEncodeSpeedSub),
                              flex::Fixed(ctrlW), flex::Fixed(segH), showSpeed);
    out.rec = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsRecursive),
                            tr(Key::SettingsRecursiveSub),
                            flex::Fixed(toggleW), flex::Fixed(toggleH));
    out.force = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsForce),
                              tr(Key::SettingsForceSub), flex::Fixed(toggleW),
                              flex::Fixed(toggleH));
    return out;
}

void drawEncodingSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const EncodingSection& s,
                         const UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                         ImFont* sansMed, const ScrollCtx& sc) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;
    ImFont* subFont = subFontFor(ui, sansMed);
    ImFont* ctlFont = ui.fontSans ? ui.fontSans : sansMed;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansMed;
    const float labelFs = dp(geist::type::LABEL);

    drawSectionCard(dl, s.sec);
    drawSectionTitle(dl, sansMed, fx, s.sec.header, tr(Key::SettingsSecEncoding));

    const char* kFmtLabels[8] = {tr(Key::CommonFollow), "PNG", "JPEG", "WebP", "GIF", "AVIF", "TIFF", "BMP"};
    static constexpr const char* kFmtVals[8] = {"", "png", "jpg", "webp", "gif", "avif", "tiff", "bmp"};
    drawRowHover(dl, fx, s.fmt.row, "row-fmt", sc, s.fmt.enabled);
    drawTitleSub(dl, sansMed, subFont, fx, s.fmt.text, tr(Key::SettingsDefaultFmt),
                 defaultFmtSubtitle(snap), s.fmt.enabled);
    int fmtIdx = 0;
    if (!snap.overwrite_original) {
        const std::string_view curFmt = (snap.format == "tif") ? std::string_view("tiff") : std::string_view(snap.format);
        for (int i = 0; i < 8; ++i) {
            if (curFmt == kFmtVals[i]) fmtIdx = i;
        }
    }
    const bool fmtChanged = ctl::selectField(dl, ImGui::GetID("sel-fmt"), fx.p0(s.fmt.control), fx.size(s.fmt.control),
                                             kFmtLabels, 8, fmtIdx, ctlFont, s.fmt.enabled);
    if (snap.overwrite_original) {
        const flex::Rect fr = fx.rect(s.fmt.control);
        ctl::tooltip(dl, ImGui::GetID("settings_fmt_locked_tip"), fr.p0(), fr.p1(),
                     tr(Key::InspectorFmtLockedTip), ctlFont,
                     sc.interactive && ctl::mouseIn(fr.p0(), fr.p1()), false);
    }
    if (fmtChanged && !snap.overwrite_original) {
        app.setFormat(kFmtVals[fmtIdx]);
    }

    if (fx.isVisible(s.bit_depth.row)) {
        const char* kBitDepthLabels[3] = {
            tr(Key::CommonAuto),
            tr(Key::BitDepth8),
            tr(Key::BitDepth16),
        };
        static constexpr upix::BitDepth kBitDepthVals[3] = {
            upix::BitDepth::Auto,
            upix::BitDepth::Bit8,
            upix::BitDepth::Bit16,
        };
        drawRowHover(dl, fx, s.bit_depth.row, "row-bit-depth", sc, s.bit_depth.enabled);
        drawTitleSub(dl, sansMed, subFont, fx, s.bit_depth.text, tr(Key::SettingsBitDepth),
                     tr(Key::SettingsBitDepthSub), s.bit_depth.enabled);
        int bdIdx = (snap.bit_depth == upix::BitDepth::Bit8) ? 1
                  : (snap.bit_depth == upix::BitDepth::Bit16 ? 2 : 0);
        if (ctl::segmented(dl, ImGui::GetID("seg-bit-depth"), fx.p0(s.bit_depth.control),
                           fx.size(s.bit_depth.control), kBitDepthLabels, 3, bdIdx, ctlFont,
                           labelFs, !s.bit_depth.enabled, true)) {
            app.setBitDepth(kBitDepthVals[bdIdx]);
        }
    }

    if (fx.isVisible(s.webp_lossless.row)) {
        drawRowHover(dl, fx, s.webp_lossless.row, "row-webp-lossless", sc);
        drawTitleSub(dl, sansMed, subFont, fx, s.webp_lossless.text, tr(Key::SettingsWebpLossless), nullptr);
        bool lossless = snap.webp_lossless;
        if (ctl::toggleSwitch(dl, ImGui::GetID("sw-webp-lossless"), fx.p0(s.webp_lossless.control), lossless)) {
            app.setWebpLossless(lossless);
        }
        keepNavFocusInView(fx.rect(s.webp_lossless.control), sc);
    }

    if (fx.isVisible(s.quality.row)) {
        drawRowHover(dl, fx, s.quality.row, "row-quality", sc, s.quality.enabled);
        drawTitleSub(dl, sansMed, subFont, fx, s.quality.text, tr(Key::SettingsDefaultQuality),
                     defaultQualitySubtitle(snap), s.quality.enabled);
        const flex::Rect cr = fx.rect(s.quality.control);
        const float kInputW = dp(56.0f);
        const float kGap = dp(8.0f);
        const float kInputH = dp(28.0f);
        const float sliderW = std::max(dp(60.0f), cr.w - kInputW - kGap);
        const ImVec2 sp(cr.x, cr.y + (cr.h - dp(ctl::geom::SLIDER_H)) * 0.5f);
        const ImVec2 ip(cr.right() - kInputW, cr.y + (cr.h - kInputH) * 0.5f);
        int q = snap.quality;
        if (ctl::slider(dl, ImGui::GetID("qs-quality"), sp, sliderW, q, 1, 100, s.quality.enabled)) {
            app.setQuality(q);
        }
        if (ctl::qualityInput(dl, ImGui::GetID("qi-quality"), ip, q, 1, 100, monoFont,
                              s.quality.enabled)) {
            app.setQuality(q);
        }
        keepNavFocusInView(cr, sc);
    }

    if (fx.isVisible(s.png_level.row)) {
        const char* kPngLabels[11] = {
            tr(Key::CommonAuto), "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
        };
        static constexpr int kPngVals[11] = {-1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        drawRowHover(dl, fx, s.png_level.row, "row-png-level", sc);
        drawTitleSub(dl, sansMed, subFont, fx, s.png_level.text, tr(Key::SettingsPngCompression), nullptr);
        int pngIdx = findOptionIndex(kPngVals, snap.png_level, 0);
        if (ctl::selectField(dl, ImGui::GetID("sel-png-level"), fx.p0(s.png_level.control),
                             fx.size(s.png_level.control), kPngLabels, 11, pngIdx, ctlFont, true)) {
            app.setPngLevel(kPngVals[pngIdx]);
        }
    }

    if (fx.isVisible(s.webp_method.row)) {
        const char* kEffortLabels[4] = {
            tr(Key::CommonAuto),
            tr(Key::SettingsSpeedFast),
            tr(Key::SettingsSpeedBalanced),
            tr(Key::SettingsSpeedFine),
        };
        static constexpr int kEffortVals[4] = {-1, 0, 4, 6};
        drawRowHover(dl, fx, s.webp_method.row, "row-webp-method", sc);
        drawTitleSub(dl, sansMed, subFont, fx, s.webp_method.text, tr(Key::SettingsWebpEffort), nullptr);
        int effortIdx = (snap.webp_method < 0) ? 0
                      : (snap.webp_method <= 2 ? 1 : (snap.webp_method <= 4 ? 2 : 3));
        if (ctl::selectField(dl, ImGui::GetID("sel-webp-method"), fx.p0(s.webp_method.control),
                             fx.size(s.webp_method.control), kEffortLabels, 4, effortIdx, ctlFont, true)) {
            app.setWebpMethod(kEffortVals[effortIdx]);
        }
    }

    if (fx.isVisible(s.chroma.row)) {
        drawRowHover(dl, fx, s.chroma.row, "row-chroma", sc);
        drawTitleSub(dl, sansMed, subFont, fx, s.chroma.text, tr(Key::SettingsChroma),
                     tr(Key::SettingsChromaSub));
        if (snap.format == "jpg" || snap.format == "jpeg") {
            static constexpr const char* kJpegChromaLabels[3] = {"4:2:0", "4:2:2", "4:4:4"};
            static constexpr int kJpegChromaVals[3] = {420, 422, 444};
            int cIdx = (snap.jpeg_subsampling == 444) ? 2 : (snap.jpeg_subsampling == 422 ? 1 : 0);
            if (ctl::segmented(dl, ImGui::GetID("seg-jpeg-chroma"), fx.p0(s.chroma.control),
                               fx.size(s.chroma.control), kJpegChromaLabels, 3, cIdx, monoFont,
                               labelFs, false, true)) {
                app.setJpegSubsampling(kJpegChromaVals[cIdx]);
            }
        } else {
            static constexpr const char* kAvifChromaLabels[2] = {"4:2:0", "4:4:4"};
            static constexpr int kAvifChromaVals[2] = {420, 444};
            int cIdx = (snap.avif_subsampling == 444) ? 1 : 0;
            if (ctl::segmented(dl, ImGui::GetID("seg-avif-chroma"), fx.p0(s.chroma.control),
                               fx.size(s.chroma.control), kAvifChromaLabels, 2, cIdx, monoFont,
                               labelFs, false, true)) {
                app.setAvifSubsampling(kAvifChromaVals[cIdx]);
            }
        }
    }

    if (fx.isVisible(s.speed.row)) {
        const char* kSpeedLabels[3] = {
            tr(Key::SettingsSpeedFine),
            tr(Key::SettingsSpeedBalanced),
            tr(Key::SettingsSpeedFast),
        };
        static constexpr int kSpeedVals[3] = {4, 6, 8};
        drawRowHover(dl, fx, s.speed.row, "row-speed", sc);
        drawTitleSub(dl, sansMed, subFont, fx, s.speed.text, tr(Key::SettingsEncodeSpeed),
                     tr(Key::SettingsEncodeSpeedSub));
        int sIdx = findOptionIndex(kSpeedVals, snap.avif_speed, 1);
        if (ctl::segmented(dl, ImGui::GetID("seg-speed"), fx.p0(s.speed.control),
                           fx.size(s.speed.control), kSpeedLabels, 3, sIdx, ctlFont,
                           labelFs, false, true)) {
            app.setAvifSpeed(kSpeedVals[sIdx]);
        }
    }

    drawRowHover(dl, fx, s.rec.row, "row-rec", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.rec.text, tr(Key::SettingsRecursive),
                 tr(Key::SettingsRecursiveSub));
    bool rec = snap.recursive;
    if (ctl::toggleSwitch(dl, ImGui::GetID("sw-rec"), fx.p0(s.rec.control), rec)) {
        app.setRecursive(rec);
    }
    keepNavFocusInView(fx.rect(s.rec.control), sc);

    drawRowHover(dl, fx, s.force.row, "row-force", sc);
    drawTitleSub(dl, sansMed, subFont, fx, s.force.text, tr(Key::SettingsForce),
                 tr(Key::SettingsForceSub));
    bool skipUpscaled = !snap.force;
    if (ctl::toggleSwitch(dl, ImGui::GetID("sw-force"), fx.p0(s.force.control), skipUpscaled)) {
        app.setForce(!skipUpscaled);
    }
    keepNavFocusInView(fx.rect(s.force.control), sc);
}

// ---------------------------------------------------------------------------
// Appearance & behavior
// ---------------------------------------------------------------------------
struct AppearanceSection {
    SectionSlots sec;
    ControlRowSlots language;
    ControlRowSlots theme;
    ControlRowSlots motion;
};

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

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------
struct DiagnosticsSection {
    SectionSlots sec;
    upix::ui::flex::Container actionRow;
    TitleSubSlots actionText;
    upix::ui::flex::Slot copyBtn;
    upix::ui::flex::Slot openBtn;
    upix::ui::flex::Container logsWrap;
    upix::ui::flex::Container discRow;
    upix::ui::flex::Slot discIcon;
    upix::ui::flex::Slot discLabel;
    upix::ui::flex::Container logWell;
    std::string recentLabel;
    float lineH = 0.0f;
    float boxPadY = 0.0f;
    float totalLogH = 0.0f;
};

DiagnosticsSection buildDiagnosticsSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                           ImFont* sansMed) {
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
        .visible = gDiagLogsExpanded,
    });
    return out;
}

void drawDiagnosticsSection(ImDrawList* dl, const upix::ui::flex::Layout& fx,
                            const DiagnosticsSection& s, const UiViewState& ui,
                            upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                            ImFont* sansMed, const ScrollCtx& sc) {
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

    // Collapsible disclosure trigger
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
    drawIcon(dl, gDiagLogsExpanded ? "chevron-down" : "chevron-right",
             fx.rect(s.discIcon).center(), dp(14.0f), iconCol, dp(1.5f));
    const flex::Rect dlr = fx.rect(s.discLabel);
    ellipsisTextCentered(dl, subFont, smallFs, dlr.x, dlr.y, dlr.bottom(), dlr.w,
                         discInk, s.recentLabel.c_str());
    ctl::detail::focusRing(dl, discR.p0(), discR.p1(), dp(geist::radius::MD), discHit.focused);
    if (discHit.clicked) {
        gDiagLogsExpanded = !gDiagLogsExpanded;
    }
    keepNavFocusInView(discR, sc);

    if (!gDiagLogsExpanded || !fx.isVisible(s.logWell)) {
        gDiagWellLastScrollable = false;
        return;
    }

    const flex::Rect bodyR = s.logWell.rect();
    const ImU32 drawerBg = dark ? t.panelBg : t.recessed;
    ctl::flatSection(dl, bodyR.p0(), bodyR.p1(), dp(geist::radius::MD), drawerBg, t.outline);

    const float maxLogScroll = std::max(0.0f, s.totalLogH - bodyR.h);
    const float curScroll = std::clamp(gDiagLogScroll, 0.0f, maxLogScroll);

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
                     gDiagLogScroll, gDiagLogScrollTarget, s.totalLogH);

    gDiagWellLastRect = bodyR;
    gDiagWellLastScrollable = (maxLogScroll > 0.0f);

    const ImGuiIO& io = ImGui::GetIO();
    if (sc.interactive && ctl::mouseIn(bodyR.p0(), bodyR.p1()) && io.MouseWheel != 0.0f &&
        maxLogScroll > 0.0f) {
        gDiagLogScrollTarget = std::clamp(gDiagLogScrollTarget - io.MouseWheel * dp(28.0f),
                                          0.0f, maxLogScroll);
    } else {
        gDiagLogScrollTarget = std::clamp(gDiagLogScrollTarget, 0.0f, maxLogScroll);
    }
    gDiagLogScroll = std::clamp(
        motion::smoothScroll(ImGui::GetID("settings.diag_log_scroll"), gDiagLogScrollTarget),
        0.0f, maxLogScroll);
}

// ---------------------------------------------------------------------------
// Storage & about
// ---------------------------------------------------------------------------
struct AboutSection {
    SectionSlots sec;
    upix::ui::flex::Container dirRow;
    TitleSubSlots dirText;
    upix::ui::flex::Slot dirBtn;
    upix::ui::flex::Container dirWell;
    upix::ui::flex::Slot dirIcon;
    upix::ui::flex::Slot dirPath;
    upix::ui::flex::Container aboutRow;
    upix::ui::flex::Slot aboutTitle;
    upix::ui::flex::Slot aboutVer;
    std::string verStr;
};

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

} // namespace

void renderSettingsPage(ImDrawList* /*dl*/, ImVec2 winSize, UiViewState& ui,
                        upix::gui::AppState& app, const upix::gui::Snapshot& snap) {
    using namespace upix::ui;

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
    const bool overDiagWell = gDiagLogsExpanded && gDiagWellLastScrollable &&
                              ctl::mouseIn(gDiagWellLastRect.p0(), gDiagWellLastRect.p1());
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
    const DiagnosticsSection secDiagnostics = buildDiagnosticsSection(page, ui, sansMed);
    const AboutSection secAbout = buildAboutSection(page, ui, snap, sansMed);

    const flex::Rect pageRect = fx.solveWidth(ImVec2(colX, paneY + pagePad - gScroll), colW);
    gContentH = pageRect.h + pagePad * 2.0f;
    const ScrollCtx sc{paneY, paneH, std::max(0.0f, gContentH - paneH), !modal && !ctl::menuLayerActive()};

    cdl->PushClipRect(ImVec2(paneX, paneY), winSize, true);

    drawEngineSection(cdl, fx, secEngine, ui, app, snap, sansMed, sc);
    drawEncodingSection(cdl, fx, secEncoding, ui, app, snap, sansMed, sc);
    drawAppearanceSection(cdl, fx, secAppearance, ui, app, snap, sansMed, sc);
    drawDiagnosticsSection(cdl, fx, secDiagnostics, ui, app, snap, sansMed, sc);
    drawAboutSection(cdl, fx, secAbout, ui, snap, sansMed, sc);

    cdl->PopClipRect();

    ctl::scrollThumb(cdl, ImGui::GetID("settings.thumb"), ImVec2(paneX, paneY), ImVec2(paneX + paneW, paneY + paneH), gScroll, gScrollTarget, gContentH);

    ImGui::EndChild();
    ImGui::PopStyleVar(1);
}

} // namespace upix::views
