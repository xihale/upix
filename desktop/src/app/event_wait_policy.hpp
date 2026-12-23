// app/event_wait_policy.hpp — pure event-loop wait and minimized-state policy.
//
// Keeps the interactive SDL main loop from spinning at 62.5 Hz when minimized
// while preserving immediate redraws on restore, active toast timers when
// visible, and non-blocking polling during screenshot capture or animations.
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
    bool noticeToastTimerActive = false;
    double noticeToastRemainingSec = 0.0;
};

inline EventWaitDecision decideEventWait(const EventWaitInput& in) {
    if (in.hasShotPath) {
        return {EventWaitMode::Poll, 0};
    }
    if (in.minimized) {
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

// Updates minimized tracking after SDL event processing.
// Returns true when the current frame should be skipped (window is minimized),
// clearing redrawFrames so the next iteration blocks in SDL_WaitEventTimeout.
// When leaving the minimized state, raises redrawFrames to at least 2 so the
// window redraws immediately even if the display server omits an expose event.
inline bool updateMinimizedState(bool isMinimized, bool& wasMinimized, int& redrawFrames) {
    if (isMinimized) {
        wasMinimized = true;
        redrawFrames = 0;
        return true;
    }
    if (wasMinimized) {
        wasMinimized = false;
        redrawFrames = std::max(redrawFrames, 2);
    }
    return false;
}

} // namespace upix::app
