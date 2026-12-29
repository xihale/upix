// views/workbench/stage_overlays.cpp — Stage empty dropzone, zoom capsule, telemetry & error overlays.
#include "views/workbench/internal.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>

namespace upix::views::detail {
inline namespace wb {

namespace {

void drawFloatShadowNoBorder(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius, ImU32 fill) {
    using namespace upix::ui;
    const bool dark = geist::mode() == geist::Mode::Dark;
    p0 = snapPt(p0);
    p1 = snapPt(p1);
    if (dark) {
        ctl::detail::drawOuter(dl, p0, p1, radius, ctl::shadowBlack(4.0f, 12.0f, 0.0f, 0.50f));
        ctl::detail::drawOuter(dl, p0, p1, radius, ctl::shadowBlack(12.0f, 32.0f, -4.0f, 0.80f));
    } else {
        ctl::detail::drawOuter(dl, p0, p1, radius, ctl::shadowBlack(2.0f, 2.0f, 0.0f, 0.02f));
        ctl::detail::drawOuter(dl, p0, p1, radius, ctl::shadowBlack(8.0f, 16.0f, -4.0f, 0.12f));
    }
    dl->AddRectFilled(p0, p1, fill, radius);
}

} // namespace

void drawDashedRoundedRect(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float radius,
                           ImU32 col, float thickness, float dashLen, float gapLen) {
    if (!dl || (col >> IM_COL32_A_SHIFT) == 0) return;
    p0 = upix::ui::snapPt(p0);
    p1 = upix::ui::snapPt(p1);
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    if (w <= 2.0f || h <= 2.0f) return;

    const float r = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
    constexpr float kPi = 3.14159265358979323846f;
    constexpr int kArcSteps = 6;

    static std::vector<ImVec2> pts;
    static std::vector<float> cum;
    pts.clear();
    pts.reserve(4 * (kArcSteps + 1) + 1);
    auto addArc = [&](float cx, float cy, float a0, float a1) {
        for (int i = 0; i <= kArcSteps; ++i) {
            const float a = a0 + (a1 - a0) * (static_cast<float>(i) / static_cast<float>(kArcSteps));
            pts.emplace_back(cx + std::cos(a) * r, cy + std::sin(a) * r);
        }
    };
    if (r > 0.5f) {
        addArc(p1.x - r, p0.y + r, -kPi * 0.5f, 0.0f);
        addArc(p1.x - r, p1.y - r, 0.0f, kPi * 0.5f);
        addArc(p0.x + r, p1.y - r, kPi * 0.5f, kPi);
        addArc(p0.x + r, p0.y + r, kPi, kPi * 1.5f);
    } else {
        pts.push_back(ImVec2(p1.x, p0.y));
        pts.push_back(ImVec2(p1.x, p1.y));
        pts.push_back(ImVec2(p0.x, p1.y));
        pts.push_back(ImVec2(p0.x, p0.y));
    }
    pts.push_back(pts.front());

    cum.assign(pts.size(), 0.0f);
    for (size_t i = 1; i < pts.size(); ++i) {
        const float dx = pts[i].x - pts[i - 1].x;
        const float dy = pts[i].y - pts[i - 1].y;
        cum[i] = cum[i - 1] + std::sqrt(dx * dx + dy * dy);
    }
    const float totalLen = cum.back();
    if (totalLen <= 1.0f) return;

    auto sampleAt = [&](float dist, size_t& hintIdx) -> ImVec2 {
        while (hintIdx + 1 < cum.size() && cum[hintIdx + 1] < dist) {
            ++hintIdx;
        }
        const float s0 = cum[hintIdx];
        const float s1 = cum[std::min(hintIdx + 1, cum.size() - 1)];
        const float seg = s1 - s0;
        if (seg <= 1.0e-4f) return pts[hintIdx];
        const float u = std::clamp((dist - s0) / seg, 0.0f, 1.0f);
        const ImVec2& a = pts[hintIdx];
        const ImVec2& b = pts[hintIdx + 1];
        return ImVec2(a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u);
    };

    const float step = std::max(2.0f, dashLen + gapLen);
    size_t idx = 0;
    for (float s = 0.0f; s < totalLen; s += step) {
        const float e = std::min(totalLen, s + dashLen);
        if (e - s < 0.5f) break;
        dl->PathClear();
        size_t curIdx = idx;
        dl->PathLineTo(sampleAt(s, curIdx));
        while (curIdx + 1 < cum.size() && cum[curIdx + 1] < e) {
            ++curIdx;
            dl->PathLineTo(pts[curIdx]);
        }
        size_t endIdx = curIdx;
        dl->PathLineTo(sampleAt(e, endIdx));
        dl->PathStroke(col, 0, thickness);
        idx = curIdx;
    }
}

const char* inferInputFormatLabel(const upix::gui::InputItem* active) {
    if (!active || active->is_dir) {
        return "";
    }
    auto extractExtLabel = [](const std::string& src) -> const char* {
        if (src.empty() || src.starts_with("__fixture")) return "";
        const size_t slash = src.find_last_of("/\\");
        const std::string_view base = (slash == std::string::npos)
            ? std::string_view(src)
            : std::string_view(src).substr(slash + 1);
        const size_t dot = base.rfind('.');
        if (dot == std::string_view::npos || dot + 1 >= base.size()) return "";
        const std::string_view ext = base.substr(dot + 1);
        auto eqi = [](std::string_view a, std::string_view b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (static_cast<char>(std::tolower(static_cast<unsigned char>(a[i]))) != b[i]) return false;
            }
            return true;
        };
        if (eqi(ext, "png")) return "PNG";
        if (eqi(ext, "jpg") || eqi(ext, "jpeg")) return "JPEG";
        if (eqi(ext, "webp")) return "WebP";
        if (eqi(ext, "gif")) return "GIF";
        if (eqi(ext, "avif")) return "AVIF";
        if (eqi(ext, "tif") || eqi(ext, "tiff")) return "TIFF";
        if (eqi(ext, "bmp")) return "BMP";
        return "";
    };
    if (const char* fromPath = extractExtLabel(active->path); fromPath[0] != '\0') {
        return fromPath;
    }
    return extractExtLabel(active->name);
}

int modelScaleFor(const upix::gui::Snapshot& snap) {
    for (const auto& m : snap.installed) {
        if (m.name == snap.model) return std::max(1, m.scale);
    }
    for (const auto& m : snap.remote) {
        if (m.name == snap.model) return std::max(1, m.scale);
    }
    return 4;
}

double effectiveScaleFor(const upix::gui::Snapshot& snap, int inW, int inH, int outW, int outH) {
    if (inW > 0 && inH > 0 && outW > 0 && outH > 0) {
        const double ratio = std::sqrt(
            (static_cast<double>(outW) * static_cast<double>(outH)) /
            (static_cast<double>(inW) * static_cast<double>(inH)));
        if (std::isfinite(ratio) && ratio > 0.0) {
            return ratio;
        }
    }
    if (snap.output_size_mode == "scale" && snap.output_scale > 0.0) {
        return snap.output_scale;
    }
    const int base = modelScaleFor(snap);
    if (inW > 0 && inH > 0 && snap.output_size_mode == "custom" &&
        (snap.output_width > 0 || snap.output_height > 0)) {
        upix::ProcessingConfig cfg;
        cfg.double_upscale = snap.double_upscale;
        cfg.output_width = snap.output_width;
        cfg.output_height = snap.output_height;
        if (const auto resolved = upix::resolve_output_dimensions(inW, inH, base, cfg);
            resolved.has_value() && std::isfinite(resolved->effective_scale) && resolved->effective_scale > 0.0) {
            return resolved->effective_scale;
        }
    }
    return snap.double_upscale
        ? static_cast<double>(base) * static_cast<double>(base)
        : static_cast<double>(base);
}

void renderEmptyDropzone(ImDrawList* dl, const upix::ui::flex::Rect& stageRect,
                         const UiViewState& ui, upix::gui::AppState& app,
                         const upix::gui::Snapshot& snap, SDL_Window* window,
                         DialogBridge* dlgFiles, DialogBridge* dlgFolder, bool modal) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float subFs = dp(geist::type::SUBHEADING);
    const float spSm = dp(geist::space::SM);
    const float spXxxl = dp(geist::space::XXXL);
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);

    const float cardW = std::min(dp(460.0f), std::max(dp(240.0f), stageRect.w - spXxxl * 1.5f));
    const float cardH = std::min(dp(248.0f), std::max(dp(176.0f), stageRect.h - spXxxl - dp(36.0f)));

    using upix::i18n::Key;
    using upix::i18n::tr;
    const char* dropTitle = tr(Key::WbDropTitle);
    const char* filesLabel = tr(Key::WbSelectImages);
    const char* folderLabel = tr(Key::WbSelectFolder);
    const char* recLabel = tr(Key::WbIncludeSubfolders);

    const ImVec2 titleSz = calcText(mediumFont, subFs, dropTitle);
    const ImVec2 recSz = calcText(sansFont, smallFs, recLabel);
    const ImVec2 filesSz = calcText(mediumFont, bodyFs, filesLabel);
    const ImVec2 folderSz = calcText(sansFont, bodyFs, folderLabel);
    const float btnH = std::max(dp(ctl::geom::BTN_H), std::ceil(filesSz.y) + dp(14.0f));
    const float innerW = std::max(dp(140.0f), cardW - spXxxl);
    const float filesBtnW = std::min(innerW, std::max(dp(108.0f), std::ceil(filesSz.x) + dp(32.0f)));
    const float folderBtnW = std::min(innerW, std::max(dp(120.0f), std::ceil(folderSz.x) + dp(32.0f)));

    static flex::Context dzCtx;
    flex::Layout fx(dzCtx);
    auto stageBox = fx.col({
        .gap = dp(12.0f),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    auto card = stageBox.col({
        .padding = flex::Edges::xy(dp(geist::space::XL), dp(geist::space::LG)),
        .gap = dp(14.0f),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(cardW),
        .height = flex::Fixed(cardH),
    });
    const float iconBox = dp(44.0f);
    const flex::Slot iconSlot = card.slot(flex::Fixed(iconBox), flex::Fixed(iconBox));
    const flex::Slot titleSlot = card.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(titleSz.y),
        .alignSelf = flex::AlignSelf::Stretch,
    });
    auto btnRow = card.row({
        .margin = flex::Edges::only(0.0f, dp(2.0f), 0.0f, 0.0f),
        .gap = spSm,
        .rowGap = spSm,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Stretch,
        .wrap = flex::Wrap::Wrap,
    });
    const flex::Slot btnFilesSlot = btnRow.slot(flex::Fixed(filesBtnW), flex::Fixed(btnH));
    const flex::Slot btnFolderSlot = btnRow.slot(flex::Fixed(folderBtnW), flex::Fixed(btnH));
    auto recRow = stageBox.row({
        .gap = spSm,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    const flex::Slot recLblSlot = recRow.slot(flex::Shrink(textBasis(recSz.x), 1.0f).min(dp(40.0f)), flex::Fixed(recSz.y));
    const flex::Slot recSwSlot = recRow.slot(flex::Fixed(dp(ctl::geom::TOGGLE_W)), flex::Fixed(dp(ctl::geom::TOGGLE_H)));

    fx.solve(stageRect);

    const flex::Rect cardR = fx.rect(card);
    const flex::Rect iconR = fx.rect(iconSlot);
    const flex::Rect titleR = fx.rect(titleSlot);
    const flex::Rect btnFilesR = fx.rect(btnFilesSlot);
    const flex::Rect btnFolderR = fx.rect(btnFolderSlot);
    const flex::Rect recLblR = fx.rect(recLblSlot);
    const flex::Rect recSwR = fx.rect(recSwSlot);

    dl->PushClipRect(stageRect.p0(), stageRect.p1(), true);

    const bool dark = (geist::mode() == geist::Mode::Dark);
    const bool overChildBtn = ctl::mouseIn(btnFilesR.p0(), btnFilesR.p1()) ||
                              ctl::mouseIn(btnFolderR.p0(), btnFolderR.p1());

    bool cardBgClicked = false;
    bool cardBgHov = false;
    if (!modal) {
        ImGui::SetCursorScreenPos(snapPt(cardR.p0()));
        ImGui::SetNextItemAllowOverlap();
        cardBgClicked = ImGui::InvisibleButton("##empty_dz_card", cardR.size());
        cardBgHov = ctl::mouseIn(cardR.p0(), cardR.p1()) && !overChildBtn;
        ctl::hoverCursor(ImGui::IsItemHovered() && !overChildBtn);
    }
    const float hovT = motion::hoverFactor(ImGui::GetID("##empty_dz_hov"), cardBgHov);

    const ImVec2 c0 = snapPt(cardR.p0());
    const ImVec2 c1 = snapPt(cardR.p1());
    dl->AddRectFilled(c0, c1, motion::mix(t.dropzoneBg, t.container, hovT), rLg);
    const ImU32 dzBorder = motion::mix(t.dropzoneBorder, t.outlineStrong, hovT);
    drawDashedRoundedRect(dl, c0, c1, rLg, dzBorder, hairlinePx(), dp(6.0f), dp(4.0f));

    // 44x44dp rounded r:6 icon badge
    const ImVec2 ib0 = snapPt(iconR.p0());
    const ImVec2 ib1 = snapPt(iconR.p1());
    dl->AddRectFilled(ib0, ib1, motion::mix(t.surface, dark ? t.high : t.surface, hovT), rMd);
    dl->AddRect(ib0, ib1, motion::mix(t.outline, t.outlineStrong, hovT), rMd, 0, hairlinePx());
    drawIcon(dl, "upload", iconR.center(), dp(21.0f), motion::mix(t.body, t.ink, hovT), dp(1.6f));

    drawTextFitCentered(dl, mediumFont, subFs, titleR, t.ink, dropTitle, titleSz.x);

    if (ctl::primaryButton(dl, ImGui::GetID("##empty_pick_files"), filesLabel, mediumFont,
                           btnFilesR.p0(), btnFilesR.p1(), true)) {
        SDL_ShowOpenFileDialog(onFileDialog, dlgFiles, window, nullptr, 0, nullptr, true);
    }
    if (ctl::secondaryButton(dl, ImGui::GetID("##empty_pick_folder"), folderLabel, sansFont,
                             btnFolderR.p0(), btnFolderR.p1())) {
        if (dlgFolder) dlgFolder->recursive = snap.recursive;
        SDL_ShowOpenFolderDialog(onFileDialog, dlgFolder, window, nullptr, false);
    }

    bool recLblClicked = false;
    bool recLblHov = false;
    if (!modal) {
        ImGui::SetCursorScreenPos(snapPt(recLblR.p0()));
        recLblClicked = ImGui::InvisibleButton("##empty_rec_lbl", recLblR.size());
        recLblHov = ImGui::IsItemHovered();
        ctl::hoverCursor(recLblHov);
    }
    const float recLblHovT = motion::hoverFactor(ImGui::GetID("##empty_rec_lbl_hov"), recLblHov);
    drawTextFit(dl, sansFont, smallFs, recLblR,
                motion::mix(t.mute, t.ink, recLblHovT), recLabel, recSz.x);

    bool rec = snap.recursive;
    if (ctl::toggleSwitch(dl, ImGui::GetID("##empty_recursive"), recSwR.p0(), rec)) {
        app.setRecursive(rec);
    } else if (recLblClicked) {
        app.setRecursive(!snap.recursive);
    }

    if (cardBgClicked) {
        SDL_ShowOpenFileDialog(onFileDialog, dlgFiles, window, nullptr, 0, nullptr, true);
    }

    dl->PopClipRect();
}

void renderFloatingZoomCapsule(ImDrawList* dl, const upix::ui::flex::Rect& viewRect,
                               UiViewState& ui, float fitScale, float effScale,
                               bool isCompare, bool modal,
                               bool& stagePixelated, upix::ui::flex::Rect& outCapsuleR) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;

    struct ModeBtnSpec {
        const char* label;
        CompareMode mode;
    };
    const ModeBtnSpec modeBtns[3] = {
        {upix::i18n::tr(upix::i18n::Key::WbCompareSplit), CompareMode::Split},
        {upix::i18n::tr(upix::i18n::Key::WbCompareSideBySide), CompareMode::SideBySide},
        {upix::i18n::tr(upix::i18n::Key::WbCompareLens), CompareMode::Lens},
    };
    const char* holdLabel = upix::i18n::tr(upix::i18n::Key::WbCompareHoldOrig);

    struct ZoomBtnSpec {
        const char* label;
        bool isMono;
        bool active;
        float targetScale; // > 0 for fixed scale, <= 0 for fit / pixel
        int kind;          // 0=fit, 1=scale, 2=pixel
    };

    const bool is1x = !ui.fitMode && std::fabs(effScale - 1.0f) < 0.02f;
    const bool is2x = !ui.fitMode && std::fabs(effScale - 2.0f) < 0.02f;
    const bool is4x = !ui.fitMode && std::fabs(effScale - 4.0f) < 0.02f;

    const ZoomBtnSpec btns[5] = {
        {upix::i18n::tr(upix::i18n::Key::WbZoomFit), false, ui.fitMode, 0.0f, 0},
        {"1:1", true, is1x, 1.0f, 1},
        {"2:1", true, is2x, 2.0f, 1},
        {"4:1", true, is4x, 4.0f, 1},
        {upix::i18n::tr(upix::i18n::Key::WbZoomPixel), false, stagePixelated, 1.0f, 2},
    };

    char pctBuf[24] = {};
    const float pct = effScale * 100.0f;
    const char* pctStr = (pct >= 99.95f)
        ? formatInto(pctBuf, "{:.0f}%", pct)
        : formatInto(pctBuf, "{:.1f}%", pct);

    const float smallFs = dp(geist::type::BODY_SMALL);
    const float monoFs = dp(geist::type::MONO);
    const float capH = dp(kZoomCapsuleH);
    const float capMargin = dp(kZoomCapsuleMargin);
    const float kCapPadX = dp(3.0f);
    const float kCapGap = dp(2.0f);
    const float innerH = capH - kCapPadX * 2.0f;
    const float pillR = innerH * 0.5f;

    float modeWidths[3] = {};
    for (int i = 0; i < 3; ++i) {
        modeWidths[i] = std::ceil(calcText(mediumFont, smallFs, modeBtns[i].label).x) + dp(16.0f);
    }
    const ImVec2 holdTxtSz = calcText(mediumFont, smallFs, holdLabel);
    const ImVec2 kbdTxtSz = calcText(monoFont, monoFs, "B");
    const float kbdBoxW = std::max(dp(16.0f), std::ceil(kbdTxtSz.x) + dp(8.0f));
    const float kbdBoxH = std::min(innerH - dp(6.0f), std::ceil(kbdTxtSz.y) + dp(4.0f));
    const float holdBtnW = std::ceil(holdTxtSz.x) + dp(6.0f) + kbdBoxW + dp(16.0f);

    float btnWidths[5] = {};
    for (int i = 0; i < 5; ++i) {
        ImFont* bf = btns[i].isMono ? monoFont : sansFont;
        btnWidths[i] = std::ceil(calcText(bf, smallFs, btns[i].label).x) + dp(16.0f);
    }
    const float pctMaxW = std::ceil(calcText(monoFont, monoFs, "400%").x) + dp(14.0f);
    const float pctW = std::max(pctMaxW, std::ceil(calcText(monoFont, monoFs, pctStr).x) + dp(14.0f));

    static flex::Context zoomCtx;
    flex::Layout fx(zoomCtx);
    auto host = fx.col({
        .padding = flex::Edges::xy(capMargin, capMargin),
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
    });
    const float maxCapW = std::max(dp(180.0f), viewRect.w - capMargin * 2.0f);
    auto capsule = host.row({
        .padding = flex::Edges::xy(kCapPadX, kCapPadX),
        .gap = kCapGap,
        .align = flex::Align::Center,
        .width = flex::Auto().min(dp(180.0f)).max(maxCapW),
        .height = flex::Fixed(capH),
    });

    flex::Slot modeSlots[3];
    for (int i = 0; i < 3; ++i) {
        modeSlots[i] = capsule.slot({
            .width = flex::Shrink(modeWidths[i], 1.0f).min(dp(34.0f)),
            .height = flex::Fixed(innerH),
            .visible = isCompare,
        });
    }
    const flex::Slot sepModeSlot = capsule.slot({
        .width = flex::Fixed(hairlinePx()),
        .height = flex::Fixed(dp(16.0f)),
        .margin = flex::Edges::xy(dp(2.0f), 0.0f),
        .visible = isCompare,
    });
    const flex::Slot holdSlot = capsule.slot({
        .width = flex::Shrink(holdBtnW, 1.0f).min(dp(44.0f)),
        .height = flex::Fixed(innerH),
        .visible = isCompare,
    });
    const flex::Slot sepHoldSlot = capsule.slot({
        .width = flex::Fixed(hairlinePx()),
        .height = flex::Fixed(dp(16.0f)),
        .margin = flex::Edges::xy(dp(2.0f), 0.0f),
        .visible = isCompare,
    });

    flex::Slot bSlots[5];
    for (int i = 0; i < 5; ++i) {
        bSlots[i] = capsule.slot(flex::Shrink(btnWidths[i], 1.0f).min(dp(28.0f)),
                                 flex::Fixed(innerH));
    }
    const flex::Slot sepSlot = capsule.slot({
        .width = flex::Fixed(hairlinePx()),
        .height = flex::Fixed(dp(16.0f)),
        .margin = flex::Edges::xy(dp(2.0f), 0.0f),
    });
    const flex::Slot pctSlot = capsule.slot(flex::Shrink(pctW, 0.8f).min(dp(42.0f)),
                                            flex::Fixed(innerH));

    fx.solve(viewRect);
    outCapsuleR = fx.rect(capsule);
    const flex::Rect sepModeR = fx.rect(sepModeSlot);
    const flex::Rect holdR = fx.rect(holdSlot);
    const flex::Rect sepHoldR = fx.rect(sepHoldSlot);
    const flex::Rect sepR = fx.rect(sepSlot);
    const flex::Rect pctR = fx.rect(pctSlot);

    const float capR = capH * 0.5f;
    ctl::finish(dl, outCapsuleR.p0(), outCapsuleR.p1(), ctl::Finish::Capsule, capR);
    dl->AddRect(outCapsuleR.p0(), outCapsuleR.p1(), t.outline, capR, 0, hairlinePx());

    bool holdBtnHeld = false;
    if (isCompare) {
        for (int i = 0; i < 3; ++i) {
            const flex::Rect r = fx.rect(modeSlots[i]);
            if (r.w < dp(16.0f)) continue;
            const ImVec2 p0 = snapPt(r.p0());
            const ImVec2 p1 = snapPt(r.p1());
            const bool active = (ui.compareMode == modeBtns[i].mode);
            ImGui::PushID(100 + i);
            ImGui::SetCursorScreenPos(p0);
            const bool clicked = !modal && ImGui::InvisibleButton("##cmode_btn", r.size());
            const bool hov = !modal && ImGui::IsItemHovered();
            const bool held = !modal && ImGui::IsItemActive();
            const bool focused = !modal && ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
            ctl::hoverCursor(hov);
            ctl::tooltip(dl, ImGui::GetID("##cmode_tip"), p0, p1,
                         upix::i18n::tr(upix::i18n::Key::WbCompareModeTip), sansFont, hov, false);

            const ImGuiID bid = ImGui::GetID("##cmode_id");
            const float hovT = motion::hoverFactor(ctl::detail::salt(bid, 1), hov);
            const float sc = motion::pressScale(ctl::detail::salt(bid, 2), held, motion::PRESS_SCALE);
            ImVec2 q0 = p0, q1 = p1;
            ctl::detail::scaled(p0, p1, sc, q0, q1);

            if (active) {
                const ImU32 activeBg = motion::mix(t.ink, t.body, hovT * 0.15f);
                dl->AddRectFilled(q0, q1, activeBg, pillR);
            } else if (held || hovT > 0.01f) {
                ctl::hoverWashAlpha(dl, q0, q1, pillR, held ? 1.0f : hovT, held ? 0.14f : 0.09f);
            }
            const ImU32 fg = active ? t.bg : motion::mix(t.mute, t.ink, held ? 1.0f : hovT);
            drawTextFitCentered(dl, active ? mediumFont : sansFont, smallFs,
                                flex::Rect{q0.x + dp(4.0f), q0.y, std::max(1.0f, q1.x - q0.x - dp(8.0f)), q1.y - q0.y},
                                fg, modeBtns[i].label,
                                calcText(active ? mediumFont : sansFont, smallFs, modeBtns[i].label).x);
            ctl::detail::focusRing(dl, p0, p1, pillR, focused);

            if (clicked) {
                ui.compareMode = modeBtns[i].mode;
            }
            ImGui::PopID();
        }

        ctl::vHairline(dl, sepModeR.x, sepModeR.y, sepModeR.bottom(), t.outline);

        if (holdR.w >= dp(20.0f)) {
            const ImVec2 p0 = snapPt(holdR.p0());
            const ImVec2 p1 = snapPt(holdR.p1());
            ImGui::SetCursorScreenPos(p0);
            if (!modal) {
                ImGui::InvisibleButton("##hold_orig_btn", holdR.size());
            }
            const bool hov = !modal && ImGui::IsItemHovered();
            holdBtnHeld = !modal && ImGui::IsItemActive();
            const bool focused = !modal && ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
            ctl::hoverCursor(hov);
            ctl::tooltip(dl, ImGui::GetID("##hold_orig_tip"), p0, p1,
                         upix::i18n::tr(upix::i18n::Key::WbCompareHoldTip), sansFont, hov, false);

            const bool active = ui.holdCompareActive || holdBtnHeld;
            const ImGuiID bid = ImGui::GetID("##hold_orig_id");
            const float hovT = motion::hoverFactor(ctl::detail::salt(bid, 1), hov);
            const float sc = motion::pressScale(ctl::detail::salt(bid, 2), holdBtnHeld, motion::PRESS_SCALE);
            ImVec2 q0 = p0, q1 = p1;
            ctl::detail::scaled(p0, p1, sc, q0, q1);

            if (active) {
                const ImU32 activeBg = dark
                    ? motion::mix(t.segThumb, t.highest, hovT)
                    : motion::mix(t.container, t.high, hovT);
                dl->AddRectFilled(q0, q1, activeBg, pillR);
                dl->AddRect(q0, q1, t.accent, pillR, 0, hairlinePx());
            } else if (holdBtnHeld || hovT > 0.01f) {
                ctl::hoverWashAlpha(dl, q0, q1, pillR, holdBtnHeld ? 1.0f : hovT, holdBtnHeld ? 0.14f : 0.09f);
            }

            const ImU32 fg = active ? t.ink : motion::mix(t.mute, t.ink, holdBtnHeld ? 1.0f : hovT);
            const float availW = q1.x - q0.x;
            const bool showKbd = availW >= (holdTxtSz.x + kbdBoxW + dp(14.0f));
            if (showKbd) {
                const float contentW = holdTxtSz.x + dp(5.0f) + kbdBoxW;
                const float startX = q0.x + (availW - contentW) * 0.5f;
                drawTextCenteredY(dl, active ? mediumFont : sansFont, smallFs, startX, q0.y, q1.y, fg, holdLabel);
                const float kx0 = snapPx(startX + holdTxtSz.x + dp(5.0f));
                const float ky0 = snapPx((q0.y + q1.y - kbdBoxH) * 0.5f);
                const ImVec2 k0(kx0, ky0);
                const ImVec2 k1(snapPx(kx0 + kbdBoxW), snapPx(ky0 + kbdBoxH));
                dl->AddRectFilled(k0, k1, dark ? t.high : t.container, dp(3.0f));
                dl->AddRect(k0, k1, t.outline, dp(3.0f), 0, hairlinePx());
                drawTextCentered(dl, monoFont, monoFs, k0, k1, active ? t.ink : t.mute, "B");
            } else {
                drawTextFitCentered(dl, active ? mediumFont : sansFont, smallFs,
                                    flex::Rect{q0.x + dp(4.0f), q0.y, std::max(1.0f, availW - dp(8.0f)), q1.y - q0.y},
                                    fg, holdLabel, holdTxtSz.x);
            }
            ctl::detail::focusRing(dl, p0, p1, pillR, focused);
        }

        ctl::vHairline(dl, sepHoldR.x, sepHoldR.y, sepHoldR.bottom(), t.outline);
    }
    ui.holdCompareBtn = holdBtnHeld;
    ui.holdCompareActive = isCompare && (ui.holdCompareKey || ui.holdCompareBtn);

    for (int i = 0; i < 5; ++i) {
        const flex::Rect r = fx.rect(bSlots[i]);
        if (r.w < dp(16.0f)) continue;
        const ImVec2 p0 = snapPt(r.p0());
        const ImVec2 p1 = snapPt(r.p1());
        ImGui::PushID(i);
        ImGui::SetCursorScreenPos(p0);
        const bool clicked = !modal && ImGui::InvisibleButton("##zbtn", r.size());
        const bool hov = !modal && ImGui::IsItemHovered();
        const bool held = !modal && ImGui::IsItemActive();
        const bool focused = !modal && ImGui::GetIO().NavVisible && ImGui::IsItemFocused();
        ctl::hoverCursor(hov);

        const ImGuiID bid = ImGui::GetID("##zbtn_id");
        const float hovT = motion::hoverFactor(ctl::detail::salt(bid, 1), hov);
        const float sc = motion::pressScale(ctl::detail::salt(bid, 2), held, motion::PRESS_SCALE);
        ImVec2 q0 = p0, q1 = p1;
        ctl::detail::scaled(p0, p1, sc, q0, q1);

        if (btns[i].active) {
            ctl::finish(dl, q0, q1, ctl::Finish::Whisper, pillR);
            const ImU32 activeBg = dark
                ? motion::mix(t.segThumb, t.highest, hovT)
                : motion::mix(t.container, t.high, hovT);
            dl->AddRectFilled(q0, q1, activeBg, pillR);
            dl->AddRect(q0, q1, dark ? t.segThumbRim : t.outline, pillR, 0, hairlinePx());
        } else if (held || hovT > 0.01f) {
            ctl::hoverWashAlpha(dl, q0, q1, pillR, held ? 1.0f : hovT, held ? 0.14f : 0.09f);
        }
        const ImU32 fg = btns[i].active ? t.ink : motion::mix(t.mute, t.ink, held ? 1.0f : hovT);
        ImFont* bf = btns[i].isMono ? monoFont : (btns[i].active ? mediumFont : sansFont);
        drawTextCentered(dl, bf, smallFs, q0, q1, fg, btns[i].label);
        ctl::detail::focusRing(dl, p0, p1, pillR, focused);

        if (clicked) {
            if (btns[i].kind == 0) {
                ui.fitMode = true;
                ui.zoom = 1.0f;
                ui.pan = ImVec2(0.0f, 0.0f);
            } else if (btns[i].kind == 1) {
                ui.fitMode = false;
                ui.zoom = std::clamp(btns[i].targetScale / std::max(0.01f, fitScale), 0.1f, 32.0f);
                ui.pan = ImVec2(0.0f, 0.0f);
            } else {
                stagePixelated = !stagePixelated;
                if (stagePixelated && ui.fitMode) {
                    ui.fitMode = false;
                    ui.zoom = std::clamp(1.0f / std::max(0.01f, fitScale), 0.1f, 32.0f);
                    ui.pan = ImVec2(0.0f, 0.0f);
                }
            }
        }
        ImGui::PopID();
    }

    ctl::vHairline(dl, sepR.x, sepR.y, sepR.bottom(), t.outline);
    drawTextCentered(dl, monoFont, monoFs, pctR.p0(), pctR.p1(), t.mute, pctStr);
}

void renderRunningTelemetryPill(ImDrawList* dl, const upix::ui::flex::Rect& viewRect,
                                const UiViewState& ui, const upix::gui::Snapshot& snap) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;
    const float bodyFs = dp(geist::type::BODY);
    const float monoFs = dp(geist::type::MONO);
    const float spSm = dp(geist::space::SM);
    const float spLg = dp(geist::space::LG);

    char queueBuf[24] = {};
    const bool showQueue = snap.job.total > 1;
    const char* queueStr = showQueue
        ? formatInto(queueBuf, "{} / {}", std::max(1, snap.job.index), snap.job.total)
        : nullptr;

    using upix::i18n::Key;
    using upix::i18n::tr;
    char phaseBuf[64] = {};
    const char* phaseStr = nullptr;
    if (snap.job.phase == upix::gui::JobPhase::Cancelling) {
        phaseStr = tr(Key::WbPhaseCancelling);
    } else if (snap.job.tiles_total > 0) {
        phaseStr = formatKeyInto(phaseBuf, Key::WbPhaseInferringFmt, snap.job.tiles_done, snap.job.tiles_total);
    } else if (!snap.job.current_file.empty()) {
        phaseStr = snap.job.current_file.c_str();
    } else {
        phaseStr = tr(Key::WbPhasePreparing);
    }

    char pctBuf[16] = {};
    const char* pctStr = formatInto(pctBuf, "{}%", snap.job.percent);

    char statsBuf[160] = {};
    char backendBuf[48] = {};
    const char* backendStr = "CPU";
    if (snap.gpu) {
        int activeWorkers = snap.job.active_gpu_workers;
        if (activeWorkers <= 0 && !snap.gpu_ids.empty()) {
            activeWorkers = static_cast<int>(snap.gpu_ids.size());
        }
        if (activeWorkers > 1) {
            backendStr = formatInto(backendBuf, "Vulkan ({} GPUs)", activeWorkers);
        } else {
            backendStr = "Vulkan";
        }
    }
    if (snap.job.tiles_total > 0 && snap.job.eta_sec > 0) {
        formatKeyInto(statsBuf, Key::WbStatsTileEtaFmt, snap.model,
                      snap.job.tiles_done, snap.job.tiles_total, snap.job.eta_sec, backendStr);
    } else if (snap.job.tiles_total > 0) {
        formatKeyInto(statsBuf, Key::WbStatsTileFmt, snap.model,
                      snap.job.tiles_done, snap.job.tiles_total, backendStr);
    } else {
        formatInto(statsBuf, "{} · {}", snap.model, backendStr);
    }

    const ImVec2 queueSz = queueStr ? calcText(monoFont, monoFs, queueStr) : ImVec2{};
    const ImVec2 phaseSz = calcText(mediumFont, bodyFs, phaseStr);
    const ImVec2 pctSz = calcText(monoFont, monoFs, pctStr);
    const ImVec2 statsSz = calcText(monoFont, monoFs, statsBuf);
    const float pillW = std::min(dp(520.0f), std::max(dp(260.0f), viewRect.w - dp(geist::space::XXXL)));
    const float progH = dp(3.0f);

    static flex::Context teleCtx;
    flex::Layout fx(teleCtx);
    auto host = fx.col({
        .padding = flex::Edges::xy(spLg, dp(16.0f)),
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
    });
    auto pill = host.col({
        .padding = flex::Edges::xy(spLg, dp(12.0f)),
        .gap = spSm,
        .width = flex::Fixed(pillW),
        .height = flex::Auto(),
    });
    auto topRow = pill.row({
        .gap = spSm,
        .align = flex::Align::Center,
    });
    const flex::Slot queueSlot = topRow.slot({
        .width = flex::Fixed(textBasis(queueSz.x)),
        .height = flex::Fixed(queueSz.y),
        .visible = showQueue,
    });
    const flex::Slot phaseSlot = topRow.slot(flex::Shrink(textBasis(phaseSz.x), 1.0f).min(dp(48.0f)),
                                             flex::Fixed(phaseSz.y));
    topRow.spacer(1.0f);
    const flex::Slot pctSlot = topRow.slot(flex::Fixed(std::ceil(pctSz.x)), flex::Fixed(pctSz.y));
    const flex::Slot progSlot = pill.slot(flex::Auto(), flex::Fixed(progH));
    const flex::Slot statsSlot = pill.slot(flex::Auto(), flex::Fixed(statsSz.y));

    const float enterT = std::clamp(
        motion::springTo(ImGui::GetID("##tele_enter"), 1.0f, motion::fitted(155.0f, 0.88f), 0.0f),
        0.0f, 1.0f);
    const flex::Rect animViewR{
        viewRect.x,
        viewRect.y + snapPx((1.0f - enterT) * dp(14.0f)),
        viewRect.w,
        viewRect.h,
    };
    fx.solve(animViewR);
    const flex::Rect pillR = fx.rect(pill);
    const flex::Rect queueR = fx.rect(queueSlot);
    const bool queueVis = fx.isVisible(queueSlot);
    const flex::Rect phaseR = fx.rect(phaseSlot);
    const flex::Rect pctR = fx.rect(pctSlot);
    const flex::Rect progR = fx.rect(progSlot);
    const flex::Rect statsR = fx.rect(statsSlot);

    drawFloatShadowNoBorder(dl, pillR.p0(), pillR.p1(), dp(geist::radius::LG), withAlpha(t.surface, enterT));

    if (queueVis && queueStr) {
        drawTextCenteredY(dl, monoFont, monoFs, queueR.x, queueR.y, queueR.bottom(),
                          withAlpha(t.mute, enterT), queueStr);
    }
    drawTextFit(dl, mediumFont, bodyFs, phaseR, withAlpha(t.ink, enterT), phaseStr, phaseSz.x);
    drawTextCenteredY(dl, monoFont, monoFs, pctR.x, pctR.y, pctR.bottom(),
                      withAlpha(t.ink, enterT), pctStr);

    const float frac = std::clamp(static_cast<float>(snap.job.percent) / 100.0f, 0.0f, 1.0f);
    ctl::progressBar(dl, ImGui::GetID("##tele_progress"), progR.p0(), progR.w, frac, progH);
    drawTextFit(dl, monoFont, monoFs, statsR, withAlpha(t.mute, enterT), statsBuf, statsSz.x);
}

void renderAnimatedMetadataPill(ImDrawList* dl, const upix::ui::flex::Rect& viewRect, const UiViewState& ui,
                                const upix::gui::Snapshot& snap, const upix::gui::InputItem* activeItem) {
    if (!activeItem || !activeItem->is_animated) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;
    const float monoFs = dp(geist::type::MONO);
    const float rSm = dp(geist::radius::SM);

    const char* fmtLbl = inferInputFormatLabel(activeItem);
    if (!fmtLbl || fmtLbl[0] == '\0') fmtLbl = "GIF";
    const int frames = activeItem->frame_count > 1 ? activeItem->frame_count : std::max(1, ui.animTotalFrames);

    int inW = activeItem->width > 0 ? activeItem->width : snap.job.in_w;
    int inH = activeItem->height > 0 ? activeItem->height : snap.job.in_h;
    const VulkanTexture& before = ui.activeBeforeTex();
    if ((inW <= 0 || inH <= 0) && before.valid()) {
        inW = before.width;
        inH = before.height;
    }

    int outW = snap.job.out_w;
    int outH = snap.job.out_h;
    if ((outW <= 0 || outH <= 0) && inW > 0 && inH > 0) {
        upix::ProcessingConfig previewCfg;
        previewCfg.double_upscale = snap.double_upscale;
        if (snap.output_size_mode == "scale" && snap.output_scale > 0.0) {
            previewCfg.output_scale = snap.output_scale;
        } else if (snap.output_size_mode == "custom") {
            previewCfg.output_width = snap.output_width;
            previewCfg.output_height = snap.output_height;
        }
        if (auto resolved = upix::resolve_output_dimensions(inW, inH, modelScaleFor(snap), previewCfg)) {
            outW = resolved->width;
            outH = resolved->height;
        }
    }

    char labelBuf[160] = {};
    const char* label =
        (inW > 0 && inH > 0 && outW > 0 && outH > 0)
            ? formatKeyInto(labelBuf, upix::i18n::Key::AnimPillDimsFmt, fmtLbl, frames, inW, inH, outW, outH)
            : formatKeyInto(labelBuf, upix::i18n::Key::AnimPillFmt, fmtLbl, frames);

    const ImVec2 txtSz = calcText(monoFont, monoFs, label);
    const float padX = dp(10.0f);
    const float padY = dp(4.0f);
    const float dotR = dp(3.0f);
    const float dotGap = dp(7.0f);
    const float maxW = std::max(dp(120.0f), viewRect.w - dp(24.0f));
    const float pillW = std::min(maxW, padX * 2.0f + dotR * 2.0f + dotGap + std::ceil(txtSz.x));
    const float pillH = std::ceil(txtSz.y) + padY * 2.0f;

    const ImVec2 p0 = snapPt(viewRect.x + dp(12.0f), viewRect.y + dp(12.0f));
    const ImVec2 p1 = snapPt(p0.x + pillW, p0.y + pillH);
    ctl::finish(dl, p0, p1, ctl::Finish::Whisper, rSm);
    dl->AddRect(p0, p1, t.outline, rSm, 0, hairlinePx());
    const ImVec2 dotC = snapPt(p0.x + padX + dotR, (p0.y + p1.y) * 0.5f);
    dl->AddCircleFilled(dotC, dotR, t.accent, 12);
    const float textX = p0.x + padX + dotR * 2.0f + dotGap;
    const float textW = std::max(1.0f, p1.x - padX - textX);
    drawTextFit(dl, monoFont, monoFs, flex::Rect{textX, p0.y, textW, pillH}, t.ink, label, txtSz.x);
}

void renderStaticFallbackBanner(ImDrawList* dl, const upix::ui::flex::Rect& viewRect, const UiViewState& ui,
                                const upix::gui::InputItem* activeItem) {
    if (!activeItem || !activeItem->wrote_static_fallback) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float rMd = dp(geist::radius::MD);

    const char* msg = upix::i18n::tr(upix::i18n::Key::AnimFallbackBanner);
    const ImVec2 msgSz = calcText(sansFont, smallFs, msg);
    const float padX = dp(12.0f);
    const float padY = dp(6.0f);
    const float dotR = dp(3.5f);
    const float gap = dp(8.0f);
    const float maxW = std::max(dp(180.0f), viewRect.w - dp(32.0f));
    const float pillW = std::min(maxW, padX * 2.0f + dotR * 2.0f + gap + std::ceil(msgSz.x));
    const float pillH = std::ceil(msgSz.y) + padY * 2.0f;

    const float x0 = snapPx(viewRect.x + (viewRect.w - pillW) * 0.5f);
    const float y0 = snapPx(viewRect.y + dp(44.0f));
    const ImVec2 p0(x0, y0);
    const ImVec2 p1(snapPx(x0 + pillW), snapPx(y0 + pillH));

    ctl::finish(dl, p0, p1, ctl::Finish::Whisper, rMd);
    dl->AddRect(p0, p1, t.warning, rMd, 0, hairlinePx());
    dl->AddCircleFilled(snapPt(p0.x + padX + dotR, (p0.y + p1.y) * 0.5f), dotR, t.warning, 12);
    const float textX = p0.x + padX + dotR * 2.0f + gap;
    const float textW = std::max(1.0f, p1.x - padX - textX);
    drawTextFit(dl, sansFont, smallFs, flex::Rect{textX, p0.y, textW, pillH}, t.ink, msg, msgSz.x);
}

void renderAnimPlaybackBar(ImDrawList* dl, const upix::ui::flex::Rect& viewRect, const upix::ui::flex::Rect& zoomCapR,
                           UiViewState& ui, bool modal) {
    if (ui.animTotalFrames <= 1) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;
    const float monoFs = dp(geist::type::MONO);
    const float barH = dp(34.0f);
    const float btnSz = dp(26.0f);
    const float padX = dp(8.0f);
    const float gap = dp(6.0f);
    const float barR = barH * 0.5f;

    const int total = std::max(1, ui.animTotalFrames);
    const int cur1 = std::clamp(ui.animFrameIdx, 0, total - 1) + 1;
    char readoutBuf[48] = {};
    const char* readout = formatKeyInto(readoutBuf, upix::i18n::Key::AnimFrameReadoutFmt, cur1, total);
    char maxReadoutBuf[48] = {};
    const char* maxReadout = formatKeyInto(maxReadoutBuf, upix::i18n::Key::AnimFrameReadoutFmt, total, total);
    const float readoutW = std::max(dp(72.0f), std::ceil(calcText(monoFont, monoFs, maxReadout).x) + dp(4.0f));

    const float fixedW = padX * 2.0f + btnSz * 4.0f + readoutW + gap * 5.0f;
    const float maxBarW = std::max(dp(240.0f), viewRect.w - dp(24.0f));
    const float sliderW = std::clamp(dp(180.0f), dp(64.0f), std::max(dp(64.0f), maxBarW - fixedW));
    const float barW = std::min(maxBarW, fixedW + sliderW);

    const float bx0 = snapPx(viewRect.x + (viewRect.w - barW) * 0.5f);
    const float by1 = snapPx(zoomCapR.y - dp(8.0f));
    const float by0 = snapPx(by1 - barH);
    const ImVec2 p0(bx0, by0);
    const ImVec2 p1(snapPx(bx0 + barW), by1);

    ctl::finish(dl, p0, p1, ctl::Finish::Capsule, barR);
    dl->AddRect(p0, p1, t.outline, barR, 0, hairlinePx());

    const float btnY = snapPx(by0 + (barH - btnSz) * 0.5f);
    float x = snapPx(bx0 + padX);

    using upix::i18n::Key;
    using upix::i18n::tr;
    if (ctl::iconAction(dl, ImGui::GetID("##anim_play_pause"), ImVec2(x, btnY), btnSz,
                        ui.animPlaying ? "anim-pause" : "anim-play",
                        tr(ui.animPlaying ? Key::AnimPauseTip : Key::AnimPlayTip), sansFont, dp(13.0f), btnSz * 0.5f,
                        !modal, false)) {
        ui.animPlaying = !ui.animPlaying;
        ui.animLastTick = std::chrono::steady_clock::now();
        ui.animAccumMs = 0.0;
        if (ui.animPlaying && !ui.animLoop && ui.animFrameIdx >= total - 1) {
            ui.animFrameIdx = 0;
        }
    }
    x = snapPx(x + btnSz + gap);

    if (ctl::iconAction(dl, ImGui::GetID("##anim_prev"), ImVec2(x, btnY), btnSz, "anim-prev", tr(Key::AnimPrevFrameTip),
                        sansFont, dp(13.0f), btnSz * 0.5f, !modal, false)) {
        ui.animPlaying = false;
        ui.animAccumMs = 0.0;
        ui.animFrameIdx = (ui.animFrameIdx - 1 + total) % total;
    }
    x = snapPx(x + btnSz + gap);

    if (ctl::iconAction(dl, ImGui::GetID("##anim_next"), ImVec2(x, btnY), btnSz, "anim-next", tr(Key::AnimNextFrameTip),
                        sansFont, dp(13.0f), btnSz * 0.5f, !modal, false)) {
        ui.animPlaying = false;
        ui.animAccumMs = 0.0;
        ui.animFrameIdx = (ui.animFrameIdx + 1) % total;
    }
    x = snapPx(x + btnSz + gap);

    const float availSliderW = std::max(dp(40.0f), (p1.x - padX - btnSz - gap - readoutW - gap) - x);
    const float sliderY = snapPx(by0 + (barH - dp(ctl::geom::SLIDER_H)) * 0.5f);
    int frameVal = std::clamp(ui.animFrameIdx, 0, total - 1);
    if (ctl::slider(dl, ImGui::GetID("##anim_scrubber"), ImVec2(x, sliderY), availSliderW, frameVal, 0, total - 1,
                    !modal)) {
        ui.animPlaying = false;
        ui.animAccumMs = 0.0;
        ui.animFrameIdx = std::clamp(frameVal, 0, total - 1);
    }
    x = snapPx(x + availSliderW + gap);

    drawTextFitCentered(dl, monoFont, monoFs, flex::Rect{x, by0, readoutW, barH}, t.body, readout,
                        calcText(monoFont, monoFs, readout).x);
    x = snapPx(x + readoutW + gap);

    if (ctl::iconAction(dl, ImGui::GetID("##anim_loop"), ImVec2(x, btnY), btnSz, "anim-repeat", tr(Key::AnimLoopTip),
                        sansFont, dp(13.0f), btnSz * 0.5f, !modal, ui.animLoop)) {
        ui.animLoop = !ui.animLoop;
    }
}

void renderSkippedNoticePill(ImDrawList* dl, const upix::ui::flex::Rect& viewRect,
                             const UiViewState& ui, upix::gui::AppState& app,
                             const upix::gui::Snapshot& snap, const upix::gui::InputItem* activeItem,
                             bool modal) {
    if (!activeItem || !activeItem->skipped) return;
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float spLg = dp(geist::space::LG);

    using upix::i18n::Key;
    using upix::i18n::tr;
    const bool skippedOutputExists = (activeItem->skip_reason == upix::SkipReason::OutputExists);
    char msgBuf[192] = {};
    const char* msgStr = nullptr;
    const char* btnLabel = nullptr;
    bool needsForce = false;
    std::optional<upix::OverwritePolicy> policyOverride;

    if (skippedOutputExists) {
        msgStr = tr(Key::WbSkippedOutputExistsNotice);
        const bool needsOverwrite = !snap.overwrite_original &&
                                    snap.overwrite_policy == upix::OverwritePolicy::Skip;
        if (needsOverwrite) {
            btnLabel = tr(Key::InspectorCtaOverwriteRerun);
            policyOverride = upix::OverwritePolicy::Overwrite;
        } else {
            btnLabel = tr(Key::InspectorCtaRerun);
        }
    } else {
        msgStr = activeItem->sr_model.empty()
            ? tr(Key::WbSkippedNotice)
            : formatKeyInto(msgBuf, Key::WbSkippedNoticeFmt, activeItem->sr_model);
        const bool sameModel = activeItem->sr_model.empty() || snap.model.empty() || activeItem->sr_model == snap.model;
        needsForce = sameModel && !snap.force;
        btnLabel = needsForce ? tr(Key::InspectorCtaForceRerun) : tr(Key::InspectorCtaRerun);
    }

    const ImVec2 msgSz = calcText(sansFont, smallFs, msgStr);
    const ImVec2 btnSz = calcText(mediumFont, smallFs, btnLabel);
    const float btnW = std::max(dp(72.0f), std::ceil(btnSz.x) + dp(20.0f));
    const float btnH = std::max(dp(26.0f), std::ceil(btnSz.y) + dp(10.0f));
    const float maxPillW = std::max(dp(220.0f), viewRect.w - spLg * 2.0f);
    const float dotSz = dp(7.0f);
    const float pillPadX = dp(12.0f);
    const float pillGap = dp(8.0f);
    const float naturalW = pillPadX * 2.0f + dotSz + pillGap + std::ceil(msgSz.x) + dp(10.0f) + btnW + dp(4.0f);
    const float pillW = std::min(maxPillW, naturalW);

    static flex::Context skipCtx;
    flex::Layout fx(skipCtx);
    auto host = fx.col({
        .padding = flex::Edges::xy(spLg, dp(12.0f)),
        .justify = flex::Justify::Start,
        .align = flex::Align::Center,
    });
    auto pill = host.row({
        .padding = flex::Edges::xy(pillPadX, dp(6.0f)),
        .gap = pillGap,
        .align = flex::Align::Center,
        .width = flex::Fixed(pillW),
    });
    const flex::Slot dotSlot = pill.slot(flex::Fixed(dotSz), flex::Fixed(dotSz));
    const flex::Slot msgSlot = pill.slot(flex::Grow(1.0f).min(dp(40.0f)), flex::Fixed(msgSz.y));
    const flex::Slot btnSlot = pill.slot(flex::Fixed(btnW), flex::Fixed(btnH));

    fx.solve(viewRect);
    const flex::Rect pillR = fx.rect(pill);
    const flex::Rect dotR = fx.rect(dotSlot);
    const flex::Rect msgR = fx.rect(msgSlot);
    const flex::Rect btnR = fx.rect(btnSlot);

    drawFloatShadowNoBorder(dl, pillR.p0(), pillR.p1(), dp(geist::radius::LG), t.surface);
    dl->AddCircleFilled(snapPt(dotR.center()), dp(3.5f), t.warning, 16);
    drawTextFit(dl, sansFont, smallFs, msgR, t.ink, msgStr, msgSz.x);
    if (ctl::secondaryButton(dl, ImGui::GetID("##wb_skip_force"), btnLabel, mediumFont,
                             btnR.p0(), btnR.p1(), nullptr, !modal, false)) {
        app.startJob(needsForce, policyOverride);
    }
}

void renderErrorVeilCard(ImDrawList* dl, const upix::ui::flex::Rect& viewRect,
                         UiViewState& ui, upix::gui::AppState& app,
                         const upix::gui::Snapshot& snap, const upix::gui::InputItem* activeItem) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    ImFont* sansFont = ui.fontSans ? ui.fontSans : ImGui::GetFont();
    ImFont* mediumFont = ui.fontSansMedium ? ui.fontSansMedium : sansFont;
    ImFont* monoFont = ui.fontMono ? ui.fontMono : sansFont;
    const float bodyFs = dp(geist::type::BODY);
    const float subFs = dp(geist::type::SUBHEADING);
    const float monoFs = dp(geist::type::MONO);
    const float spSm = dp(geist::space::SM);
    const float spLg = dp(geist::space::LG);

    dl->AddRectFilled(viewRect.p0(), viewRect.p1(), withAlpha(t.bg, t.veilAlpha));

    using upix::i18n::Key;
    using upix::i18n::tr;
    const bool missingModel = !snap.job.missing_model.empty() && snap.job.missing_model == snap.model;
    const bool noModel = snap.model.empty();
    const bool activeFailed = activeItem && (activeItem->status_kind == 3);
    const bool canRetrySingle = !missingModel && !noModel && activeFailed;
    const bool showRetryAll = canRetrySingle && (snap.failed_count > 1);

    const char* titleStr = tr(missingModel ? Key::WbErrMissingModelTitle : Key::WbErrFailedTitle);
    const std::string& itemMsg = (activeItem && !activeItem->error_message.empty())
        ? activeItem->error_message
        : snap.job.message;
    const std::string& itemDiag = (activeItem && !activeItem->error_detail.empty())
        ? activeItem->error_detail
        : snap.job.diag_detail;
    const char* msgStr = itemMsg.empty() ? tr(Key::WbErrUnknownMsg) : itemMsg.c_str();
    const bool hasDiag = !itemDiag.empty();
    const char* diagStr = itemDiag.c_str();
    const char* actLabel = tr(missingModel
                                  ? Key::ModelsDownload
                                  : (noModel
                                         ? Key::WbErrSelectModel
                                         : (showRetryAll ? Key::WbErrRetryItem : Key::WbErrRetry)));
    char retryAllBuf[64] = {};
    const char* retryAllLabel = showRetryAll
        ? formatKeyInto(retryAllBuf, Key::WbErrRetryFailedFmt, snap.failed_count)
        : "";
    const char* dismissLabel = tr(Key::WbErrDismiss);
    const char* resetLabel = tr(Key::CommonReset);

    const float cardW = std::min(dp(460.0f), std::max(dp(260.0f), viewRect.w - dp(geist::space::XXXL)));
    const float cardInnerW = std::max(1.0f, cardW - 2.0f * dp(geist::space::XXL));
    const float snappedMonoFs = snapFontPx(monoFs);
    const ImVec2 titleSz = calcText(mediumFont, subFs, titleStr);
    const ImVec2 msgSz = calcText(sansFont, bodyFs, msgStr);
    const ImVec2 diagSz = hasDiag
        ? (monoFont
               ? monoFont->CalcTextSizeA(snappedMonoFs, FLT_MAX, cardInnerW, diagStr)
               : calcText(monoFont, monoFs, diagStr))
        : ImVec2(0.0f, 0.0f);
    const ImVec2 actSz = calcText(mediumFont, bodyFs, actLabel);
    const float errBtnH = std::max(dp(ctl::geom::BTN_H), std::ceil(actSz.y) + dp(14.0f));
    const float actW = std::max(dp(96.0f), std::ceil(actSz.x) + dp(32.0f));
    const float dismissW = std::max(dp(84.0f), std::ceil(calcText(sansFont, bodyFs, dismissLabel).x) + dp(32.0f));
    const float retryAllW = showRetryAll
        ? std::max(dp(112.0f), std::ceil(calcText(mediumFont, bodyFs, retryAllLabel).x) + dp(32.0f))
        : 0.0f;
    const float resetW = std::max(dp(84.0f), std::ceil(calcText(sansFont, bodyFs, resetLabel).x) + dp(32.0f));

    static flex::Context errCtx;
    flex::Layout fx(errCtx);
    auto host = fx.col({
        .padding = flex::Edges::all(spLg),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    auto card = host.col({
        .padding = flex::Edges::all(dp(geist::space::XXL)),
        .gap = spSm,
        .align = flex::Align::Center,
        .width = flex::Fixed(cardW),
    });
    auto headRow = card.row({
        .gap = spSm,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
    });
    const float errIconBox = dp(22.0f);
    const flex::Slot iconSlot = headRow.slot(flex::Fixed(errIconBox), flex::Fixed(errIconBox));
    const flex::Slot titleSlot = headRow.slot(flex::Shrink(textBasis(titleSz.x), 1.0f).min(dp(48.0f)),
                                              flex::Fixed(titleSz.y));
    const flex::Slot msgSlot = card.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(msgSz.y),
        .alignSelf = flex::AlignSelf::Stretch,
    });
    const flex::Slot diagSlot = card.slot({
        .width = flex::Auto(),
        .height = flex::Fixed(diagSz.y),
        .alignSelf = flex::AlignSelf::Stretch,
        .visible = hasDiag,
    });
    auto btnRow = card.row({
        .margin = flex::Edges::only(0.0f, spSm, 0.0f, 0.0f),
        .gap = spSm,
        .rowGap = spSm,
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Stretch,
        .wrap = flex::Wrap::Wrap,
    });
    const flex::Slot actSlot = btnRow.slot(flex::Fixed(actW), flex::Fixed(errBtnH));
    const flex::Slot dismissSlot = btnRow.slot(flex::Fixed(dismissW), flex::Fixed(errBtnH));
    const flex::Slot retryAllSlot = btnRow.slot({
        .width = flex::Fixed(retryAllW),
        .height = flex::Fixed(errBtnH),
        .visible = showRetryAll,
    });
    const flex::Slot resetSlot = btnRow.slot(flex::Fixed(resetW), flex::Fixed(errBtnH));

    fx.solve(viewRect);
    const flex::Rect cardR = fx.rect(card);
    const flex::Rect iconR = fx.rect(iconSlot);
    const flex::Rect titleR = fx.rect(titleSlot);
    const flex::Rect msgR = fx.rect(msgSlot);
    const flex::Rect diagR = fx.rect(diagSlot);
    const bool diagVis = fx.isVisible(diagSlot);
    const flex::Rect actR = fx.rect(actSlot);
    const flex::Rect dismissR = fx.rect(dismissSlot);
    const flex::Rect retryAllR = fx.rect(retryAllSlot);
    const bool retryAllVis = fx.isVisible(retryAllSlot);
    const flex::Rect resetR = fx.rect(resetSlot);

    ctl::finish(dl, cardR.p0(), cardR.p1(), ctl::Finish::Menu, dp(geist::radius::LG));
    drawIcon(dl, "alert-circle", iconR.center(), dp(20.0f), t.error, dp(1.7f));
    drawTextFit(dl, mediumFont, subFs, titleR, t.error, titleStr, titleSz.x);
    drawTextFitCentered(dl, sansFont, bodyFs, msgR, t.ink, msgStr, msgSz.x);
    if (diagVis) {
        if (monoFont) {
            const float wrapW = std::max(1.0f, diagR.w);
            const ImVec2 sz = monoFont->CalcTextSizeA(snappedMonoFs, FLT_MAX, wrapW, diagStr);
            const float textX = diagR.x + std::max(0.0f, (diagR.w - std::min(diagR.w, sz.x)) * 0.5f);
            dl->AddText(monoFont, snappedMonoFs,
                        snapTextPt(monoFont, snappedMonoFs, ImVec2(textX, diagR.y)),
                        t.mute, diagStr, nullptr, wrapW);
        } else {
            drawTextFitCentered(dl, monoFont, monoFs, diagR, t.mute, diagStr, diagSz.x);
        }
    }

    if (ctl::secondaryButton(dl, ImGui::GetID("##err_action"), actLabel, mediumFont, actR.p0(), actR.p1())) {
        if (missingModel) {
            app.downloadModel(snap.job.missing_model);
            ui.activeTab = 1;
        } else if (noModel) {
            ui.modelPickerOriginRect = {actR.x, actR.y, actR.right(), actR.bottom()};
            ui.modelPickerHasOrigin = true;
            ui.showModelPicker = true;
        } else if (canRetrySingle) {
            app.retryItem(activeItem->id);
        } else if (snap.failed_count > 0) {
            app.retryFailedItems();
        } else {
            app.startJob();
        }
    }
    if (ctl::secondaryButton(dl, ImGui::GetID("##err_dismiss"), dismissLabel, sansFont, dismissR.p0(), dismissR.p1())) {
        app.dismissError();
    }
    if (retryAllVis &&
        ctl::secondaryButton(dl, ImGui::GetID("##err_retry_all"), retryAllLabel, mediumFont,
                             retryAllR.p0(), retryAllR.p1())) {
        app.retryFailedItems();
    }
    if (ctl::secondaryButton(dl, ImGui::GetID("##err_reset"), resetLabel, sansFont, resetR.p0(), resetR.p1())) {
        if (snap.inputs.size() <= 1) {
            app.clearInputs();
        } else if (activeItem) {
            app.removeInput(activeItem->path);
        }
    }
}

} // namespace wb
} // namespace upix::views::detail
