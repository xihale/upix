// views/host/widgets.cpp — formatting helpers, QR canvas artwork, and port input control.
#include "views/host/internal.hpp"
#include "i18n.hpp"

#include "qrcodegen.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <unordered_map>

namespace upix::views::host_detail {
namespace {

std::string hexDigits(const std::string& fp) {
    std::string out;
    out.reserve(fp.size());
    for (size_t i = 0; i < fp.size();) {
        const unsigned char c = static_cast<unsigned char>(fp[i]);
        if (c < 0x80) {
            if (std::isxdigit(c)) out.push_back(static_cast<char>(c));
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < fp.size()) {
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < fp.size()) {
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < fp.size()) {
            i += 4;
        } else {
            ++i;
        }
    }
    return out;
}

} // namespace

std::array<std::string, 4> fpGroups(const std::string& fp) {
    const std::string raw = hexDigits(fp);
    if (raw.size() >= 16) {
        return {raw.substr(0, 4), raw.substr(4, 4), raw.substr(8, 4), raw.substr(12, 4)};
    }
    const std::string dot = "\u00B7\u00B7\u00B7\u00B7";
    return {dot, dot, dot, dot};
}

std::string dottedFp(const std::string& fp) {
    const auto g = fpGroups(fp);
    return g[0] + " \u00B7 " + g[1] + " \u00B7 " + g[2] + " \u00B7 " + g[3];
}

const char* ipKind(const std::string& ip) {
    if (ip.rfind("100.", 0) == 0) return "TS";
    if (ip.rfind("10.", 0) == 0 || ip.rfind("172.", 0) == 0) return "VPN";
    if (ip.rfind("127.", 0) == 0) return "LO";
    if (ip.empty()) return "";
    return "LAN";
}

float ctaWidth(ImFont* font, const char* label, bool withIcon) {
    using namespace upix::ui;
    const float text = calcText(font, dp(geist::type::BODY), label).x;
    const float icon = withIcon ? (dp(15.0f) + dp(geist::space::SM)) : 0.0f;
    const float grid4 = dp(4.0f);
    const float w = std::ceil((text + icon + dp(geist::space::LG) * 2.0f) / grid4) * grid4;
    return std::max(dp(108.0f), w);
}

void drawQr(ImDrawList* dl, ImVec2 well0, ImVec2 well1, const std::string& payload, bool live, ImFont* sans) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    const float lineT = hairlinePx();
    const float rLg = dp(geist::radius::LG);
    const float rMd = dp(geist::radius::MD);
    const ImU32 bezelBg = dark ? t.panelBg : t.recessed;

    // Shared recessed QR bay in both idle and live states so toggling never shifts geometry.
    dl->AddRectFilled(well0, well1, bezelBg, rLg);
    dl->AddRect(well0, well1, t.outline, rLg, 0, lineT);

    if (live && !payload.empty()) {
        try {
            static std::string gCachedQrPayload;
            static std::optional<qrcodegen::QrCode> gCachedQr;
            if (!gCachedQr || gCachedQrPayload != payload) {
                gCachedQr = qrcodegen::QrCode::encodeText(payload.c_str(), qrcodegen::QrCode::Ecc::MEDIUM);
                gCachedQrPayload = payload;
            }
            const qrcodegen::QrCode& qr = *gCachedQr;
            const int qsz = qr.getSize();
            const float wellSz = well1.x - well0.x;
            const float kFramePad = dp(8.0f);
            const float kBezelPad = dp(12.0f);
            const float maxMatrixSz = std::max(dp(64.0f), wellSz - (kFramePad + kBezelPad) * 2.0f);

            int modPx = static_cast<int>(std::floor(maxMatrixSz / static_cast<float>(std::max(qsz, 1))));
            if (modPx < 1) modPx = 1;
            const float mod = static_cast<float>(modPx);
            const float matrixSz = mod * static_cast<float>(qsz);
            const float plateSz = matrixSz + kFramePad * 2.0f;

            const ImVec2 plate0 = snapPt(well0.x + (wellSz - plateSz) * 0.5f,
                                         well0.y + (wellSz - plateSz) * 0.5f);
            const ImVec2 plate1 = snapPt(plate0.x + plateSz, plate0.y + plateSz);

            drawRegistrationMarks(dl, well0, well1, dp(6.0f), dp(8.0f), lineT, withAlpha(t.accent, 0.55f));

            dl->AddRectFilled(plate0, plate1, t.qrPaper, rMd);
            dl->AddRect(plate0, plate1, t.outline, rMd, 0, lineT);

            const float ox = plate0.x + kFramePad;
            const float oy = plate0.y + kFramePad;
            for (int qy = 0; qy < qsz; ++qy) {
                const float qy_f = static_cast<float>(qy);
                const float qy1_f = static_cast<float>(qy + 1);
                int qx = 0;
                while (qx < qsz) {
                    if (!qr.getModule(qx, qy)) {
                        ++qx;
                        continue;
                    }
                    const int runStart = qx;
                    while (qx < qsz && qr.getModule(qx, qy)) {
                        ++qx;
                    }
                    const ImVec2 m0 = snapPt(ox + static_cast<float>(runStart) * mod, oy + qy_f * mod);
                    const ImVec2 m1 = snapPt(ox + static_cast<float>(qx) * mod, oy + qy1_f * mod);
                    dl->AddRectFilled(m0, m1, t.qrInk);
                }
            }
        } catch (...) {
        }
        return;
    }

    // Idle dormant state: faint dot grid + corner marks + icon & caption.
    const float wellW = well1.x - well0.x;
    const float wellH = well1.y - well0.y;
    const float smallFs = dp(geist::type::BODY_SMALL);
    const char* hint = upix::i18n::tr(upix::i18n::Key::HostQrIdleHint);
    const std::string fitted = fitTextEllipsis(sans, smallFs, hint, std::max(dp(40.0f), wellW - dp(28.0f)));
    const ImVec2 hsz = calcText(sans, smallFs, fitted.c_str());
    const float kIconSz = dp(22.0f);
    const float kGap = dp(8.0f);
    const float totalH = kIconSz + kGap + hsz.y;
    const ImVec2 mid((well0.x + well1.x) * 0.5f, (well0.y + well1.y) * 0.5f);
    const float clearHalfW = std::max(kIconSz * 0.5f, hsz.x * 0.5f) + dp(10.0f);
    const float clearHalfH = totalH * 0.5f + dp(8.0f);

    const ImU32 dotCol = withAlpha(t.faint, dark ? 0.30f : 0.45f);
    constexpr int kCols = 7;
    constexpr int kRows = 7;
    const float inset = dp(22.0f);
    const float stepX = (wellW - inset * 2.0f) / static_cast<float>(kCols - 1);
    const float stepY = (wellH - inset * 2.0f) / static_cast<float>(kRows - 1);
    const float dotR = dp(1.1f);
    for (int gy = 0; gy < kRows; ++gy) {
        const float gy_f = static_cast<float>(gy);
        for (int gx = 0; gx < kCols; ++gx) {
            const float px = well0.x + inset + static_cast<float>(gx) * stepX;
            const float py = well0.y + inset + gy_f * stepY;
            if (std::fabs(px - mid.x) < clearHalfW && std::fabs(py - mid.y) < clearHalfH) continue;
            dl->AddCircleFilled(snapPt(px, py), dotR, dotCol);
        }
    }

    drawRegistrationMarks(dl, well0, well1, dp(6.0f), dp(8.0f), lineT, t.regMark);

    const ImVec2 iconC(mid.x, mid.y - totalH * 0.5f + kIconSz * 0.5f);
    drawIcon(dl, "qr-code", iconC, kIconSz, t.mute, dp(1.5f));
    const ImVec2 textP0(mid.x - hsz.x * 0.5f, mid.y - totalH * 0.5f + kIconSz + kGap);
    drawText(dl, sans, smallFs, snapPt(textP0), t.mute, fitted.c_str());
}

bool portInputField(ImDrawList* dl, ImGuiID id, ImVec2 a, ImVec2 b, int port, bool editable,
                    bool runningLocked, ImFont* mono, ImFont* sans, int& outPort,
                    ImDrawFlags roundFlags, bool drawBorder) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    const bool dark = geist::mode() == geist::Mode::Dark;
    const float monoFs = dp(geist::type::MONO);
    const float rMd = dp(geist::radius::MD);
    a = snapPt(a);
    b = snapPt(b);

    struct PortBuf {
        char text[12] = {};
        int synced = -1;
        bool init = false;
        bool wasActive = false;
    };
    static std::unordered_map<ImGuiID, PortBuf> bufs;
    PortBuf& buf = bufs[id];

    const ImVec2 colon = calcText(mono, monoFs, ":");
    const ImU32 fieldBg = dark ? t.container : t.recessed;

    if (!editable) {
        buf.wasActive = false;
        dl->AddRectFilled(a, b, fieldBg, rMd, roundFlags);
        if (drawBorder) {
            dl->AddRect(a, b, t.outline, rMd, roundFlags, hairlinePx());
        }

        const std::string portStr = std::to_string(port);
        const ImVec2 ps = calcText(mono, monoFs, portStr.c_str());

        static flex::Context roCtx;
        flex::Layout fx(roCtx);
        auto row = fx.row({
            .padding = flex::Edges::only(dp(10.0f), 0.0f, dp(8.0f), 0.0f),
            .gap = dp(5.0f),
            .align = flex::Align::Center,
        });
        const auto colonSlot = row.slot(flex::Fixed(colon.x), flex::Fixed(colon.y));
        const auto portSlot = row.slot(flex::Grow(1.0f).min(dp(24.0f)), flex::Fixed(ps.y));
        fx.solve(flex::Rect{a.x, a.y, std::max(0.0f, b.x - a.x), std::max(0.0f, b.y - a.y)});

        const flex::Rect cr = fx.rect(colonSlot);
        const flex::Rect pr = fx.rect(portSlot);
        drawTextCenteredY(dl, mono, monoFs, cr.x, a.y, b.y, t.faint, ":");
        drawTextCenteredY(dl, mono, monoFs, pr.x, a.y, b.y,
                          runningLocked ? t.mute : t.ink, portStr.c_str());
        if (runningLocked) {
            const bool hov = ctl::mouseIn(a, b);
            // Locked rides the shared hit contract: inert, not-allowed cursor.
            // allowWhileMenuOpen keeps that cursor request alive regardless of
            // any open menu layer, as the hand-rolled version did.
            ctl::detail::hit(ctl::detail::salt(id, 5), a, b, true, true, true);
            ctl::tooltip(dl, ctl::detail::salt(id, 4), a, b,
                         upix::i18n::tr(upix::i18n::Key::HostPortLockedTip), sans, hov, false);
        }
        return false;
    }

    if (!buf.init || (buf.synced != port && !ImGui::IsAnyItemActive())) {
        std::snprintf(buf.text, sizeof(buf.text), "%d", port);
        buf.synced = port;
        buf.init = true;
    }

    dl->AddRectFilled(a, b, fieldBg, rMd, roundFlags);

    static flex::Context edCtx;
    flex::Layout fx(edCtx);
    auto row = fx.row({
        .padding = flex::Edges::only(dp(10.0f), 0.0f, dp(8.0f), 0.0f),
        .gap = dp(5.0f),
        .align = flex::Align::Center,
    });
    const auto colonSlot = row.slot(flex::Fixed(colon.x), flex::Fixed(colon.y));
    const auto inputSlot = row.slot(flex::Grow(1.0f).min(dp(24.0f)), flex::Fixed(std::max(0.0f, b.y - a.y)));
    fx.solve(flex::Rect{a.x, a.y, std::max(0.0f, b.x - a.x), std::max(0.0f, b.y - a.y)});

    const flex::Rect cr = fx.rect(colonSlot);
    const flex::Rect ir = fx.rect(inputSlot);
    drawTextCenteredY(dl, mono, monoFs, cr.x, a.y, b.y, t.faint, ":");

    const bool drewNative = buf.wasActive;
    const float snappedMonoFs = snapFontPx(monoFs);
    const float inputW = std::max(dp(24.0f), ir.w);
    const ImVec2 cursorPos = snapPt(ir.x, a.y);
    const float portPadY =
        std::max(0.0f, drawTextPosYCentered(mono, snappedMonoFs, a.y, b.y, buf.text) - cursorPos.y);
    ImGui::PushID(static_cast<int>(id & 0x7fffffff));
    ImGui::SetCursorScreenPos(cursorPos);
    if (mono) ImGui::PushFont(mono, snappedMonoFs);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, drewNative ? t.ink : IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, portPadY));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::SetNextItemWidth(inputW);
    char item[24];
    std::snprintf(item, sizeof(item), "##port%08x", static_cast<unsigned>(id));
    const bool edited = ImGui::InputText(item, buf.text, sizeof(buf.text), ImGuiInputTextFlags_CharsDecimal);
    const bool active = ImGui::IsItemActive();
    buf.wasActive = active;
    const bool focused = active || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
    const bool itemHovered = ImGui::IsItemHovered();
    const bool deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (!drewNative) {
        drawTextCenteredY(dl, mono, monoFs, ir.x, a.y, b.y, t.ink, buf.text);
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(3);
    if (mono) ImGui::PopFont();
    ImGui::PopID();

    const bool portHovered = !focused && (ctl::mouseIn(a, b) || itemHovered);
    const float hovT = motion::hoverFactor(ctl::detail::salt(id, 3), portHovered);
    // Text-input (I-beam) mouse cursor: ImGui core never requests it over
    // InputText, so opt in whenever the mouse is anywhere on the field.
    ctl::hoverCursor(ctl::mouseIn(a, b) || itemHovered, ctl::HitKind::text);

    if (focused) {
        ctl::detail::inputFocusHalo(dl, a, b, rMd, true);
    } else if (drawBorder) {
        dl->AddRect(a, b, motion::mix(t.outline, t.outlineInput, hovT), rMd, roundFlags, hairlinePx());
    } else if (hovT > 0.01f) {
        dl->AddRect(a, b, withAlpha(t.outlineInput, hovT), rMd, roundFlags, hairlinePx());
    }

    bool changed = false;
    auto parsePort = [&](long& n) -> bool {
        char* end = nullptr;
        n = std::strtol(buf.text, &end, 10);
        return end != buf.text;
    };
    if (edited) {
        long n = 0;
        if (parsePort(n) && n >= 1024 && n <= 65535) {
            outPort = static_cast<int>(n);
            buf.synced = outPort;
            changed = (outPort != port);
        }
    }
    if (deactivated) {
        long n = 0;
        int clamped = port;
        if (parsePort(n)) {
            clamped = static_cast<int>(std::clamp<long>(n, 1024L, 65535L));
        }
        clamped = std::clamp(clamped, 1024, 65535);
        outPort = clamped;
        changed = (clamped != port);
        std::snprintf(buf.text, sizeof(buf.text), "%d", clamped);
        buf.synced = clamped;
    } else if (!active && buf.synced != port) {
        std::snprintf(buf.text, sizeof(buf.text), "%d", port);
        buf.synced = port;
    }
    return changed;
}

} // namespace upix::views::host_detail
