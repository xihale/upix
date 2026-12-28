// Headless unit tests for the desktop event-loop wait policy and minimized
// state transitions (no SDL/Vulkan/display needed).
#include "app/event_wait_policy.hpp"

#include <cstdio>
#include <cstdlib>
#include <limits>

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            std::fprintf(stderr, "CHECK failed (%s:%d): %s\n", __FILE__, __LINE__, #expr);                             \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

int main() {
    using namespace upix::app;

    // 1. Minimized window blocks for 1000 ms even if redrawFrames > 0 or a
    //    notice toast timer is active.
    {
        const auto d1 = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = true,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(d1.mode == EventWaitMode::WaitTimeout);
        CHECK(d1.timeoutMs == kMinimizedWaitTimeoutMs);
        CHECK(d1.timeoutMs == 1000);

        const auto d2 = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = true,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.02,
        });
        CHECK(d2.mode == EventWaitMode::WaitTimeout);
        CHECK(d2.timeoutMs == 1000);

        const auto d3 = decideEventWait({
            .redrawFrames = 4,
            .hasShotPath = false,
            .minimized = true,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 1.5,
        });
        CHECK(d3.mode == EventWaitMode::WaitTimeout);
        CHECK(d3.timeoutMs == 1000);
    }

    // 2. Screenshot capture (--shot) always polls non-blockingly.
    {
        const auto d1 = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = true,
            .minimized = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(d1.mode == EventWaitMode::Poll);

        const auto d2 = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = true,
            .minimized = true,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.05,
        });
        CHECK(d2.mode == EventWaitMode::Poll);
    }

    // 3. Visible window with pending redraws polls non-blockingly.
    {
        const auto d = decideEventWait({
            .redrawFrames = 1,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.05,
        });
        CHECK(d.mode == EventWaitMode::Poll);
    }

    // 4. Visible idle window with active notice toast clamps timeout to [16, 100] ms.
    {
        const auto dZero = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dZero.mode == EventWaitMode::WaitTimeout);
        CHECK(dZero.timeoutMs == kToastMinWaitTimeoutMs);

        const auto dNeg = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = -1.0,
        });
        CHECK(dNeg.mode == EventWaitMode::WaitTimeout);
        CHECK(dNeg.timeoutMs == kToastMinWaitTimeoutMs);

        const auto dNan = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = std::numeric_limits<double>::quiet_NaN(),
        });
        CHECK(dNan.mode == EventWaitMode::WaitTimeout);
        CHECK(dNan.timeoutMs == kToastMinWaitTimeoutMs);

        const auto dMid = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.045,
        });
        CHECK(dMid.mode == EventWaitMode::WaitTimeout);
        CHECK(dMid.timeoutMs == 45);

        const auto dLong = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 3.5,
        });
        CHECK(dLong.mode == EventWaitMode::WaitTimeout);
        CHECK(dLong.timeoutMs == kToastMaxWaitTimeoutMs);

        const auto dHuge = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 1e12,
        });
        CHECK(dHuge.mode == EventWaitMode::WaitTimeout);
        CHECK(dHuge.timeoutMs == kToastMaxWaitTimeoutMs);
    }

    // 5. Visible idle window without active toast waits 1000 ms.
    {
        const auto d = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.02,
        });
        CHECK(d.mode == EventWaitMode::WaitTimeout);
        CHECK(d.timeoutMs == kIdleWaitTimeoutMs);
        CHECK(d.timeoutMs == 1000);
    }

    // 6. Minimized guard clears redrawFrames and restore triggers an immediate redraw.
    {
        bool wasMinimized = false;
        int redrawFrames = 2;

        // Normal visible frame: unchanged, do not skip.
        CHECK(!updateMinimizedState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 2);

        // Entering minimized: clears redrawFrames and skips frame.
        CHECK(updateMinimizedState(true, wasMinimized, redrawFrames));
        CHECK(wasMinimized);
        CHECK(redrawFrames == 0);

        // Background wakeup raises redrawFrames while still minimized: cleared again.
        redrawFrames = 2;
        CHECK(updateMinimizedState(true, wasMinimized, redrawFrames));
        CHECK(wasMinimized);
        CHECK(redrawFrames == 0);

        // Leaving minimized with redrawFrames == 0 (e.g. display server omitted expose):
        // raises redrawFrames to 2 and does not skip.
        CHECK(!updateMinimizedState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 2);

        // Next visible frame after restore: does not bump redrawFrames again.
        redrawFrames = 0;
        CHECK(!updateMinimizedState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 0);

        // Leaving minimized when redrawFrames is already > 2 preserves the higher count.
        CHECK(updateMinimizedState(true, wasMinimized, redrawFrames));
        redrawFrames = 4;
        CHECK(!updateMinimizedState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 4);
    }

    // 7. Occluded and hidden windows block for 1000 ms even with pending redraws
    //    or active notice toast timers.
    {
        const auto dOccludedRedraw = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = true,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dOccludedRedraw.mode == EventWaitMode::WaitTimeout);
        CHECK(dOccludedRedraw.timeoutMs == kMinimizedWaitTimeoutMs);

        const auto dOccludedToast = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .occluded = true,
            .hidden = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.02,
        });
        CHECK(dOccludedToast.mode == EventWaitMode::WaitTimeout);
        CHECK(dOccludedToast.timeoutMs == kMinimizedWaitTimeoutMs);

        const auto dHiddenRedraw = decideEventWait({
            .redrawFrames = 3,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = true,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dHiddenRedraw.mode == EventWaitMode::WaitTimeout);
        CHECK(dHiddenRedraw.timeoutMs == kMinimizedWaitTimeoutMs);

        const auto dHiddenToast = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = true,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.5,
        });
        CHECK(dHiddenToast.mode == EventWaitMode::WaitTimeout);
        CHECK(dHiddenToast.timeoutMs == kMinimizedWaitTimeoutMs);

        const auto dCombined = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = true,
            .hidden = true,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.05,
        });
        CHECK(dCombined.mode == EventWaitMode::WaitTimeout);
        CHECK(dCombined.timeoutMs == kMinimizedWaitTimeoutMs);
    }

    // 8. Screenshot capture (--shot) still polls non-blockingly when occluded or hidden.
    {
        const auto dOccludedShot = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = true,
            .minimized = false,
            .occluded = true,
            .hidden = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.05,
        });
        CHECK(dOccludedShot.mode == EventWaitMode::Poll);

        const auto dHiddenShot = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = true,
            .minimized = false,
            .occluded = false,
            .hidden = true,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dHiddenShot.mode == EventWaitMode::Poll);
    }

    // 9. Combined visibility guard (occluded/hidden/minimized) clears redrawFrames
    //    while non-visible and triggers an immediate redraw on return to visible.
    {
        bool wasNonVisible = false;
        int redrawFrames = 2;

        // Visible -> occluded: clears redrawFrames and skips frame.
        const EventWaitInput occludedIn{.occluded = true};
        CHECK(isWindowNonVisible(occludedIn));
        CHECK(updateWindowVisibilityState(isWindowNonVisible(occludedIn), wasNonVisible, redrawFrames));
        CHECK(wasNonVisible);
        CHECK(redrawFrames == 0);

        // Background wakeup raises redrawFrames while occluded -> hidden transition:
        // stays non-visible and clears redrawFrames again.
        redrawFrames = 2;
        const EventWaitInput hiddenIn{.hidden = true};
        CHECK(isWindowNonVisible(hiddenIn));
        CHECK(updateWindowVisibilityState(isWindowNonVisible(hiddenIn), wasNonVisible, redrawFrames));
        CHECK(wasNonVisible);
        CHECK(redrawFrames == 0);

        // Returning to visible with redrawFrames == 0 raises redrawFrames to 2.
        const EventWaitInput visibleIn{};
        CHECK(!isWindowNonVisible(visibleIn));
        CHECK(!updateWindowVisibilityState(isWindowNonVisible(visibleIn), wasNonVisible, redrawFrames));
        CHECK(!wasNonVisible);
        CHECK(redrawFrames == 2);

        // Subsequent visible frame does not bump redrawFrames again.
        redrawFrames = 0;
        CHECK(!updateWindowVisibilityState(isWindowNonVisible(visibleIn), wasNonVisible, redrawFrames));
        CHECK(!wasNonVisible);
        CHECK(redrawFrames == 0);

        // Returning to visible when redrawFrames > 2 preserves the higher count.
        CHECK(updateWindowVisibilityState(isWindowNonVisible(occludedIn), wasNonVisible, redrawFrames));
        redrawFrames = 5;
        CHECK(!updateWindowVisibilityState(isWindowNonVisible(visibleIn), wasNonVisible, redrawFrames));
        CHECK(!wasNonVisible);
        CHECK(redrawFrames == 5);
    }

    // 10. Deferred Vulkan destroy-queue flush runs only before blocking idle/non-visible
    //     waits when pending destructions exist, never on active polling frames.
    {
        const auto visibleIdle = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(shouldFlushDestroyQueueOnIdle(visibleIdle, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(visibleIdle, false));

        const auto visibleToastIdle = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = false,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.5,
        });
        CHECK(shouldFlushDestroyQueueOnIdle(visibleToastIdle, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(visibleToastIdle, false));

        const auto minimizedWait = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = true,
            .occluded = false,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(shouldFlushDestroyQueueOnIdle(minimizedWait, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(minimizedWait, false));

        const auto occludedWait = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = true,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(shouldFlushDestroyQueueOnIdle(occludedWait, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(occludedWait, false));

        const auto hiddenWait = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = true,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(shouldFlushDestroyQueueOnIdle(hiddenWait, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(hiddenWait, false));

        const auto activePoll = decideEventWait({
            .redrawFrames = 2,
            .hasShotPath = false,
            .minimized = false,
            .occluded = false,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(!shouldFlushDestroyQueueOnIdle(activePoll, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(activePoll, false));

        const auto shotPoll = decideEventWait({
            .redrawFrames = 0,
            .hasShotPath = true,
            .minimized = true,
            .occluded = false,
            .hidden = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(!shouldFlushDestroyQueueOnIdle(shotPoll, true));
        CHECK(!shouldFlushDestroyQueueOnIdle(shotPoll, false));
    }

    std::printf("test_event_wait_policy: PASS\n");
    return 0;
}
