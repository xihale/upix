// app/idle_wait.hpp — pure event-driven wait & notice toast timing helpers.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stop_token>

namespace upix::app {

inline constexpr double kNoticeAutoDismissSec = 4.0;
inline constexpr double kNoticeFadeOutSec = 0.20;

// Stop-aware timed wait for the deep-idle GPU reaper thread. Returns
// immediately when `st` receives a stop request; otherwise sleeps for the full
// `nap` duration without intermediate polling wakeups. Returns true when the
// interval elapsed without a stop request.
inline bool waitStoppableInterval(std::stop_token st, std::chrono::milliseconds nap) {
    if (st.stop_requested()) return false;
    if (nap.count() <= 0) return true;
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lk(m);
    cv.wait_for(lk, st, nap, [] { return false; });
    return !st.stop_requested();
}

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
