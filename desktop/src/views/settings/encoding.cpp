// views/settings/encoding.cpp — Encoding & batch defaults section for Settings.
#include "views/settings/internal.hpp"

#include <algorithm>
#include <string_view>

namespace upix::views::detail::settings {
namespace {

bool isLosslessOnlyFormat(const upix::gui::Snapshot& snap) {
    return !snap.overwrite_original &&
           (snap.format == "png" || snap.format == "gif" || snap.format == "tiff" || snap.format == "tif" ||
            snap.format == "bmp" || (snap.format == "webp" && snap.webp_lossless));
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

} // namespace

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

} // namespace upix::views::detail::settings
