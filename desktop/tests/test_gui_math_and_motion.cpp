#include "app/event_wait_policy.hpp"
#include "ui/controls.hpp"
#include "ui/flex.hpp"
#include "ui/geist.hpp"
#include "ui/icon_svg.hpp"
#include "ui/icons.hpp"
#include "ui/motion.hpp"

#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <print>
#include <string>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

int main() {
    using namespace upix::ui;

    // 1. Geist Light & Dark tokens sanity
    geist::mode() = geist::Mode::Dark;
    CHECK(geist::tokens().bg == hex(0x09090B));
    CHECK(geist::tokens().wellBg == hex(0x060608));
    CHECK(geist::tokens().lowest == hex(0x060608));
    CHECK(geist::tokens().panelBg == hex(0x111114));
    CHECK(geist::tokens().surface == hex(0x111114));
    CHECK(geist::tokens().popupBg == hex(0x18181C));
    CHECK(geist::tokens().recessed == hex(0x15151A));
    CHECK(geist::tokens().outline == hex(0x232329));
    CHECK(geist::tokens().outlineStrong == hex(0x34343D));
    CHECK(geist::tokens().ctaDisabledBg == hex(0x18181C));
    CHECK(geist::tokens().ctaDisabledFg == hex(0x63636E));
    CHECK(geist::tokens().segTrack == hex(0x0C0C0F));
    CHECK(geist::tokens().segThumb == hex(0x222228));
    CHECK(geist::tokens().segBorder == hex(0x25252C));
    CHECK(geist::tokens().segFg == hex(0xFFFFFF));
    CHECK(geist::tokens().segFgMuted == hex(0x8E8E98));
    CHECK(geist::tokens().segThumbRim == rgba(255, 255, 255, 31));
    CHECK(geist::tokens().dropzoneBg == hex(0x0E0E12));
    CHECK(geist::tokens().dropzoneBorder == hex(0x2A2A32));
    CHECK(geist::tokens().switchKnobOff == hex(0xD4D4D8));
    CHECK(geist::tokens().pick == hex(0xD4A04A));
    CHECK(geist::tokens().tagBg == hex(0x1F1F1F));
    CHECK(geist::tokens().accent == hex(0x3291FF));
    CHECK(geist::tokens().regMark == hex(0x404040));
    CHECK(geist::tokens().error == hex(0xE5484D));
    CHECK(geist::tokens().errorHover == hex(0xFF6169));
    CHECK(geist::tokens().dangerBg == rgba(229, 72, 77, 36));
    CHECK(geist::tokens().dangerBgHover == rgba(229, 72, 77, 61));
    CHECK(geist::tokens().dangerBgPress == rgba(229, 72, 77, 82));
    CHECK(geist::tokens().veilAlpha == 0.82f);
    CHECK(geist::tokens().scrimAlpha == 0.72f);
    CHECK(geist::tokens().curtainHaloAlpha == 0.72f);
    geist::mode() = geist::Mode::Light;
    CHECK(geist::tokens().bg == hex(0xFAFAFA));
    CHECK(geist::tokens().wellBg == hex(0xFAFAFA));
    CHECK(geist::tokens().panelBg == hex(0xFFFFFF));
    CHECK(geist::tokens().surface == hex(0xFFFFFF));
    CHECK(geist::tokens().recessed == hex(0xF4F4F4));
    CHECK(geist::tokens().outline == hex(0xEAEAEA));
    CHECK(geist::tokens().outlineStrong == hex(0xD4D4D4));
    CHECK(geist::tokens().ctaDisabledBg == hex(0xF3F3F3));
    CHECK(geist::tokens().ctaDisabledFg == hex(0x999999));
    CHECK(geist::tokens().segTrack == hex(0xF5F5F5));
    CHECK(geist::tokens().segBorder == hex(0xE6E6E6));
    CHECK(geist::tokens().segThumb == hex(0xFFFFFF));
    CHECK(geist::tokens().segThumbRim == rgba(0, 0, 0, 15));
    CHECK(geist::tokens().dropzoneBg == hex(0xFFFFFF));
    CHECK(geist::tokens().dropzoneBorder == hex(0xDCDCDC));
    CHECK(geist::tokens().switchKnobOff == hex(0xFFFFFF));
    CHECK(geist::tokens().tagBg == hex(0xEBEBEB));
    CHECK(geist::tokens().regMark == hex(0xD4D4D4));
    CHECK(geist::tokens().error == hex(0xEE0000));
    CHECK(geist::tokens().errorHover == hex(0xC50000));
    CHECK(geist::tokens().dangerBg == rgba(238, 0, 0, 15));
    CHECK(geist::tokens().dangerBgHover == rgba(238, 0, 0, 31));
    CHECK(geist::tokens().dangerBgPress == rgba(238, 0, 0, 46));
    CHECK(geist::tokens().accent == hex(0x0070F3));
    CHECK(geist::tokens().pick == hex(0xA16207));
    CHECK(geist::tokens().veilAlpha == 0.82f);
    CHECK(geist::tokens().scrimAlpha == 0.48f);
    CHECK(geist::tokens().curtainHaloAlpha == 0.72f);
    CHECK(geist::tokens().checkerA != geist::tokens().checkerB);
    geist::mode() = geist::Mode::Dark;

    static_assert(geist::type::PAGE_TITLE == 23.0f);
    static_assert(geist::type::SUBHEADING == 19.0f);
    static_assert(geist::type::BODY == 15.0f);
    static_assert(geist::type::BODY_SMALL == 12.5f);
    static_assert(geist::type::LABEL == 13.0f);
    static_assert(geist::type::MONO == 12.5f);
    static_assert(geist::type::EYEBROW == 11.0f);
    static_assert(ctl::geom::SEG_PAD == 4.0f && ctl::geom::SEG_TRACK_R == 8.0f && ctl::geom::SEG_PILL_R == 4.0f);
    static_assert(ctl::geom::SEG_H == 42.0f && ctl::geom::SEG_H_COMPACT == 38.0f && ctl::geom::TOPBAR_H == 52.0f);
    static_assert(ctl::geom::TOGGLE_W == 32.0f && ctl::geom::TOGGLE_H == 18.0f);
    static_assert(ctl::geom::TOGGLE_KNOB == 14.0f && ctl::geom::TOGGLE_TRAVEL == 14.0f);
    static_assert(ctl::geom::SLIDER_TRACK == 4.0f && ctl::geom::SLIDER_KNOB == 14.0f);

    // 2. Physical-pixel grid snapping & dp() scaling helpers (Best Practice A)
    currentDpiScale() = 1.25f;
    CHECK(std::fabs(hairlinePx() - 1.0f) < 1e-5f);
    CHECK(std::fabs(snapPx(10.3f) - 10.0f) < 1e-5f);
    CHECK(std::fabs(snapPx(10.6f) - 11.0f) < 1e-5f);
    CHECK(std::fabs(dp(10.0f) - 12.5f) < 1e-5f);
    CHECK(std::fabs(dpI(10.0f) - 13.0f) < 1e-5f);
    CHECK(std::fabs(dpI(12.0f) - 15.0f) < 1e-5f);
    currentDpiScale() = 1.5f;
    CHECK(std::fabs(hairlinePx() - 1.0f) < 1e-5f);
    CHECK(std::fabs(dp(10.0f) - 15.0f) < 1e-5f);
    CHECK(std::fabs(dp(15.0f) - 22.5f) < 1e-5f);
    CHECK(std::fabs(dpI(15.0f) - 23.0f) < 1e-5f);
    currentDpiScale() = 1.0f;
    CHECK(std::fabs(hairlinePx() - 1.0f) < 1e-5f);
    CHECK(std::fabs(dp(10.0f) - 10.0f) < 1e-5f);

    // 3. Magnetic 5-tick quality slider math (0/25/50/75/100% within 2.2%)
    CHECK(ctl::quantizeSliderValue(0.015f, 1, 100) == 1);
    CHECK(ctl::quantizeSliderValue(0.240f, 1, 100) == 26); // 0.25 * 99 + 1 = 25.75 -> 26
    CHECK(ctl::quantizeSliderValue(0.510f, 0, 100) == 50);
    CHECK(ctl::quantizeSliderValue(0.735f, 0, 100) == 75);
    CHECK(ctl::quantizeSliderValue(0.985f, 0, 100) == 100);
    CHECK(ctl::quantizeSliderValue(0.600f, 0, 100) == 60);

    // 4. Zero entrance motion & spring settling in deterministic headless clock
    motion::beginHeadlessMotion(1);
    motion::reduceMotion() = false;

    const ImGuiID pillId = 1001;
    const float first = motion::springTo(pillId, 180.0f, motion::selectionParams(), 180.0f);
    CHECK(std::fabs(first - 180.0f) < 1e-4f);
    for (int f = 0; f < 5; ++f) {
        motion::stepMotionFrame(1.0f / 60.0f);
        const float steady = motion::springTo(pillId, 180.0f, motion::selectionParams(), 180.0f);
        CHECK(std::fabs(steady - 180.0f) < 1e-4f);
    }

    float cur = 180.0f;
    for (int f = 0; f < 20; ++f) {
        motion::stepMotionFrame(1.0f / 60.0f);
        cur = motion::springTo(pillId, 240.0f, motion::selectionParams(250.0f), 240.0f);
    }
    CHECK(std::fabs(cur - 240.0f) < 0.25f);

    // 5. reduceMotion snaps instantaneously
    motion::reduceMotion() = true;
    motion::stepMotionFrame(1.0f / 60.0f);
    CHECK(std::fabs(motion::springTo(pillId, 60.0f, motion::selectionParams(), 60.0f) - 60.0f) < 1e-5f);
    CHECK(std::fabs(motion::approach(2002, 0.25f, motion::BASE, 1.0f) - 0.25f) < 1e-5f);
    motion::reduceMotion() = false;

    // 6. Bounded slot eviction removes dormant entries after >600 idle frames
    motion::resetMotionState();
    for (ImGuiID i = 1; i <= 500; ++i) {
        motion::springTo(5000 + i, 10.0f, motion::PRESS, 10.0f);
        motion::approach(8000 + i, 1.0f, motion::FAST, 1.0f);
    }
    CHECK(motion::activeMotionSlots() == 1000);
    for (int f = 0; f < 750; ++f) {
        motion::stepMotionFrame(1.0f / 60.0f);
    }
    motion::springTo(999999, 1.0f, motion::PRESS, 1.0f);
    motion::approach(999998, 1.0f, motion::FAST, 1.0f);
    CHECK(motion::activeMotionSlots() == 2);

    motion::endHeadlessMotion();

    // 7. Flexbox layout solver — headless, zero-alloc, DPI-aware
    auto near = [](float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; };
    flex::Context fxCtx;

    // 7a. Row & Column basic distribution + LTRB padding + gap
    {
        flex::Layout fx(fxCtx);
        auto r = fx.row({.padding = flex::Edges::only(10.0f, 8.0f, 14.0f, 12.0f), .gap = 6.0f});
        auto a = r.slot(flex::Fixed(50.0f), flex::Fixed(20.0f));
        auto b = r.slot(flex::Grow(1.0f), flex::Fixed(20.0f));
        auto c = r.slot(flex::Grow(2.0f), flex::Fixed(20.0f));
        fx.solve(flex::Rect{100.0f, 50.0f, 300.0f, 80.0f}, false);
        // Inner width = 300 - 10 - 14 = 276; gaps = 12; remaining after 50 = 214 -> 1:2 = 71.333 / 142.667
        const flex::Rect ra = fx.rect(a);
        const flex::Rect rb = fx.rect(b);
        const flex::Rect rc = fx.rect(c);
        CHECK(near(ra.x, 110.0f) && near(ra.y, 58.0f) && near(ra.w, 50.0f) && near(ra.h, 20.0f));
        CHECK(near(rb.x, 166.0f) && near(rb.w, 214.0f / 3.0f));
        CHECK(near(rc.x, rb.right() + 6.0f) && near(rc.w, 428.0f / 3.0f));
        CHECK(near(rc.right(), 100.0f + 300.0f - 14.0f));
        // ImVec4 / p0 / p1 helpers match rect
        const ImVec4 v4 = fx.vec4(a);
        CHECK(near(v4.x, ra.p0().x) && near(v4.y, ra.p0().y) && near(v4.z, ra.p1().x) && near(v4.w, ra.p1().y));
    }

    // 7b. Column distribution with Fixed + Grow weights + min/max clamping freeze loop
    {
        flex::Layout fx(fxCtx);
        auto c = fx.col({.padding = flex::Edges::all(12.0f), .gap = 8.0f});
        auto s0 = c.slot(flex::Auto(), flex::Fixed(40.0f));
        auto s1 = c.slot(flex::Auto(), flex::Grow(1.0f).max(60.0f));
        auto s2 = c.slot(flex::Auto(), flex::Grow(1.0f));
        fx.solve(flex::Rect{0.0f, 0.0f, 200.0f, 300.0f}, false);
        // Inner H = 300 - 24 = 276; gaps = 16; remaining after 40 = 220 -> s1 caps at 60, s2 gets 160
        CHECK(near(fx.rect(s0).h, 40.0f) && near(fx.rect(s0).w, 176.0f));
        CHECK(near(fx.rect(s1).h, 60.0f));
        CHECK(near(fx.rect(s2).h, 160.0f));
        CHECK(near(fx.rect(s2).bottom(), 288.0f));
    }

    // 7c. Shrink overflow redistribution (weighted + min-clamp freeze redistribution)
    {
        flex::Layout fx(fxCtx);
        auto r = fx.row({.gap = 10.0f});
        auto a = r.slot(flex::Shrink(200.0f, 1.0f).min(150.0f), flex::Fixed(30.0f));
        auto b = r.slot(flex::Shrink(200.0f, 1.0f).min(40.0f), flex::Fixed(30.0f));
        fx.solve(flex::Rect{0.0f, 0.0f, 270.0f, 30.0f}, false);
        // Inner = 270, gap = 10 -> available for items = 260 (overflow 140).
        // `a` clamps at min 150 (absorbs 50), `b` absorbs remaining 90 -> 110.
        CHECK(near(fx.rect(a).w, 150.0f));
        CHECK(near(fx.rect(b).w, 110.0f));
        CHECK(near(fx.rect(b).right(), 270.0f));

        // Unequal shrink weights with equal basis
        flex::Layout fx2(fxCtx);
        auto r2 = fx2.row({});
        auto x = r2.slot(flex::Shrink(200.0f, 2.0f), flex::Fixed(20.0f));
        auto y = r2.slot(flex::Shrink(200.0f, 1.0f), flex::Fixed(20.0f));
        fx2.solve(flex::Rect{0.0f, 0.0f, 250.0f, 20.0f}, false);
        // Overflow 150 split 2:1 -> x shrinks by 100 (to 100), y shrinks by 50 (to 150)
        CHECK(near(fx2.rect(x).w, 100.0f));
        CHECK(near(fx2.rect(y).w, 150.0f));
    }

    // 7d. Justify modes (Start, Center, End, SpaceBetween, SpaceAround, SpaceEvenly)
    {
        auto testJustify = [&](flex::Justify j, float gap, float& x0, float& x1) {
            flex::Layout fx(fxCtx);
            auto r = fx.row({.gap = gap, .justify = j});
            auto s0 = r.slot(flex::Fixed(30.0f), flex::Fixed(20.0f));
            auto s1 = r.slot(flex::Fixed(50.0f), flex::Fixed(20.0f));
            fx.solve(flex::Rect{0.0f, 0.0f, 200.0f, 40.0f}, false);
            x0 = fx.rect(s0).x;
            x1 = fx.rect(s1).x;
        };
        float x0 = 0.0f, x1 = 0.0f;
        testJustify(flex::Justify::Start, 10.0f, x0, x1);
        CHECK(near(x0, 0.0f) && near(x1, 40.0f));

        testJustify(flex::Justify::Center, 10.0f, x0, x1);
        // Used = 30+10+50 = 90 -> free = 110 -> offset = 55
        CHECK(near(x0, 55.0f) && near(x1, 95.0f));

        testJustify(flex::Justify::End, 10.0f, x0, x1);
        CHECK(near(x0, 110.0f) && near(x1, 150.0f));

        testJustify(flex::Justify::SpaceBetween, 10.0f, x0, x1);
        CHECK(near(x0, 0.0f) && near(x1, 150.0f));

        testJustify(flex::Justify::SpaceEvenly, 0.0f, x0, x1);
        // Free = 120 across 3 gaps = 40 each -> x0=40, x1=40+30+40=110
        CHECK(near(x0, 40.0f) && near(x1, 110.0f));

        // Single-item SpaceBetween stays at start
        flex::Layout fxSingle(fxCtx);
        auto rs = fxSingle.row({.justify = flex::Justify::SpaceBetween});
        auto single = rs.slot(flex::Fixed(40.0f), flex::Fixed(20.0f));
        fxSingle.solve(flex::Rect{0.0f, 0.0f, 200.0f, 40.0f}, false);
        CHECK(near(fxSingle.rect(single).x, 0.0f));
    }

    // 7e. Align modes (Start, Center, End, Stretch) & AlignSelf overrides & margins
    {
        flex::Layout fx(fxCtx);
        auto r = fx.row({.padding = flex::Edges::xy(10.0f, 10.0f), .gap = 8.0f, .align = flex::Align::Center});
        auto sDef = r.slot(flex::Fixed(20.0f), flex::Fixed(20.0f));
        auto sStart = r.slot(flex::Fixed(20.0f), flex::Fixed(20.0f), flex::AlignSelf::Start);
        auto sEnd = r.slot(flex::Fixed(20.0f), flex::Fixed(20.0f), flex::AlignSelf::End);
        auto sStretch = r.slot(flex::Fixed(20.0f), flex::Auto(), flex::AlignSelf::Stretch);
        auto sMargin = r.slot(flex::Fixed(20.0f), flex::Fixed(20.0f), flex::AlignSelf::Start,
                              flex::Edges::only(4.0f, 6.0f, 0.0f, 0.0f));
        fx.solve(flex::Rect{0.0f, 0.0f, 300.0f, 80.0f}, false);
        // Inner Y = [10, 70], innerH = 60
        CHECK(near(fx.rect(sDef).y, 30.0f) && near(fx.rect(sDef).h, 20.0f));
        CHECK(near(fx.rect(sStart).y, 10.0f));
        CHECK(near(fx.rect(sEnd).y, 50.0f));
        CHECK(near(fx.rect(sStretch).y, 10.0f) && near(fx.rect(sStretch).h, 60.0f));
        CHECK(near(fx.rect(sMargin).x, fx.rect(sStretch).right() + 8.0f + 4.0f));
        CHECK(near(fx.rect(sMargin).y, 10.0f + 6.0f));
    }

    // 7f. Nested containers, auto-sized card pre-solve height, and hidden slot (zero phantom gap)
    {
        flex::Layout fx(fxCtx);
        auto page = fx.col({.padding = flex::Edges::all(16.0f), .gap = 12.0f});
        auto card = page.col({.padding = flex::Edges::all(12.0f), .gap = 8.0f});

        auto row1 = card.row({.gap = 8.0f, .align = flex::Align::Center});
        auto r1Icon = row1.slot(flex::Fixed(22.0f), flex::Fixed(22.0f));
        auto r1Title = row1.slot(flex::Grow(1.0f), flex::Fixed(18.0f));
        auto r1Badge = row1.slot(flex::Fixed(40.0f), flex::Fixed(20.0f));

        auto hiddenDivider = card.slot(flex::Auto(), flex::Fixed(1.0f), flex::AlignSelf::Auto, {}, false);
        auto visibleDivider = card.slot(flex::Auto(), flex::Fixed(1.0f));

        auto row2 = card.row({.gap = 6.0f});
        auto r2Left = row2.slot(flex::Grow(1.0f), flex::Fixed(24.0f));
        auto r2Right = row2.slot(flex::Fixed(64.0f), flex::Fixed(24.0f));

        const flex::Rect pageRect = fx.solveWidth(ImVec2(0.0f, 0.0f), 400.0f, false);
        // Page inner W = 368 -> Card inner W = 344.
        // Card H = 12 + 22 (row1) + 8 + 1 (visibleDivider, hidden skipped!) + 8 + 24 (row2) + 12 = 87.
        // Page H = 16 + 87 + 16 = 119.
        CHECK(near(card.rect().w, 368.0f));
        CHECK(near(card.rect().h, 87.0f));
        CHECK(near(pageRect.h, 119.0f));
        CHECK(!fx.isVisible(hiddenDivider) && fx.rect(hiddenDivider).empty());
        CHECK(near(fx.rect(visibleDivider).y, row1.rect().bottom() + 8.0f));
        CHECK(near(fx.rect(r1Icon).w, 22.0f));
        CHECK(near(fx.rect(r1Title).w, 344.0f - 22.0f - 40.0f - 16.0f));
        CHECK(near(fx.rect(r1Badge).right(), card.rect().right() - 12.0f));
        CHECK(near(fx.rect(r2Left).w, 344.0f - 64.0f - 6.0f));
        CHECK(near(fx.rect(r2Right).right(), card.rect().right() - 12.0f));
    }

    // 7g. Horizontal Wrap + measured() callback (wrapped text height)
    {
        flex::Layout fx(fxCtx);
        auto col = fx.col({.padding = flex::Edges::all(10.0f), .gap = 10.0f});
        auto chips = col.row({.gap = 8.0f, .rowGap = 6.0f, .wrap = flex::Wrap::Wrap});
        flex::Slot chip[4];
        for (int i = 0; i < 4; ++i) {
            chip[i] = chips.slot(flex::Fixed(80.0f), flex::Fixed(24.0f));
        }
        // Measured text node wraps to 2 lines when width < 250, 1 line when >= 250.
        const float lineH = 16.0f;
        auto textSlot = col.measured(
            [lineH](float availW, float /*availH*/) -> flex::IntrinsicSize {
                const int lines = (availW < 250.0f) ? 2 : 1;
                return {std::min(availW, 250.0f), lineH * static_cast<float>(lines)};
            },
            flex::Grow(1.0f), flex::Auto());

        const flex::Rect r = fx.solveWidth(ImVec2(0.0f, 0.0f), 220.0f, false);
        // Inner W = 200 -> 2 chips per line (80+8+80=168 <= 200, 3rd chip 256 > 200 wraps!)
        // Chips H = 24 + 6 + 24 = 54. Text availW = 200 < 250 -> 2 lines -> 32.
        // Total H = 10 + 54 + 10 + 32 + 10 = 116.
        CHECK(near(fx.rect(chip[0]).x, 10.0f) && near(fx.rect(chip[0]).y, 10.0f));
        CHECK(near(fx.rect(chip[1]).x, 98.0f) && near(fx.rect(chip[1]).y, 10.0f));
        CHECK(near(fx.rect(chip[2]).x, 10.0f) && near(fx.rect(chip[2]).y, 40.0f));
        CHECK(near(fx.rect(chip[3]).x, 98.0f) && near(fx.rect(chip[3]).y, 40.0f));
        CHECK(near(fx.rect(textSlot).h, 32.0f));
        CHECK(near(r.h, 116.0f));
    }

    // 7h. Zero-allocation steady-state frame reuse
    {
        flex::Context reuseCtx;
        auto buildAndSolve = [&]() {
            flex::Layout fx(reuseCtx);
            auto root = fx.col({.padding = flex::Edges::all(16.0f), .gap = 10.0f});
            auto top = root.row({.gap = 8.0f, .wrap = flex::Wrap::Wrap});
            for (int i = 0; i < 6; ++i) top.slot(flex::Fixed(70.0f), flex::Fixed(24.0f));
            auto mid = root.row({.gap = 12.0f});
            mid.slot(flex::Grow(1.0f), flex::Fixed(40.0f));
            mid.slot(flex::Fixed(100.0f), flex::Fixed(40.0f));
            fx.solve(flex::Rect{0.0f, 0.0f, 360.0f, 200.0f}, true);
        };
        buildAndSolve(); // warm-up frame 1
        const size_t capNodes = reuseCtx.nodeCapacity();
        const size_t capItems = reuseCtx.scratchItemCapacity();
        const size_t capLines = reuseCtx.scratchLineCapacity();
        for (int frame = 0; frame < 500; ++frame) {
            buildAndSolve();
            CHECK(reuseCtx.nodeCapacity() == capNodes);
            CHECK(reuseCtx.scratchItemCapacity() == capItems);
            CHECK(reuseCtx.scratchLineCapacity() == capLines);
        }
    }

    // 7i. Physical-pixel snapping at 1.25x & 1.5x (integer physical grid alignment, seamless adjacent edges)
    for (float scale : {1.25f, 1.5f}) {
        currentDpiScale() = scale;
        const float w = dp(100.0f);
        const float h = dp(20.0f);
        flex::Layout fx(fxCtx);
        auto r = fx.row({.gap = 0.0f});
        auto c0 = r.slot(flex::Grow(1.0f), flex::Fixed(h));
        auto c1 = r.slot(flex::Grow(1.0f), flex::Fixed(h));
        auto c2 = r.slot(flex::Grow(1.0f), flex::Fixed(h));
        fx.solve(flex::Rect{0.0f, 0.0f, w, h}, true);
        const flex::Rect r0 = fx.rect(c0);
        const flex::Rect r1 = fx.rect(c1);
        const flex::Rect r2 = fx.rect(c2);
        auto onPhysGrid = [&](float v) { return near(v, std::round(v), 1e-4f); };
        CHECK(onPhysGrid(r0.x) && onPhysGrid(r0.right()));
        CHECK(onPhysGrid(r1.x) && onPhysGrid(r1.right()));
        CHECK(onPhysGrid(r2.x) && onPhysGrid(r2.right()));
        CHECK(near(r0.right(), r1.x, 1e-5f));
        CHECK(near(r1.right(), r2.x, 1e-5f));
        CHECK(near(r2.right(), w, 1e-5f));
    }
    currentDpiScale() = 1.0f;

    // 8. UTF-8 non-ASCII detection for eyebrowHeader CJK vs ASCII typography
    CHECK(hasNonAsciiUtf8("模型"));
    CHECK(hasNonAsciiUtf8("推理引擎"));
    CHECK(hasNonAsciiUtf8("Upix 模型"));
    CHECK(ctl::hasNonAsciiUtf8("导出设置"));
    CHECK(!hasNonAsciiUtf8("REAL-ESRGAN V3"));
    CHECK(!hasNonAsciiUtf8("Settings 123"));
    CHECK(!hasNonAsciiUtf8(""));
    CHECK(!hasNonAsciiUtf8(nullptr));
    static_assert(static_cast<int>(ctl::Finish::Capsule) >= 0);

    // -----------------------------------------------------------------------
    // 9–12. Registry-driven UI contract matrix (absorbs the former
    // hand-written per-control probe blocks 9–12; coverage only grew).
    //
    // Shape: one table of controls (`kControlRegistry`) + one set of generic
    // invariant drivers. Every row × state {default, disabled, locked,
    // menu-layer} × probe {mouse outside, hovering, pressed, clicked} asserts
    // the spec invariant table:
    //
    //   | state    | click class | text class | common                     |
    //   |----------|-------------|------------|----------------------------|
    //   | hover    | Hand        | TextInput  | hover is exclusive         |
    //   | locked   | NotAllowed  | NotAllowed | zero activation            |
    //   | disabled | no request  | no request | zero activation            |
    //   | menu     | inert       | inert      | allowWhileMenuOpen except  |
    //
    // The menu layer is constructed headless exactly the way
    // ctl::menuLayerActive() reads it — a real ImGui popup opened with
    // OpenPopup and rendered with BeginPopup — and the driver CHECKs
    // menuLayerActive() in every probe frame, so a construction failure or a
    // leak fails loudly instead of passing vacuously.
    // -----------------------------------------------------------------------
    motion::resetMotionState(); // controls first-seed their springs cleanly
    {
        ImGuiContext* matrixCtx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(560.0f, 420.0f);
        io.DeltaTime = 1.0f / 60.0f;
        io.ConfigInputTrickleEventQueue = false; // queued events map 1:1 onto frames
        io.Fonts->AddFontDefault();
        io.Fonts->Build();

        constexpr ImGuiWindowFlags kProbeWindowFlags = ImGuiWindowFlags_NoTitleBar |
                                                       ImGuiWindowFlags_NoScrollbar |
                                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove;
        const ImVec2 kAway(5.0f, 5.0f); // hover-free corner of the probe window
        const ImVec2 kProbeWinPos(0.0f, 0.0f);
        const ImVec2 kProbeWinSize(560.0f, 420.0f);
        constexpr const char* kMenuLayerPopup = "##matrix_menu_layer";
        const ImVec2 kMenuLayerPos(430.0f, 300.0f); // far from every probe point
        constexpr ImGuiID kSelectId = 20010;

        // What one probe frame observed about the control under test.
        struct MatrixProbe {
            ImVec2 target{};      // absolute point over the control's hit region
            bool hovered = false;
            bool engaged = false; // active/focused (text controls engage on click)
            bool fired = false;   // completed activation (click, value commit, own menu)
            bool hoverValid = false; // hovered readable on the observed frame
            ImGuiMouseCursor cursor = ImGuiMouseCursor_Arrow;
            bool menuGate = false; // observed ctl::menuLayerActive() that frame
        };

        struct ControlRow {
            const char* name;
            ctl::HitKind kind;
            bool enableable;  // control exposes a disabled state
            bool lockable;    // control exposes a locked state
            bool wiresLockedCursor = true; // locked reaches hit() as enabled+locked (NotAllowed)
            bool allowWhileMenuOpen = false; // stays interactive while the menu layer is up
            bool pressApplies = false;  // interaction applies while held (drag-style)
            bool clickEngages = false;  // text controls: click engages focus instead of completing
            bool needsMenuCleanup = false; // opens its own popup on click (selectField)
            std::function<void()> resetState = nullptr;
            std::function<void(MatrixProbe&, bool enabled, bool locked, bool menu)> draw;
        };

        int segCurrent = 0;
        int tabsCurrent = 0;
        int selCurrent = 0;
        int sliderValue = 0;
        int fieldValue = 50;
        int dimValue = 0;
        bool toggleChecked = false;
        char searchBuf[32] = {};
        const char* const segLabels[] = {"Day", "Week", "Month"};
        const char* const tabLabels[] = {"One", "Two"};
        const char* const selLabels[] = {"Alpha", "Beta"};

        // registry: kControlRegistry — every headless-drivable interactive control,
        // one row each (name, HitKind, enableable, lockable, allowWhileMenuOpen,
        // pressApplies, clickEngages, own-menu cleanup, state reset, draw lambda).
        // A future control inherits every invariant above by adding one row.
        // Display-only components (eyebrowHeader, familyGroupChip, metaChip,
        // recChip, badge, tooltip, progressBar) have no interaction surface to
        // drive; scrollThumb and modalDismiss keep dedicated parametrized
        // drivers below.
        const ControlRow kControlRegistry[] = {
            {.name = "primaryCta", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(100.0f, 53.0f);
                     p.fired |= ctl::primaryCta(ImGui::GetWindowDrawList(), 20003, "Start",
                                                ImGui::GetFont(), ImVec2(30.0f, 30.0f),
                                                ImVec2(170.0f, 76.0f), en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "secondaryButton", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(100.0f, 53.0f);
                     p.fired |= ctl::secondaryButton(ImGui::GetWindowDrawList(), 20004, "Save",
                                                     ImGui::GetFont(), ImVec2(30.0f, 30.0f),
                                                     ImVec2(170.0f, 76.0f), nullptr, en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "quietButton", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(100.0f, 53.0f);
                     p.fired |= ctl::quietButton(ImGui::GetWindowDrawList(), 20005, "More",
                                                 ImGui::GetFont(), ImVec2(30.0f, 30.0f),
                                                 ImVec2(170.0f, 76.0f), nullptr, en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "iconAction", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(52.0f, 52.0f);
                     p.fired |= ctl::iconAction(ImGui::GetWindowDrawList(), 20006, ImVec2(30.0f, 30.0f),
                                                44.0f, "search", nullptr, ImGui::GetFont(),
                                                ctl::geom::ICON, geist::radius::MD, en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "confirmButton", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .resetState = [&] { ctl::disarmConfirm(20007); },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(100.0f, 53.0f);
                     p.fired |= ctl::confirmButton(ImGui::GetWindowDrawList(), 20007, "Delete",
                                                   "Confirm?", ImGui::GetFont(), ImVec2(30.0f, 30.0f),
                                                   ImVec2(170.0f, 76.0f), en) ||
                                ctl::isConfirmArmed(20007); // first click arms, that is activation
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "segmented", .kind = ctl::HitKind::click, .enableable = false, .lockable = true,
             .wiresLockedCursor = false, // segmented passes enabled=!locked: locked is dim+inert, no cursor
             .resetState = [&] { segCurrent = 0; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool lk, bool menu) {
                     (void)en; // segmented has no enabled parameter; `locked` is its inert state
                     p.target = ImVec2(34.0f + ((150.0f - 8.0f) / 3.0f) * 2.5f, 51.0f); // last segment
                     p.fired |= ctl::segmented(ImGui::GetWindowDrawList(), 20008, ImVec2(30.0f, 30.0f),
                                               ImVec2(150.0f, 42.0f), segLabels, 3, segCurrent,
                                               ImGui::GetFont(), geist::type::BODY, lk);
                     p.hovered = !menu && ImGui::IsItemHovered(); // target sits on the last-submitted segment
                     p.hoverValid = true;
                 }},
            {.name = "underlineTabs", .kind = ctl::HitKind::click, .enableable = false, .lockable = true,
             .wiresLockedCursor = false, // underlineTabs passes enabled=!locked: locked is dim+inert, no cursor
             .resetState = [&] { tabsCurrent = 0; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool lk, bool menu) {
                     (void)en; // underlineTabs has no enabled parameter either
                     const float w1 = std::ceil(calcText(ImGui::GetFont(), geist::type::BODY, "One").x) + 4.0f;
                     const float w2 = std::ceil(calcText(ImGui::GetFont(), geist::type::BODY, "Two").x) + 4.0f;
                     p.target = ImVec2(30.0f + w1 + geist::space::LG + w2 * 0.5f, 47.0f); // last tab
                     p.fired |= ctl::underlineTabs(ImGui::GetWindowDrawList(), 20009, ImVec2(30.0f, 30.0f),
                                                   ImVec2(240.0f, 34.0f), tabLabels, 2, tabsCurrent,
                                                   ImGui::GetFont(), geist::type::BODY,
                                                   geist::space::LG, lk);
                     p.hovered = !menu && ImGui::IsItemHovered(); // target sits on the last-submitted tab
                     p.hoverValid = true;
                 }},
            {.name = "selectField", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .needsMenuCleanup = true,
             .resetState = [&] { selCurrent = 0; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(100.0f, 47.0f);
                     p.fired |= ctl::selectField(ImGui::GetWindowDrawList(), kSelectId,
                                                 ImVec2(30.0f, 30.0f), ImVec2(140.0f, 34.0f),
                                                 selLabels, 2, selCurrent, ImGui::GetFont(), en);
                     ImGui::PushID(static_cast<int>(kSelectId & 0x7fffffff));
                     const bool ownMenuOpen = ImGui::IsPopupOpen("##select");
                     ImGui::PopID();
                     if (ownMenuOpen) p.fired = true; // trigger click opened its option menu
                     p.hovered = (!menu && !ownMenuOpen) ? ImGui::IsItemHovered() : false;
                     p.hoverValid = !ownMenuOpen; // once open, the last item is an option row
                 }},
            {.name = "qualitySlider", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .pressApplies = true,
             .resetState = [&] { sliderValue = 0; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(174.0f, 39.0f);
                     p.fired |= ctl::qualitySlider(ImGui::GetWindowDrawList(), 20011,
                                                   ImVec2(30.0f, 30.0f), 160.0f, sliderValue, 0, 100, en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
            {.name = "qualityField", .kind = ctl::HitKind::text, .enableable = true, .lockable = false,
             .clickEngages = true,
             .resetState = [&] { fieldValue = 50; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(58.0f, 43.0f);
                     p.fired |= ctl::qualityField(nullptr, 20012, ImVec2(30.0f, 30.0f), fieldValue, 0, 100,
                                                  nullptr, en);
                     const bool fresh = en && !menu; // disabled & menu-gated paths submit no item
                     p.hovered = fresh && ImGui::IsItemHovered();
                     p.engaged = fresh && ImGui::IsItemActive();
                     p.hoverValid = true;
                 }},
            {.name = "dimensionInput", .kind = ctl::HitKind::text, .enableable = true, .lockable = false,
             .clickEngages = true,
             .resetState = [&] { dimValue = 0; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(90.0f, 43.0f);
                     p.fired |= ctl::dimensionInput(nullptr, 20014, ImVec2(30.0f, 30.0f), 120.0f,
                                                    dimValue, 0, 16384, nullptr, en);
                     const bool fresh = en && !menu; // disabled & menu-gated paths submit no item
                     p.hovered = fresh && ImGui::IsItemHovered();
                     p.engaged = fresh && ImGui::IsItemActive();
                     p.hoverValid = true;
                 }},
            {.name = "searchBox", .kind = ctl::HitKind::text, .enableable = false, .lockable = false,
             .clickEngages = true,
             .resetState = [&] { searchBuf[0] = '\0'; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     (void)en; // searchBox has no enabled parameter: disabled/locked cells are skipped
                     p.target = ImVec2(130.0f, 47.0f);
                     p.fired |= ctl::searchBox(nullptr, 20013, ImVec2(30.0f, 30.0f), 200.0f, 34.0f,
                                               searchBuf, sizeof(searchBuf), "Search", nullptr, false);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.engaged = !menu && ImGui::IsItemActive();
                     p.hoverValid = true;
                 }},
            {.name = "toggle", .kind = ctl::HitKind::click, .enableable = true, .lockable = false,
             .resetState = [&] { toggleChecked = false; },
             .draw =
                 [&](MatrixProbe& p, bool en, bool, bool menu) {
                     p.target = ImVec2(46.0f, 39.0f);
                     p.fired |= ctl::toggle(ImGui::GetWindowDrawList(), 20015, ImVec2(30.0f, 30.0f),
                                            toggleChecked, en);
                     p.hovered = !menu && ImGui::IsItemHovered();
                     p.hoverValid = true;
                 }},
        };

        auto findRow = [&](const char* n) -> const ControlRow& {
            for (const ControlRow& r : kControlRegistry) {
                if (std::strcmp(r.name, n) == 0) return r;
            }
            std::println(stderr, "registry row {} missing", n);
            std::exit(1);
        };

        MatrixProbe st;

        // One frame of the probe window: draws `row`, records the observation,
        // opens/renders the menu-layer popup when `wantGate`, and CHECKs that
        // ctl::menuLayerActive() matches the constructed state every frame.
        auto runFrame = [&](const ControlRow& row, bool en, bool lk, bool wantGate, int mousePhase,
                            int keyPhase, const ImVec2& at, bool allowOwnMenu = false,
                            bool constructMenu = false) {
            if (mousePhase == 1) io.AddMouseButtonEvent(0, true);
            if (mousePhase == 2) io.AddMouseButtonEvent(0, false);
            if (keyPhase == 1) io.AddKeyEvent(ImGuiKey_Escape, true);
            if (keyPhase == 2) io.AddKeyEvent(ImGuiKey_Escape, false);
            io.MousePos = at;
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(kProbeWinPos);
            ImGui::SetNextWindowSize(kProbeWinSize);
            ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
            if (constructMenu && !ImGui::IsPopupOpen(kMenuLayerPopup)) ImGui::OpenPopup(kMenuLayerPopup);
            st.hovered = false;
            st.engaged = false;
            row.draw(st, en, lk, wantGate);
            st.cursor = ImGui::GetMouseCursor();
            st.menuGate = ctl::menuLayerActive();
            // Menu layer genuinely up (or genuinely absent). Rows that own a
            // popup may flip it on themselves on click frames; leak detection
            // stays strict on the row-less idle frames.
            CHECK(st.menuGate == wantGate || (allowOwnMenu && st.menuGate));
            if (constructMenu) {
                ImGui::SetNextWindowPos(kMenuLayerPos);
                if (ImGui::BeginPopup(kMenuLayerPopup)) ImGui::EndPopup();
            }
            ImGui::End();
            ImGui::EndFrame();
        };

        // Row-less frame (input resets, popup cleanup) with the same gate CHECK.
        auto runIdleFrame = [&](bool wantGate, int mousePhase, int keyPhase) {
            if (mousePhase == 1) io.AddMouseButtonEvent(0, true);
            if (mousePhase == 2) io.AddMouseButtonEvent(0, false);
            if (keyPhase == 1) io.AddKeyEvent(ImGuiKey_Escape, true);
            if (keyPhase == 2) io.AddKeyEvent(ImGuiKey_Escape, false);
            io.MousePos = kAway;
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(kProbeWinPos);
            ImGui::SetNextWindowSize(kProbeWinSize);
            ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
            if (wantGate && !ImGui::IsPopupOpen(kMenuLayerPopup)) ImGui::OpenPopup(kMenuLayerPopup);
            CHECK(ctl::menuLayerActive() == wantGate);
            if (wantGate) {
                ImGui::SetNextWindowPos(kMenuLayerPos);
                if (ImGui::BeginPopup(kMenuLayerPopup)) ImGui::EndPopup();
            }
            ImGui::End();
            ImGui::EndFrame();
        };

        // Esc press+release with the pointer parked away: clears a focused text
        // field, confirm-button arming, and any leftover key/button state. While
        // the menu layer is up the resetter keeps it up (wantGate passes through).
        auto resetInput = [&](bool wantGate = false) {
            runIdleFrame(wantGate, 0, 1);
            runIdleFrame(wantGate, 0, 2);
        };

        auto closeMenuLayer = [&]() {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(kProbeWinPos);
            ImGui::SetNextWindowSize(kProbeWinSize);
            ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
            if (ImGui::BeginPopup(kMenuLayerPopup)) {
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            ImGui::End();
            ImGui::EndFrame();
        };

        auto closeSelectMenu = [&]() {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(kProbeWinPos);
            ImGui::SetNextWindowSize(kProbeWinSize);
            ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
            ImGui::PushID(static_cast<int>(kSelectId & 0x7fffffff));
            if (ImGui::BeginPopup("##select")) {
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::End();
            ImGui::EndFrame();
        };

        enum class MxState { Default, Disabled, Locked, Menu };

        // The generic invariant driver: one registry row × one state, probed
        // {outside, hover, press, click} against the spec invariant table.
        auto runCell = [&](const ControlRow& row, MxState state) {
            const bool en = (state != MxState::Disabled);
            const bool lk = (state == MxState::Locked);
            const bool menu = (state == MxState::Menu);
            const bool gated = menu && !row.allowWhileMenuOpen;
            const bool inert = (state == MxState::Disabled) || (state == MxState::Locked) || gated;
            const ImGuiMouseCursor kindCur = (row.kind == ctl::HitKind::text) ? ImGuiMouseCursor_TextInput
                                                                              : ImGuiMouseCursor_Hand;
            // Cursor while the pointer sits on the control: interactive rows
            // request their kind; locked asks NotAllowed (for controls whose
            // locked state reaches hit() as enabled+locked); disabled and
            // menu-gated rows must not request anything (Arrow stays).
            ImGuiMouseCursor hoverCur = kindCur;
            if (state == MxState::Locked) hoverCur = row.wiresLockedCursor ? ImGuiMouseCursor_NotAllowed
                                                                           : ImGuiMouseCursor_Arrow;
            else if (state == MxState::Disabled || gated) hoverCur = ImGuiMouseCursor_Arrow;

            if (row.resetState) row.resetState();
            st.fired = false;

            // — mouse outside: nothing reacts in any state (including a queued
            //   click, which is why the press/click sequences below always start
            //   with the pointer over the control).
            resetInput(menu);
            runFrame(row, en, lk, menu, 0, 0, kAway, false, menu);
            CHECK(!st.hovered && !st.engaged && !st.fired);
            CHECK(st.cursor == ImGuiMouseCursor_Arrow);

            // — hovering.
            resetInput(menu);
            runFrame(row, en, lk, menu, 0, 0, st.target, false, menu); // establish hover
            runFrame(row, en, lk, menu, 0, 0, st.target, false, menu); // observe
            CHECK(st.cursor == hoverCur);
            if (inert) {
                CHECK(!st.hovered && !st.engaged && !st.fired);
            } else {
                CHECK(st.hovered && !st.engaged && !st.fired);
            }

            // — pressed (button held over the control, not released).
            resetInput(menu);
            runFrame(row, en, lk, menu, 0, 0, st.target, false, menu);
            runFrame(row, en, lk, menu, 1, 0, st.target, false, menu); // press frame
            CHECK(st.cursor == hoverCur);
            if (inert) {
                CHECK(!st.hovered && !st.engaged && !st.fired);
            } else {
                CHECK(st.hovered);
                if (!row.pressApplies) CHECK(!st.fired); // no completion before release
            }
            runFrame(row, en, lk, menu, 2, 0, st.target, row.needsMenuCleanup, menu); // release, unobserved
            if (row.needsMenuCleanup) closeSelectMenu(); // that release already opened its own menu

            // — clicked (press then release over the control).
            resetInput(menu);
            runFrame(row, en, lk, menu, 0, 0, st.target);
            runFrame(row, en, lk, menu, 1, 0, st.target, false, menu);
            runFrame(row, en, lk, menu, 2, 0, st.target, row.needsMenuCleanup, menu); // release frame, observed
            CHECK(st.cursor == hoverCur);
            if (inert) {
                CHECK(!st.hovered && !st.engaged && !st.fired);
            } else {
                CHECK(st.fired || (row.clickEngages && st.engaged));
                if (st.hoverValid) CHECK(st.hovered);
            }

            // Rows that open their own popup on click must not leak it into the
            // next cell (it would flip menuLayerActive() for unrelated probes).
            if (row.needsMenuCleanup) closeSelectMenu();
        };

        for (const ControlRow& row : kControlRegistry) {
            runCell(row, MxState::Default);
            if (row.enableable) runCell(row, MxState::Disabled);
            if (row.lockable) runCell(row, MxState::Locked);
            runCell(row, MxState::Menu);
            closeMenuLayer();
            if (row.needsMenuCleanup) closeSelectMenu();
        }

        // Primitive-level driver for detail::hit itself (absorbs old block 9):
        // every row above routes through it; this pins its locked/disabled
        // branches directly — locked stays inert but asks for the not-allowed
        // cursor, a plain disabled hit shows no cursor at all.
        {
            struct HitProbe {
                ctl::detail::Hit hit;
                ImGuiMouseCursor cursor = ImGuiMouseCursor_Arrow;
            };
            auto hitProbe = [&](bool enabled, bool locked, ctl::HitKind kind = ctl::HitKind::click) {
                HitProbe out;
                for (int i = 0; i < 2; ++i) { // frame 1 establishes the window rect
                    io.MousePos = ImVec2(20.0f, 20.0f);
                    ImGui::NewFrame();
                    ImGui::SetNextWindowPos(kProbeWinPos);
                    ImGui::SetNextWindowSize(kProbeWinSize);
                    ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
                    out.hit = ctl::detail::hit(7001, ImVec2(10.0f, 10.0f), ImVec2(80.0f, 34.0f),
                                               enabled, false, locked, kind);
                    out.cursor = ImGui::GetMouseCursor();
                    ImGui::End();
                    ImGui::EndFrame();
                }
                return out;
            };
            const HitProbe active = hitProbe(true, false);
            CHECK(active.hit.hovered && !active.hit.clicked);
            CHECK(active.cursor == ImGuiMouseCursor_Hand);
            const HitProbe locked = hitProbe(true, true);
            CHECK(!locked.hit.hovered && !locked.hit.held && !locked.hit.clicked && !locked.hit.focused);
            CHECK(locked.cursor == ImGuiMouseCursor_NotAllowed);
            const HitProbe disabled = hitProbe(false, false);
            CHECK(!disabled.hit.hovered);
            CHECK(disabled.cursor == ImGuiMouseCursor_Arrow);
            const HitProbe lockedText = hitProbe(true, true, ctl::HitKind::text);
            CHECK(lockedText.cursor == ImGuiMouseCursor_NotAllowed); // text kind locks to the same shape
            resetInput();
        }

        // Hover exclusivity: two controls far apart in the same frame — at most
        // one hovered, and the cursor decision always names the hovered one.
        {
            const ControlRow& btnRow = findRow("secondaryButton");
            bool hBtn = false;
            bool hField = false;
            ImGuiMouseCursor exclCur = ImGuiMouseCursor_Arrow;
            auto dualFrame = [&](const ImVec2& at) {
                io.MousePos = at;
                ImGui::NewFrame();
                ImGui::SetNextWindowPos(kProbeWinPos);
                ImGui::SetNextWindowSize(kProbeWinSize);
                ImGui::Begin("matrix", nullptr, kProbeWindowFlags);
                MatrixProbe pa;
                btnRow.draw(pa, true, false, false);
                hBtn = pa.hovered;
                int exclValue = 50;
                ctl::qualityField(nullptr, 20012, ImVec2(200.0f, 30.0f), exclValue, 0, 100, nullptr, true);
                hField = ImGui::IsItemHovered();
                exclCur = ImGui::GetMouseCursor();
                ImGui::End();
                ImGui::EndFrame();
            };
            resetInput();
            dualFrame(ImVec2(100.0f, 53.0f)); // over the secondary button only
            CHECK(hBtn && !hField);
            CHECK(exclCur == ImGuiMouseCursor_Hand);
            resetInput();
            dualFrame(ImVec2(228.0f, 43.0f)); // over the quality field's input only
            CHECK(!hBtn && hField);
            CHECK(exclCur == ImGuiMouseCursor_TextInput);
            resetInput();
            dualFrame(kAway); // over neither
            CHECK(!hBtn && !hField);
            CHECK(exclCur == ImGuiMouseCursor_Arrow);
        }

        // selectField menu semantics — the allowWhileMenuOpen whitelist's only
        // user. The trigger's option menu is itself a popup, so while it is open
        // ctl::menuLayerActive() reads true (the trigger underneath goes inert)
        // and the option rows opt back in; Esc and outside clicks close it.
        {
            const ControlRow& selRow = findRow("selectField");
            selCurrent = 0;
            resetInput();
            runFrame(selRow, true, false, false, 0, 0, ImVec2(100.0f, 47.0f)); // hover trigger
            runFrame(selRow, true, false, false, 1, 0, ImVec2(100.0f, 47.0f)); // press
            runFrame(selRow, true, false, true, 2, 0, ImVec2(100.0f, 47.0f));  // release opens the menu
            CHECK(st.fired);
            // One settle frame first: a freshly-opened popup becomes hoverable on
            // the frame after it rendered (the app redraws it every frame, so the
            // settle frame mirrors production; nothing is skipped or faked).
            // Option rows live at face (30,70)-(170,146): rows at y 74..108 and 108..142.
            runFrame(selRow, true, false, true, 0, 0, ImVec2(100.0f, 47.0f)); // settle frame
            runFrame(selRow, true, false, true, 0, 0, ImVec2(100.0f, 91.0f)); // hover option "Alpha"
            CHECK(st.cursor == ImGuiMouseCursor_Hand); // whitelisted row keeps its click cursor
            CHECK(st.cursor == ImGuiMouseCursor_Hand); // whitelisted row keeps its click cursor
            runFrame(selRow, true, false, true, 1, 0, ImVec2(100.0f, 125.0f)); // press option "Beta"
            runFrame(selRow, true, false, false, 2, 0, ImVec2(100.0f, 125.0f)); // release picks + closes
            CHECK(selCurrent == 1);

            // Reopen, then Esc closes.
            resetInput();
            runFrame(selRow, true, false, false, 0, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, false, 1, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, true, 2, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, true, 0, 0, ImVec2(100.0f, 47.0f)); // settle frame
            runFrame(selRow, true, false, false, 0, 1, ImVec2(100.0f, 47.0f)); // Esc closes mid-frame
            runIdleFrame(false, 0, 2); // release the key

            // Reopen, then an outside click closes (the control's own dismiss rule).
            resetInput();
            runFrame(selRow, true, false, false, 0, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, false, 1, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, true, 2, 0, ImVec2(100.0f, 47.0f));
            runFrame(selRow, true, false, true, 0, 0, ImVec2(100.0f, 47.0f)); // settle frame
            runFrame(selRow, true, false, false, 1, 0, ImVec2(350.0f, 300.0f)); // press outside the face
            runFrame(selRow, true, false, false, 2, 0, ImVec2(350.0f, 300.0f)); // release
            resetInput();
        }

        // scrollThumb drag contract, parametrized (absorbs old block 12): an
        // off-thumb press jumps the thumb under the pointer, a held drag follows
        // the grab offset, release ends the drag, scroll clamps to
        // [0, contentH - paneH], and the menu layer keeps the strip inert.
        {
            const ImVec2 paneMin(0.0f, 0.0f);
            const ImVec2 paneMax(320.0f, 240.0f);
            const float contentH = 2000.0f;
            const float maxScroll = contentH - (paneMax.y - paneMin.y);
            // Mirror the header: 6px track inset, thumb = max(28, track * paneH/contentH),
            // drag fraction denominator = trackH - thumbH.
            const float trackY0 = paneMin.y + 6.0f;
            const float trackH = (paneMax.y - 6.0f) - trackY0;
            const float thumbH = std::min(trackH, std::max(28.0f, trackH * (paneMax.y - paneMin.y) / contentH));
            const float span = trackH - thumbH;

            float scroll = 0.0f;
            float scrollTarget = 0.0f;
            auto sbFrame = [&](int mousePhase, const ImVec2& at, bool wantGate) {
                if (mousePhase == 1) io.AddMouseButtonEvent(0, true);
                if (mousePhase == 2) io.AddMouseButtonEvent(0, false);
                io.MousePos = at;
                ImGui::NewFrame();
                ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
                ImGui::SetNextWindowSize(ImVec2(400.0f, 300.0f));
                ImGui::Begin("scrollthumb", nullptr, kProbeWindowFlags);
                if (wantGate && !ImGui::IsPopupOpen(kMenuLayerPopup)) ImGui::OpenPopup(kMenuLayerPopup);
                ctl::scrollThumb(ImGui::GetWindowDrawList(), 21001, paneMin, paneMax, scroll,
                                 scrollTarget, contentH);
                CHECK(ctl::menuLayerActive() == wantGate);
                if (wantGate) {
                    ImGui::SetNextWindowPos(kMenuLayerPos);
                    if (ImGui::BeginPopup(kMenuLayerPopup)) ImGui::EndPopup();
                }
                ImGui::End();
                ImGui::EndFrame();
            };

            // Case 1 — off-thumb jump, held drag follows the grab offset, release stops.
            sbFrame(0, ImVec2(314.0f, 120.0f), false); // hover
            sbFrame(1, ImVec2(314.0f, 120.0f), false); // press jumps the thumb under the pointer
            float expected = (120.0f - thumbH * 0.5f - trackY0) / span * maxScroll;
            CHECK(near(scroll, expected) && near(scrollTarget, expected) && scroll == scrollTarget);
            sbFrame(0, ImVec2(314.0f, 200.0f), false); // held drag follows
            expected = (200.0f - thumbH * 0.5f - trackY0) / span * maxScroll;
            CHECK(near(scroll, expected) && near(scrollTarget, expected));
            sbFrame(2, ImVec2(314.0f, 200.0f), false); // release
            const float releasedAt = scroll;
            sbFrame(0, ImVec2(314.0f, 40.0f), false); // a move alone changes nothing
            CHECK(scroll == releasedAt && scrollTarget == releasedAt);

            // Case 2 — dragging past both track ends clamps to [0, maxScroll].
            sbFrame(0, ImVec2(314.0f, 120.0f), false); // hover
            sbFrame(1, ImVec2(314.0f, 120.0f), false); // press
            sbFrame(0, ImVec2(314.0f, -100.0f), false);
            CHECK(scroll == 0.0f && scrollTarget == 0.0f);
            sbFrame(0, ImVec2(314.0f, 400.0f), false);
            CHECK(near(scroll, maxScroll) && near(scrollTarget, maxScroll));
            sbFrame(2, ImVec2(314.0f, 400.0f), false);

            // Case 3 — pressing ON the thumb honors the grab offset (no jump).
            scroll = scrollTarget = maxScroll * 0.5f;
            const float thumbY = trackY0 + 0.5f * span;
            sbFrame(0, ImVec2(314.0f, thumbY + thumbH * 0.5f), false); // hover the thumb
            sbFrame(1, ImVec2(314.0f, thumbY + thumbH * 0.5f), false); // press on the thumb
            CHECK(near(scroll, maxScroll * 0.5f) && near(scrollTarget, maxScroll * 0.5f));
            sbFrame(0, ImVec2(314.0f, thumbY + thumbH * 0.5f + 30.0f), false); // drag +30px
            CHECK(near(scroll, maxScroll * 0.5f + 30.0f / span * maxScroll));
            CHECK(scroll == scrollTarget);
            sbFrame(2, ImVec2(314.0f, thumbY + thumbH * 0.5f + 30.0f), false);

            // Case 4 — the menu layer keeps the strip inert (no jump, no drag).
            scroll = scrollTarget = 0.0f;
            sbFrame(0, ImVec2(314.0f, 120.0f), true); // menu layer up
            sbFrame(1, ImVec2(314.0f, 120.0f), true); // press while gated
            CHECK(scroll == 0.0f && scrollTarget == 0.0f);
            sbFrame(0, ImVec2(314.0f, 220.0f), true); // drag while gated
            CHECK(scroll == 0.0f && scrollTarget == 0.0f);
            sbFrame(2, ImVec2(314.0f, 220.0f), true); // release while gated
            closeMenuLayer();
        }

    // The single cursor decision point (Wave 1 §①): disabled → no request,
        // locked → NotAllowed, click → Hand, text → TextInput. The matrix rows
        // above verified the wiring through real controls; this pins the decision.
        CHECK(ctl::cursorFor(ctl::HitKind::click, true, false) == ImGuiMouseCursor_Hand);
        CHECK(ctl::cursorFor(ctl::HitKind::click, true, true) == ImGuiMouseCursor_NotAllowed);
        CHECK(ctl::cursorFor(ctl::HitKind::click, false, false) == ImGuiMouseCursor_Arrow);
        CHECK(ctl::cursorFor(ctl::HitKind::click, false, true) == ImGuiMouseCursor_Arrow);
        CHECK(ctl::cursorFor(ctl::HitKind::text, true, false) == ImGuiMouseCursor_TextInput);
        CHECK(ctl::cursorFor(ctl::HitKind::text, true, true) == ImGuiMouseCursor_NotAllowed);
        CHECK(ctl::cursorFor(ctl::HitKind::text, false, false) == ImGuiMouseCursor_Arrow);
        CHECK(ctl::cursorFor(ctl::HitKind::text, false, true) == ImGuiMouseCursor_Arrow);

        // hoverCursor / requestCursor one-liners route through the same decision.
        {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(kProbeWinPos);
            ImGui::SetNextWindowSize(kProbeWinSize);
            ImGui::Begin("cursors", nullptr, kProbeWindowFlags);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
            ctl::hoverCursor(false, ctl::HitKind::click);
            CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_Arrow);
            ctl::hoverCursor(true, ctl::HitKind::click);
            CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_Hand);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
            ctl::hoverCursor(true, ctl::HitKind::text);
            CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
            ctl::requestCursor(ImGuiMouseCursor_ResizeAll);
            CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_ResizeAll);
            ImGui::End();
            ImGui::EndFrame();
        }

        ImGui::DestroyContext(matrixCtx);
    }

    // modalDismiss flavor × pointer-zone × exclude-rect × input-phase grid
    // (absorbs old block 11), in a fresh context like the original block.
    {
        ImGuiContext* dismissCtx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(320.0f, 240.0f);
        io.DeltaTime = 1.0f / 60.0f;
        io.ConfigInputTrickleEventQueue = false; // queued events map 1:1 onto frames
        io.MouseDoubleClickTime = 0.0f; // the grid asserts many rapid clicks; each must count as one
        io.Fonts->AddFontDefault();
        io.Fonts->Build();
        ImGui::NewFrame();
        ImGui::EndFrame(); // one settle frame so input state is live


        const ImVec2 dlg0(100.0f, 100.0f);
        const ImVec2 dlg1(200.0f, 200.0f);
        const ImVec2 trg0(10.0f, 10.0f);
        const ImVec2 trg1(30.0f, 30.0f);
        enum class Fl { None, Escape, ClickOut, ReleaseOut };
        enum class Zn { InDlg, OutAll, InTrigger };
        enum class Ph { Idle, Press, Release, EscDown, PressInOutReleaseOut };

        auto zonePt = [&](Zn z) {
            if (z == Zn::InDlg) return ImVec2(150.0f, 150.0f);
            if (z == Zn::OutAll) return ImVec2(50.0f, 50.0f);
            return ImVec2(20.0f, 20.0f); // InTrigger
        };
        auto expect = [&](Fl fl, Zn z, bool excluded, Ph ph) {
            auto outsideAt = [&](Zn zz, bool excl) {
                return zz != Zn::InDlg && !(excl && zz == Zn::InTrigger);
            };
            if (fl == Fl::Escape) return ph == Ph::EscDown;
            if (fl == Fl::None) return false; // dismissal requires opt-in
            if (fl == Fl::ClickOut) return ph == Ph::Press && outsideAt(z, excluded);
            // ReleaseOut: on the outside release, never on the press frame.
            return (ph == Ph::Release && outsideAt(z, excluded)) ||
                   (ph == Ph::PressInOutReleaseOut && outsideAt(Zn::OutAll, false));
        };

        ImGuiID dismissId = 30000;
        auto runCase = [&](Fl fl, Zn z, bool excluded, Ph ph) {
            const ctl::ModalDismissOpts opts{
                .onEscape = fl == Fl::Escape,
                .onClickOutside = fl == Fl::ClickOut,
                .onReleaseOutside = fl == Fl::ReleaseOut,
                .exclude0 = excluded ? trg0 : ImVec2(),
                .exclude1 = excluded ? trg1 : ImVec2(),
            };
            auto query = [&] {
                ImGui::NewFrame();
                const bool dismissed = ctl::modalDismiss(dismissId, dlg0, dlg1, opts);
                ImGui::EndFrame();
                return dismissed;
            };
            io.MousePos = zonePt(z); // park the pointer at the case position first
            query(); // settle frame
            bool got = false;
            if (ph == Ph::Press) {
                io.AddMouseButtonEvent(0, true);
                got = query(); // observed press frame
            } else if (ph == Ph::Release || ph == Ph::PressInOutReleaseOut) {
                io.AddMouseButtonEvent(0, true);
                query(); // unobserved press frame
                io.MousePos = (ph == Ph::PressInOutReleaseOut) ? zonePt(Zn::OutAll) : zonePt(z);
                io.AddMouseButtonEvent(0, false);
                got = query(); // observed release frame
            } else if (ph == Ph::EscDown) {
                io.AddKeyEvent(ImGuiKey_Escape, true);
                got = query(); // observed Esc frame
            } else {
                got = query(); // observed idle frame
            }
            if (ph == Ph::EscDown) {
                io.AddKeyEvent(ImGuiKey_Escape, false);
            } else {
                io.AddMouseButtonEvent(0, false); // deterministic release
            }
            query(); // settle frame
            ++dismissId;
            CHECK(got == expect(fl, z, excluded, ph));
        };

        for (Fl fl : {Fl::None, Fl::Escape, Fl::ClickOut, Fl::ReleaseOut}) {
            for (Zn z : {Zn::InDlg, Zn::OutAll, Zn::InTrigger}) {
                for (bool excluded : {false, true}) {
                    for (Ph ph : {Ph::Idle, Ph::Press, Ph::Release, Ph::EscDown}) {
                        runCase(fl, z, excluded, ph);
                    }
                }
            }
        }
        // A full click that starts inside the dialog still releases outside:
        // the release flavor dismisses (protection only applies at the pointer).
        runCase(Fl::ReleaseOut, Zn::InDlg, false, Ph::PressInOutReleaseOut);
        runCase(Fl::ReleaseOut, Zn::InDlg, true, Ph::PressInOutReleaseOut);

        ImGui::DestroyContext(dismissCtx);
    }

    // 13. Event-driven inference redraw gating: inference springs settle to
    //     hasActiveMotion() == false, and reduceMotion suppresses all motion
    //     activity for springs, spinner icons, and busyArc.
    {
        motion::beginHeadlessMotion(1);
        motion::reduceMotion() = false;

        constexpr ImGuiID kProgId = 41001;
        constexpr ImGuiID kTeleEnterId = 41002;
        constexpr ImGuiID kCtaCancelId = 41003;
        constexpr float kBarW = 240.0f;

        // First mount: progressSpring seeds at target (0%), telemetry pill enters
        // from 0 -> 1, CTA cancel spring transitions 0 -> 1.
        motion::beginMotionFrame();
        CHECK(std::fabs(ctl::progressSpring(kProgId, 0.0f, kBarW)) < 1e-4f);
        (void)motion::springTo(kTeleEnterId, 1.0f, motion::fitted(155.0f, 0.88f), 0.0f);
        (void)motion::springTo(kCtaCancelId, 1.0f, motion::fitted(145.0f, 0.88f), 0.0f);
        CHECK(motion::hasActiveMotion());

        // Step frames until entry/CTA springs settle; render loop must then sleep.
        bool settled = false;
        for (int f = 0; f < 120; ++f) {
            motion::stepMotionFrame(1.0f / 60.0f);
            motion::beginMotionFrame();
            (void)ctl::progressSpring(kProgId, 0.0f, kBarW);
            (void)motion::springTo(kTeleEnterId, 1.0f, motion::fitted(155.0f, 0.88f), 0.0f);
            (void)motion::springTo(kCtaCancelId, 1.0f, motion::fitted(145.0f, 0.88f), 0.0f);
            if (!motion::hasActiveMotion()) {
                settled = true;
                break;
            }
        }
        CHECK(settled);

        // Unchanged progress stays idle (hasActiveMotion() == false).
        for (int f = 0; f < 5; ++f) {
            motion::stepMotionFrame(1.0f / 60.0f);
            motion::beginMotionFrame();
            CHECK(std::fabs(ctl::progressSpring(kProgId, 0.0f, kBarW)) < 1e-4f);
            CHECK(!motion::hasActiveMotion());
        }

        // Tile progress update (0% -> 50%): wakes VSync while converging, then sleeps.
        motion::stepMotionFrame(1.0f / 60.0f);
        motion::beginMotionFrame();
        const float firstStep = ctl::progressSpring(kProgId, 0.50f, kBarW);
        CHECK(firstStep > 0.0f && firstStep < kBarW * 0.50f);
        CHECK(motion::hasActiveMotion());

        settled = false;
        float finalW = firstStep;
        for (int f = 0; f < 120; ++f) {
            motion::stepMotionFrame(1.0f / 60.0f);
            motion::beginMotionFrame();
            finalW = ctl::progressSpring(kProgId, 0.50f, kBarW);
            if (!motion::hasActiveMotion()) {
                settled = true;
                break;
            }
        }
        CHECK(settled);
        CHECK(std::fabs(finalW - kBarW * 0.50f) < 1e-3f);

        // With reduceMotion enabled, progress/entry/CTA springs snap on frame 1
        // with zero active motion frames.
        motion::reduceMotion() = true;
        motion::resetMotionState();
        motion::stepMotionFrame(1.0f / 60.0f);
        motion::beginMotionFrame();
        CHECK(std::fabs(ctl::progressSpring(kProgId, 0.75f, kBarW) - kBarW * 0.75f) < 1e-4f);
        CHECK(std::fabs(motion::springTo(kTeleEnterId, 1.0f, motion::fitted(155.0f, 0.88f), 0.0f) - 1.0f) < 1e-4f);
        CHECK(std::fabs(motion::springTo(kCtaCancelId, 1.0f, motion::fitted(145.0f, 0.88f), 0.0f) - 1.0f) < 1e-4f);
        CHECK(!motion::hasActiveMotion());

        motion::reduceMotion() = false;
        motion::endHeadlessMotion();

        // Spinner icon and busyArc gate markMotionActive() on !reduceMotion().
        ImGuiContext* spinCtx = ImGui::CreateContext();
        ImGuiIO& spinIo = ImGui::GetIO();
        spinIo.DisplaySize = ImVec2(200.0f, 200.0f);
        spinIo.DeltaTime = 1.0f / 60.0f;
        spinIo.Fonts->AddFontDefault();
        spinIo.Fonts->Build();

        ImGui::NewFrame();
        ImGui::Begin("##spin_probe");
        ImDrawList* spinDl = ImGui::GetWindowDrawList();

        motion::reduceMotion() = true;
        motion::beginMotionFrame();
        drawIcon(spinDl, "spinner", ImVec2(40.0f, 40.0f), 16.0f, hex(0xFFFFFF));
        CHECK(!motion::hasActiveMotion());

        motion::beginMotionFrame();
        ctl::busyArc(spinDl, ImVec2(80.0f, 40.0f), 8.0f, hex(0xFFFFFF));
        CHECK(!motion::hasActiveMotion());

        motion::reduceMotion() = false;
        motion::beginMotionFrame();
        drawIcon(spinDl, "spinner", ImVec2(40.0f, 40.0f), 16.0f, hex(0xFFFFFF));
        CHECK(motion::hasActiveMotion());

        motion::beginMotionFrame();
        ctl::busyArc(spinDl, ImVec2(80.0f, 40.0f), 8.0f, hex(0xFFFFFF));
        CHECK(motion::hasActiveMotion());

        ImGui::End();
        ImGui::EndFrame();
        ImGui::DestroyContext(spinCtx);
    }

    // 14. SVG negative cache & procedural-first icon dispatch:
    //     - Missing and unparseable SVG names probe disk once (across sizes/DPI).
    //     - Built-in procedural icons bypass SVG loading even if a matching .svg exists.
    //     - Valid and aliased SVG icons still load and render.
    //     - Negative cache is bounded (256 entries) against unbounded dynamic names.
    {
        namespace fs = std::filesystem;
        const fs::path origCwd = fs::current_path();
        const fs::path tempRoot = fs::temp_directory_path() / "upix_test_svg_cache_probe";
        const fs::path tempIcons = tempRoot / "icons";
        std::error_code ec;
        fs::remove_all(tempRoot, ec);
        fs::create_directories(tempIcons, ec);
        CHECK(!ec);

        struct CleanupGuard {
            fs::path savedCwd;
            fs::path dirToRemove;
            ~CleanupGuard() {
                std::error_code ignore;
                fs::current_path(savedCwd, ignore);
                fs::remove_all(dirToRemove, ignore);
            }
        } cleanup{origCwd, tempRoot};

        constexpr const char* kMinimalSvg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" "
            "viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\">"
            "<line x1=\"4\" y1=\"12\" x2=\"20\" y2=\"12\"/></svg>";

        auto writeSvg = [&](const std::string& iconName, const char* content) {
            std::ofstream ofs(tempIcons / (iconName + ".svg"), std::ios::binary | std::ios::trunc);
            CHECK(ofs.good());
            ofs << content;
            ofs.flush();
            CHECK(ofs.good());
        };

        ImGuiContext* svgCtx = ImGui::CreateContext();
        ImGuiIO& svgIo = ImGui::GetIO();
        svgIo.DisplaySize = ImVec2(240.0f, 240.0f);
        svgIo.DeltaTime = 1.0f / 60.0f;
        svgIo.Fonts->AddFontDefault();
        svgIo.Fonts->Build();

        ImGui::NewFrame();
        ImGui::Begin("##svg_cache_probe");
        ImDrawList* svgDl = ImGui::GetWindowDrawList();
        const ImVec2 center(60.0f, 60.0f);
        const ImU32 white = hex(0xFFFFFF);

        fs::current_path(tempRoot);

        // 14a. Missing SVG is negatively cached by resolved name across sizes.
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "missing-probe-icon", center, 16.0f, white, 1.5f));
        writeSvg("missing-probe-icon", kMinimalSvg);
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "missing-probe-icon", center, 16.0f, white, 1.5f));
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "missing-probe-icon", center, 32.0f, white, 1.5f));

        // 14b. Unparseable SVG is also negatively cached.
        writeSvg("broken-probe-icon", "not-valid-svg");
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "broken-probe-icon", center, 16.0f, white, 1.5f));
        writeSvg("broken-probe-icon", kMinimalSvg);
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "broken-probe-icon", center, 16.0f, white, 1.5f));

        // 14c. Procedural icons dispatch before SVG lookup even if matching .svg files exist.
        const char* const kProceduralIcons[] = {
            "zoom-1x", "spinner", "play-outline", "win-minimize",
            "win-maximize", "win-restore", "export",
        };
        for (const char* icon : kProceduralIcons) {
            writeSvg(icon, kMinimalSvg);
        }
        const int texBeforeProc = svgCtx->UserTextures.Size;
        for (const char* icon : kProceduralIcons) {
            const int vtxBefore = svgDl->VtxBuffer.Size;
            drawIcon(svgDl, icon, center, 16.0f, white);
            CHECK(svgDl->VtxBuffer.Size > vtxBefore);
        }
        CHECK(svgCtx->UserTextures.Size == texBeforeProc);

        // 14d. Valid SVG icons still load, register a texture, and render (cache hit on repeat).
        writeSvg("valid-probe-icon", kMinimalSvg);
        const int texBeforeValid = svgCtx->UserTextures.Size;
        const int vtxBeforeValid = svgDl->VtxBuffer.Size;
        CHECK(svg::drawSvgIconIfAvailable(svgDl, "valid-probe-icon", center, 16.0f, white, 1.5f));
        CHECK(svgCtx->UserTextures.Size == texBeforeValid + 1);
        CHECK(svgDl->VtxBuffer.Size > vtxBeforeValid);
        // Repeat at same size hits live texture cache without registering another texture.
        CHECK(svg::drawSvgIconIfAvailable(svgDl, "valid-probe-icon", center, 16.0f, white, 1.5f));
        CHECK(svgCtx->UserTextures.Size == texBeforeValid + 1);

        // 14e. Real bundled SVG assets and alias mappings render via drawIcon().
        const fs::path bundledAssets = origCwd / "desktop" / "assets";
        if (fs::exists(bundledAssets / "icons" / "folder.svg")) {
            fs::current_path(bundledAssets);
            const int texBeforeBundled = svgCtx->UserTextures.Size;
            drawIcon(svgDl, "folder", center, 16.0f, white);
            CHECK(svgCtx->UserTextures.Size == texBeforeBundled + 1);
            drawIcon(svgDl, "alert", center, 16.0f, white); // alias -> alert-circle.svg
            CHECK(svgCtx->UserTextures.Size == texBeforeBundled + 2);
            fs::current_path(tempRoot);
        }

        // 14f. Negative cache is capped at 256 entries so dynamic names stay bounded.
        for (int i = 0; i < 300; ++i) {
            const std::string dynName = "missing-cap-" + std::to_string(i);
            CHECK(!svg::drawSvgIconIfAvailable(svgDl, dynName.c_str(), center, 16.0f, white, 1.5f));
        }
        writeSvg("missing-cap-0", kMinimalSvg);
        writeSvg("missing-cap-299", kMinimalSvg);
        CHECK(!svg::drawSvgIconIfAvailable(svgDl, "missing-cap-0", center, 16.0f, white, 1.5f));
        CHECK(svg::drawSvgIconIfAvailable(svgDl, "missing-cap-299", center, 16.0f, white, 1.5f));

        ImGui::End();
        ImGui::EndFrame();
        ImGui::DestroyContext(svgCtx);
    }

    // 15. ctl::dimensionInput: flex-width hit region (>56dp), Auto placeholder on 0,
    //     five-digit entry up to 16384, commit clamping, and clear-to-zero.
    {
        ImGuiContext* dimCtx = ImGui::CreateContext();
        ImGuiIO& dimIo = ImGui::GetIO();
        dimIo.DisplaySize = ImVec2(320.0f, 160.0f);
        dimIo.DeltaTime = 1.0f / 60.0f;
        dimIo.Fonts->AddFontDefault();
        dimIo.Fonts->Build();
        currentDpiScale() = 1.0f;

        int dimVal = 0;
        int qVal = 90;
        bool dimHovered = false;
        bool dimActive = false;
        bool qHovered = false;
        int autoVtxDelta = 0;

        auto stepDimFrame = [&](ImVec2 mousePos, bool clickDown, const char* chars = nullptr,
                                bool backspaceAll = false, bool pressEnter = false) -> bool {
            dimIo.MousePos = mousePos;
            dimIo.MouseDown[0] = clickDown;
            if (chars) {
                for (const char* p = chars; *p != '\0'; ++p) {
                    dimIo.AddInputCharacter(static_cast<unsigned int>(static_cast<unsigned char>(*p)));
                }
            }
            if (backspaceAll) {
                dimIo.AddKeyEvent(ImGuiKey_LeftCtrl, true);
                dimIo.AddKeyEvent(ImGuiKey_A, true);
                dimIo.AddKeyEvent(ImGuiKey_A, false);
                dimIo.AddKeyEvent(ImGuiKey_LeftCtrl, false);
                dimIo.AddKeyEvent(ImGuiKey_Backspace, true);
                dimIo.AddKeyEvent(ImGuiKey_Backspace, false);
            }
            if (pressEnter) {
                dimIo.AddKeyEvent(ImGuiKey_Enter, true);
                dimIo.AddKeyEvent(ImGuiKey_Enter, false);
            }
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImVec2(320.0f, 160.0f));
            ImGui::Begin("##dim_input_probe", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const int vtxBefore = dl->VtxBuffer.Size;
            const bool changed = ctl::dimensionInput(dl, 31001, ImVec2(20.0f, 20.0f), 128.0f,
                                                     dimVal, 0, 16384, ImGui::GetFont(), true);
            autoVtxDelta = dl->VtxBuffer.Size - vtxBefore;
            dimHovered = ImGui::IsItemHovered();
            dimActive = ImGui::IsItemActive();

            ctl::qualityInput(dl, 31002, ImVec2(20.0f, 60.0f), qVal, 1, 100, ImGui::GetFont(), true);
            qHovered = ImGui::IsItemHovered();
            ImGui::End();
            ImGui::EndFrame();
            return changed;
        };

        // Warm up the newly created ImGui window so hover rects are active.
        stepDimFrame(ImVec2(0.0f, 0.0f), false);

        // 15a. Unfocused value=0 renders Auto text and expands hit box past 56dp (x=120 inside [20, 148]).
        stepDimFrame(ImVec2(120.0f, 33.0f), false);
        CHECK(autoVtxDelta > 0);
        CHECK(dimHovered);
        CHECK(!qHovered);
        CHECK(ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput);

        // qualityInput stays 56dp wide ([20, 76]), so x=120 on its row is NOT hovered.
        stepDimFrame(ImVec2(120.0f, 73.0f), false);
        CHECK(!qHovered);

        // 15b. Click to focus, type "16384" -> updates immediately to 16384.
        stepDimFrame(ImVec2(90.0f, 33.0f), true);
        stepDimFrame(ImVec2(90.0f, 33.0f), false);
        CHECK(dimActive);
        CHECK(stepDimFrame(ImVec2(90.0f, 33.0f), false, "16384"));
        CHECK(dimVal == 16384);
        stepDimFrame(ImVec2(90.0f, 33.0f), false, nullptr, false, true);
        stepDimFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(dimVal == 16384);

        // 15c. Re-focus, clear to empty, commit -> returns to 0 (Auto).
        stepDimFrame(ImVec2(90.0f, 33.0f), true);
        stepDimFrame(ImVec2(90.0f, 33.0f), false);
        CHECK(dimActive);
        stepDimFrame(ImVec2(90.0f, 33.0f), false, nullptr, true, false);
        stepDimFrame(ImVec2(90.0f, 33.0f), false, nullptr, false, true);
        stepDimFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(dimVal == 0);

        // 15d. Re-focus, type "20000" (exceeds max 16384), commit -> clamps to 16384.
        stepDimFrame(ImVec2(90.0f, 33.0f), true);
        stepDimFrame(ImVec2(90.0f, 33.0f), false);
        CHECK(dimActive);
        stepDimFrame(ImVec2(90.0f, 33.0f), false, "20000");
        stepDimFrame(ImVec2(90.0f, 33.0f), false, nullptr, false, true);
        stepDimFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(dimVal == 16384);

        // 15e. ctl::qualityField with minVal == 0 displays "0" (not Auto),
        //      ignores empty-string reset on clear + commit, and does not collide
        //      with ctl::dimensionInput sharing the same numeric ImGuiID.
        int qZeroVal = 0;
        int qZeroVtxDelta = 0;
        bool qZeroDrewInk = false;
        bool qZeroDrewFaint = false;
        bool qZeroActive = false;
        auto stepQZeroFrame = [&](ImVec2 mousePos, bool clickDown, const char* chars = nullptr,
                                  bool backspaceAll = false, bool pressEnter = false) -> bool {
            dimIo.MousePos = mousePos;
            dimIo.MouseDown[0] = clickDown;
            if (chars) {
                for (const char* p = chars; *p != '\0'; ++p) {
                    dimIo.AddInputCharacter(static_cast<unsigned int>(static_cast<unsigned char>(*p)));
                }
            }
            if (backspaceAll) {
                dimIo.AddKeyEvent(ImGuiMod_Ctrl, true);
                dimIo.AddKeyEvent(ImGuiKey_A, true);
                dimIo.AddKeyEvent(ImGuiKey_A, false);
                dimIo.AddKeyEvent(ImGuiMod_Ctrl, false);
                dimIo.AddKeyEvent(ImGuiKey_Backspace, true);
                dimIo.AddKeyEvent(ImGuiKey_Backspace, false);
            }
            if (pressEnter) {
                dimIo.AddKeyEvent(ImGuiKey_Enter, true);
                dimIo.AddKeyEvent(ImGuiKey_Enter, false);
            }
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImVec2(320.0f, 160.0f));
            ImGui::Begin("##dim_input_probe", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ctl::dimensionInput(dl, 31001, ImVec2(20.0f, 20.0f), 128.0f,
                                dimVal, 0, 16384, ImGui::GetFont(), true);
            const int vtxBefore = dl->VtxBuffer.Size;
            const bool changed = ctl::qualityField(dl, 31001, ImVec2(20.0f, 100.0f),
                                                   qZeroVal, 0, 100, ImGui::GetFont(), true);
            qZeroVtxDelta = dl->VtxBuffer.Size - vtxBefore;
            const auto& tok = geist::tokens();
            qZeroDrewInk = false;
            qZeroDrewFaint = false;
            for (int i = vtxBefore; i < dl->VtxBuffer.Size; ++i) {
                const ImU32 col = dl->VtxBuffer[i].col;
                if (col == tok.ink) qZeroDrewInk = true;
                if (col == tok.faint) qZeroDrewFaint = true;
            }
            qZeroActive = ImGui::IsItemActive();
            ImGui::End();
            ImGui::EndFrame();
            return changed;
        };

        // Unfocused qualityField at value=0 draws "0" (ink text, not muted Auto)
        // and keeps dimensionInput sharing ID 31001 at 16384.
        stepQZeroFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(qZeroVtxDelta > 0);
        CHECK(qZeroDrewInk);
        CHECK(!qZeroDrewFaint);
        CHECK(qZeroVal == 0);
        CHECK(dimVal == 16384);

        // Set qualityField to 42, then clear to empty and commit -> reverts to 42 (not 0).
        stepQZeroFrame(ImVec2(48.0f, 113.0f), true);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false);
        CHECK(qZeroActive);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false, nullptr, true, false);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false);
        CHECK(stepQZeroFrame(ImVec2(48.0f, 113.0f), false, "42"));
        CHECK(qZeroVal == 42);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false, nullptr, false, true);
        stepQZeroFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(qZeroVal == 42);

        stepQZeroFrame(ImVec2(48.0f, 113.0f), true);
        stepQZeroFrame(ImVec2(48.0f, 113.0f), false);
        CHECK(qZeroActive);
        CHECK(!stepQZeroFrame(ImVec2(48.0f, 113.0f), false, nullptr, true, false));
        CHECK(!stepQZeroFrame(ImVec2(48.0f, 113.0f), false));
        CHECK(!stepQZeroFrame(ImVec2(48.0f, 113.0f), false));
        CHECK(qZeroVal == 42);
        CHECK(!stepQZeroFrame(ImVec2(48.0f, 113.0f), false, nullptr, false, true));
        stepQZeroFrame(ImVec2(0.0f, 0.0f), false);
        CHECK(!qZeroActive);
        CHECK(qZeroVal == 42);
        CHECK(dimVal == 16384);

        ImGui::DestroyContext(dimCtx);
    }

    // 16. Download progress bar settles motion so the event loop can sleep:
    //     after a download_pct step, ctl::progressBar animates briefly and then
    //     clears motion::hasActiveMotion(), letting redrawFrames drain to 0 and
    //     decideEventWait() return EventWaitMode::WaitTimeout.
    {
        ImGuiContext* dlCtx = ImGui::CreateContext();
        ImGuiIO& dlIo = ImGui::GetIO();
        dlIo.DisplaySize = ImVec2(320.0f, 160.0f);
        dlIo.DeltaTime = 1.0f / 60.0f;
        dlIo.Fonts->AddFontDefault();
        dlIo.Fonts->Build();

        motion::reduceMotion() = false;
        motion::beginHeadlessMotion(1);

        const auto& t = geist::tokens();
        int redrawFrames = 0;

        auto renderDownloadRow = [&](int downloadPct) {
            ImGui::NewFrame();
            ImGui::Begin("##dl_settle_probe");
            ImDrawList* dl = ImGui::GetWindowDrawList();
            motion::beginMotionFrame();
            dl->AddCircleFilled(snapPt(ImVec2(16.0f, 16.0f)), dp(3.0f), t.accent);
            const float frac = std::clamp(static_cast<float>(downloadPct) / 100.0f, 0.0f, 1.0f);
            ctl::progressBar(dl, ImGui::GetID("##pk_dl_bar"), ImVec2(24.0f, 24.0f), 160.0f, frac, dp(2.0f));
            ImGui::End();
            ImGui::EndFrame();

            upix::app::completeFrameRedraw(redrawFrames, motion::hasActiveMotion());
        };

        // Initial mount at 0% seeds at target with no active motion.
        renderDownloadRow(0);
        CHECK(!motion::hasActiveMotion());
        CHECK(redrawFrames == 0);
        CHECK(upix::app::decideEventWait({.redrawFrames = redrawFrames}).mode == upix::app::EventWaitMode::WaitTimeout);

        // Stepping download_pct triggers a spring transition and single-frame continuation in Poll mode.
        motion::stepMotionFrame(1.0f / 60.0f);
        renderDownloadRow(40);
        CHECK(motion::hasActiveMotion());
        CHECK(redrawFrames == 1);
        CHECK(upix::app::decideEventWait({.redrawFrames = redrawFrames}).mode == upix::app::EventWaitMode::Poll);

        // Without further updates, the progress spring settles and redrawFrames reaches 0 on the exact settle frame.
        bool settled = false;
        for (int frame = 0; frame < 180; ++frame) {
            motion::stepMotionFrame(1.0f / 60.0f);
            renderDownloadRow(40);
            if (!motion::hasActiveMotion()) {
                CHECK(redrawFrames == 0);
                CHECK(upix::app::decideEventWait({.redrawFrames = redrawFrames}).mode ==
                      upix::app::EventWaitMode::WaitTimeout);
                settled = true;
                break;
            }
            CHECK(redrawFrames == 1);
        }
        CHECK(settled);
        CHECK(!motion::hasActiveMotion());
        CHECK(redrawFrames == 0);
        const auto waitDecision = upix::app::decideEventWait({.redrawFrames = redrawFrames});
        CHECK(waitDecision.mode == upix::app::EventWaitMode::WaitTimeout);
        CHECK(waitDecision.timeoutMs == upix::app::kIdleWaitTimeoutMs);

        motion::endHeadlessMotion();
        ImGui::DestroyContext(dlCtx);
    }

    std::println("test_gui_math_and_motion: PASS");
    return 0;
}
