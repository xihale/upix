// app/event_wait_policy.hpp — pure event-loop wait and window-visibility policy.
//
// Keeps the interactive SDL main loop from spinning at 62.5 Hz when minimized,
// occluded, or hidden while preserving immediate redraws on return to visible,
// active toast timers when visible, and non-blocking polling during screenshot
// capture or animations.
#pragma once

#include "app/job_phase.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace upix::app {

inline constexpr std::int32_t kIdleWaitTimeoutMs = 1000;
inline constexpr std::int32_t kMinimizedWaitTimeoutMs = 1000;
inline constexpr std::int32_t kToastMinWaitTimeoutMs = 16;
inline constexpr std::int32_t kToastMaxWaitTimeoutMs = 100;

enum class RedrawBudget : int {
    None = 0,
    SingleFrame = 1,
    LayoutSettle = 2,
};

enum class EventRedrawCategory {
    Other = 0,
    // Structural window and drop events (LayoutSettle)
    WindowShown,
    WindowExposed,
    WindowResized,
    WindowPixelSizeChanged,
    WindowMaximized,
    WindowRestored,
    WindowDisplayChanged,
    WindowDisplayScaleChanged,
    WindowEnterFullscreen,
    WindowLeaveFullscreen,
    DropFile,
    DropComplete,
    // Interactive input and focus transitions (SingleFrame)
    KeyDown,
    KeyUp,
    TextInput,
    TextEditing,
    MouseButtonDown,
    MouseButtonUp,
    MouseWheel,
    WindowFocusGained,
    WindowFocusLost,
    WindowMouseEnter,
    WindowMouseLeave,
    // Pointer motion (focus/hover gated)
    MouseMotion,
};

struct EventRedrawInput {
    EventRedrawCategory category = EventRedrawCategory::Other;
    bool windowFocused = false;
    bool pointerHovered = false;
};

// Classifies an SDL-independent event category and window context into a
// redraw budget using a strict allowlist. Unlisted/background events and
// unfocused, non-hovered pointer motion return RedrawBudget::None so the idle
// event loop avoids unnecessary Vulkan frame submissions.
inline constexpr RedrawBudget classifyEventRedrawBudget(const EventRedrawInput& in) noexcept {
    switch (in.category) {
    case EventRedrawCategory::WindowShown:
    case EventRedrawCategory::WindowExposed:
    case EventRedrawCategory::WindowResized:
    case EventRedrawCategory::WindowPixelSizeChanged:
    case EventRedrawCategory::WindowMaximized:
    case EventRedrawCategory::WindowRestored:
    case EventRedrawCategory::WindowDisplayChanged:
    case EventRedrawCategory::WindowDisplayScaleChanged:
    case EventRedrawCategory::WindowEnterFullscreen:
    case EventRedrawCategory::WindowLeaveFullscreen:
    case EventRedrawCategory::DropFile:
    case EventRedrawCategory::DropComplete:
        return RedrawBudget::LayoutSettle;
    case EventRedrawCategory::KeyDown:
    case EventRedrawCategory::KeyUp:
    case EventRedrawCategory::TextInput:
    case EventRedrawCategory::TextEditing:
    case EventRedrawCategory::MouseButtonDown:
    case EventRedrawCategory::MouseButtonUp:
    case EventRedrawCategory::MouseWheel:
    case EventRedrawCategory::WindowFocusGained:
    case EventRedrawCategory::WindowFocusLost:
    case EventRedrawCategory::WindowMouseEnter:
    case EventRedrawCategory::WindowMouseLeave:
        return RedrawBudget::SingleFrame;
    case EventRedrawCategory::MouseMotion:
        return (in.windowFocused || in.pointerHovered) ? RedrawBudget::SingleFrame : RedrawBudget::None;
    case EventRedrawCategory::Other:
    default:
        return RedrawBudget::None;
    }
}

inline constexpr int redrawFrameCount(RedrawBudget budget) { return static_cast<int>(budget); }

inline void requestRedraw(int& redrawFrames, RedrawBudget budget) {
    const int frames = redrawFrameCount(budget);
    if (frames > redrawFrames) {
        redrawFrames = frames;
    }
}

// Advances the pending redraw budget after a frame is presented. Decrements
// remaining frames by one and, while spring/hover motion is active, schedules
// a single continuation frame so settling motion reaches redrawFrames == 0 on
// the exact frame motion becomes inactive with no extra tail frame.
inline void completeFrameRedraw(int& redrawFrames, bool hasActiveMotion) {
    if (redrawFrames > 0) {
        --redrawFrames;
    } else {
        redrawFrames = 0;
    }
    if (hasActiveMotion) {
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
    }
}

enum class EventWaitMode {
    Poll,
    WaitTimeout,
};

struct EventWaitDecision {
    EventWaitMode mode = EventWaitMode::WaitTimeout;
    std::int32_t timeoutMs = kIdleWaitTimeoutMs;

    bool operator==(const EventWaitDecision&) const = default;
};

struct EventWaitInput {
    int redrawFrames = 0;
    bool hasShotPath = false;
    bool minimized = false;
    bool occluded = false;
    bool hidden = false;
    bool noticeToastTimerActive = false;
    double noticeToastRemainingSec = 0.0;
};

inline constexpr bool isWindowNonVisible(const EventWaitInput& in) { return in.minimized || in.occluded || in.hidden; }

inline EventWaitDecision decideEventWait(const EventWaitInput& in) {
    if (in.hasShotPath) {
        return {EventWaitMode::Poll, 0};
    }
    if (isWindowNonVisible(in)) {
        return {EventWaitMode::WaitTimeout, kMinimizedWaitTimeoutMs};
    }
    if (in.redrawFrames > 0) {
        return {EventWaitMode::Poll, 0};
    }
    if (in.noticeToastTimerActive) {
        if (!(in.noticeToastRemainingSec > 0.0)) {
            return {EventWaitMode::WaitTimeout, kToastMinWaitTimeoutMs};
        }
        const double ms = std::ceil(in.noticeToastRemainingSec * 1000.0);
        if (ms >= static_cast<double>(kToastMaxWaitTimeoutMs)) {
            return {EventWaitMode::WaitTimeout, kToastMaxWaitTimeoutMs};
        }
        const auto waitMs = std::clamp(static_cast<std::int32_t>(ms), kToastMinWaitTimeoutMs, kToastMaxWaitTimeoutMs);
        return {EventWaitMode::WaitTimeout, waitMs};
    }
    return {EventWaitMode::WaitTimeout, kIdleWaitTimeoutMs};
}

// Updates combined non-visible (minimized, occluded, or hidden) tracking after
// SDL event processing. Returns true when the current frame should be skipped,
// clearing redrawFrames so the next iteration blocks in SDL_WaitEvent /
// SDL_WaitEventTimeout. When returning to visible, raises redrawFrames to at
// least 2 so the window redraws immediately even if the display server omits
// an expose event.
inline bool updateWindowVisibilityState(bool isNonVisible, bool& wasNonVisible, int& redrawFrames) {
    if (isNonVisible) {
        wasNonVisible = true;
        redrawFrames = 0;
        return true;
    }
    if (wasNonVisible) {
        wasNonVisible = false;
        requestRedraw(redrawFrames, RedrawBudget::LayoutSettle);
    }
    return false;
}

struct AnimationScheduleInput {
    bool windowVisible = true;
    bool windowFocused = true;
    int activeTab = 0;
    bool animPlaying = false;
    int animTotalFrames = 0;
    upix::gui::JobPhase jobPhase = upix::gui::JobPhase::Idle;
};

// Returns true when animated preview timers and frame advancement should run.
// Suspends automatically while the window is non-visible or unfocused, when
// viewing a non-Workbench tab, when playback is paused or static, or while an
// upscaling job is actively running or cancelling.
inline constexpr bool shouldScheduleAnimation(const AnimationScheduleInput& in) noexcept {
    if (!in.windowVisible || !in.windowFocused) {
        return false;
    }
    if (in.activeTab != 0) {
        return false;
    }
    if (!in.animPlaying || in.animTotalFrames <= 1) {
        return false;
    }
    if (upix::gui::isJobActivePhase(in.jobPhase)) {
        return false;
    }
    return true;
}

// Tracks active vs. suspended animation scheduling across frames. Sets
// `resetClock` to true on the transition from suspended to active so callers
// reset `ui.animLastTick` and `ui.animAccumMs` without fast-forwarding.
inline constexpr bool updateAnimationScheduleState(const AnimationScheduleInput& in, bool& wasActive,
                                                   bool& resetClock) noexcept {
    const bool active = shouldScheduleAnimation(in);
    resetClock = active && !wasActive;
    wasActive = active;
    return active;
}

} // namespace upix::app
