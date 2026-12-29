// app/idle_wait.hpp — pure event-driven wait & notice toast timing helpers.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace upix::app {

inline constexpr double kNoticeAutoDismissSec = 4.0;
inline constexpr double kNoticeFadeOutSec = 0.20;

// Clamp positive notice toast dt so a delayed wakeup (e.g. after sleeping
// through the full countdown or system suspend) still completes auto-dismiss.
inline double clampNoticeToastDt(double dtSec,
                                 double autoDismissSec = kNoticeAutoDismissSec,
                                 double fadeOutSec = kNoticeFadeOutSec) {
    if (dtSec <= 0.0 || !std::isfinite(dtSec)) return 0.0;
    return std::min(dtSec, autoDismissSec + fadeOutSec);
}

// Compute SDL_WaitEventTimeout duration (in ms) when an auto-dismiss notice
// toast timer is active. During fade-out returns 16 ms; before fade-out waits
// for the full remaining countdown without a 100 ms polling cap.
inline int32_t computeNoticeToastWaitMs(double elapsedSec,
                                        double sinceLastTickSec,
                                        bool fading,
                                        double autoDismissSec = kNoticeAutoDismissSec) {
    if (fading) return 16;
    const double clampedSince = (sinceLastTickSec > 0.0 && std::isfinite(sinceLastTickSec))
        ? sinceLastTickSec
        : 0.0;
    const double elapsed = std::max(0.0, elapsedSec) + clampedSince;
    const double remSec = std::max(0.0, autoDismissSec - elapsed);
    if (remSec <= 0.0) return 0;
    const double remMs = std::ceil(remSec * 1000.0);
    return static_cast<int32_t>(
        std::min(remMs, static_cast<double>(std::numeric_limits<int32_t>::max())));
}

} // namespace upix::app
