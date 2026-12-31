// views/settings/engine.cpp — Engine & GPU section for Settings.
#include "views/settings/internal.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace upix::views::detail::settings {
namespace {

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

} // namespace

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
    const bool showGpuDeviceRow = !out.multiGpuHost || out.gpuMode == 2;
    out.showGpuDetectBtn = showGpuDeviceRow && !snap.gpu_devices_probed && snap.gpu_devices.empty();
    if (out.showGpuDetectBtn) {
        const char* detectLbl = tr(snap.gpu_devices_loading ? Key::SettingsGpuDetecting : Key::SettingsGpuDetect);
        const ImVec2 detectSz = calcText(subFont, smallFs, detectLbl);
        const float detectBtnW = std::max(dp(64.0f), std::ceil(detectSz.x) + dp(20.0f));
        auto r = out.sec.list.row({
            .padding = flex::Edges::xy(0.0f, dp(kRowPadY)),
            .gap = dp(ctl::geom::ROW_GAP),
            .align = flex::Align::Center,
            .width = flex::Grow(1.0f),
            .height = flex::Auto().min(dp(kRowMinH)),
            .visible = showGpuDeviceRow,
        });
        auto text = addTitleSubCol(r, sansMed, subFont, tr(Key::SettingsGpuDevice), gpuDeviceSubtitle(snap));
        auto ctrlGroup = r.row({
            .gap = dp(8.0f),
            .align = flex::Align::Center,
            .width = flex::Auto(),
            .height = flex::Fixed(selectH),
        });
        out.gpu_detect_btn = ctrlGroup.slot(flex::Fixed(detectBtnW), flex::Fixed(selectH), flex::AlignSelf::Center);
        auto selSlot = ctrlGroup.slot(flex::Fixed(ctrlW), flex::Fixed(selectH), flex::AlignSelf::Center);
        out.gpu_device = {r, text, selSlot, gpuCtrlEnabled};
    } else {
        out.gpu_device = addControlRow(out.sec.list, sansMed, subFont, tr(Key::SettingsGpuDevice),
                                       gpuDeviceSubtitle(snap), flex::Fixed(ctrlW), flex::Fixed(selectH),
                                       showGpuDeviceRow, gpuCtrlEnabled);
    }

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
        gpuLabels.reserve(2 + snap.gpu_devices.size());
        gpuVals.reserve(2 + snap.gpu_devices.size());
        gpuLabels.emplace_back(tr(Key::CommonAuto));
        gpuVals.push_back(-1);
        for (const auto& d : snap.gpu_devices) {
            gpuLabels.push_back(formatGpuDeviceLabel(d));
            gpuVals.push_back(d.device_index);
        }
        int gpuIdx = 0;
        if (snap.gpu_id >= 0) {
            bool found = false;
            for (size_t i = 1; i < gpuVals.size(); ++i) {
                if (gpuVals[i] == snap.gpu_id) {
                    gpuIdx = static_cast<int>(i);
                    found = true;
                    break;
                }
            }
            if (!found) {
                gpuLabels.push_back(upix::i18n::fmt(Key::SettingsGpuSavedSingleFmt, snap.gpu_id));
                gpuVals.push_back(snap.gpu_id);
                gpuIdx = static_cast<int>(gpuLabels.size() - 1);
            }
        } else if (!s.multiGpuHost && snap.auto_multi_gpu) {
            gpuLabels.emplace_back(tr(Key::SettingsGpuSavedAutoMulti));
            gpuVals.push_back(-2);
            gpuIdx = static_cast<int>(gpuLabels.size() - 1);
        } else if (!s.multiGpuHost && !snap.gpu_ids.empty()) {
            std::string idList;
            for (size_t i = 0; i < snap.gpu_ids.size(); ++i) {
                if (i > 0) idList += ", ";
                idList += std::format("#{}", snap.gpu_ids[i]);
            }
            gpuLabels.push_back(upix::i18n::fmt(Key::SettingsGpuSavedMultiListFmt, idList));
            gpuVals.push_back(-2);
            gpuIdx = static_cast<int>(gpuLabels.size() - 1);
        }
        std::vector<const char*> gpuLabelPtrs;
        gpuLabelPtrs.reserve(gpuLabels.size());
        for (const auto& lbl : gpuLabels) {
            gpuLabelPtrs.push_back(lbl.c_str());
        }
        drawRowHover(dl, fx, s.gpu_device.row, "row-gpu-device", sc, s.gpu_device.enabled);
        drawTitleSub(dl, sansMed, subFont, fx, s.gpu_device.text, tr(Key::SettingsGpuDevice),
                     gpuDeviceSubtitle(snap), s.gpu_device.enabled);
        if (s.showGpuDetectBtn && s.gpu_detect_btn.valid()) {
            const float smallFs = dp(geist::type::BODY_SMALL);
            const char* detectLbl = tr(snap.gpu_devices_loading ? Key::SettingsGpuDetecting : Key::SettingsGpuDetect);
            const bool detectEnabled = s.gpu_device.enabled && !snap.gpu_devices_loading;
            if (ctl::secondaryButton(dl, ImGui::GetID("btn-gpu-detect"), detectLbl, subFont,
                                     fx.p0(s.gpu_detect_btn), fx.p1(s.gpu_detect_btn), nullptr,
                                     detectEnabled, false, smallFs)) {
                app.ensureGpuDevicesLoaded();
            }
            keepNavFocusInView(fx.rect(s.gpu_detect_btn), sc);
        }
        bool gpuSelectOpened = false;
        if (ctl::selectField(dl, ImGui::GetID("sel-gpu-device"), fx.p0(s.gpu_device.control),
                             fx.size(s.gpu_device.control), gpuLabelPtrs.data(),
                             static_cast<int>(gpuLabelPtrs.size()), gpuIdx, ctlFont,
                             s.gpu_device.enabled, dp(geist::type::BODY_SMALL), &gpuSelectOpened)) {
            const int chosen = gpuVals[static_cast<size_t>(gpuIdx)];
            if (chosen >= -1) {
                app.setGpuId(chosen);
            }
        }
        keepNavFocusInView(fx.rect(s.gpu_device.control), sc);
        if (gpuSelectOpened && snap.gpu && !snap.gpu_devices_probed && snap.gpu_devices.empty()) {
            app.ensureGpuDevicesLoaded();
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

        const std::vector<int>& activeIds = snap.auto_multi_gpu ? autoIds : snap.gpu_ids.vec();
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

} // namespace upix::views::detail::settings
