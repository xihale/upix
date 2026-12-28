// app/event_wait_policy.hpp — pure event-loop wait and window-visibility policy.
//
// Keeps the interactive SDL main loop from spinning at 62.5 Hz when minimized,
// occluded, or hidden while preserving immediate redraws on return to visible,
// active toast timers when visible, and non-blocking polling during screenshot
// capture or animations.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace upix::app {

inline constexpr std::int32_t kIdleWaitTimeoutMs = 1000;
inline constexpr std::int32_t kMinimizedWaitTimeoutMs = 1000;
inline constexpr std::int32_t kToastMinWaitTimeoutMs = 16;
inline constexpr std::int32_t kToastMaxWaitTimeoutMs = 100;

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
        redrawFrames = std::max(redrawFrames, 2);
    }
    return false;
}

inline bool updateMinimizedState(bool isMinimized, bool& wasMinimized, int& redrawFrames) {
    return updateWindowVisibilityState(isMinimized, wasMinimized, redrawFrames);
}

inline constexpr bool shouldFlushDestroyQueueOnIdle(EventWaitDecision decision, bool hasPendingDestroy) {
    return decision.mode == EventWaitMode::WaitTimeout && hasPendingDestroy;
}

} // namespace upix::app
