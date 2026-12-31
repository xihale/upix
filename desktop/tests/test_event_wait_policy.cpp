// Headless unit tests for the desktop event-loop wait policy and minimized
// state transitions (no SDL/Vulkan/display needed).
#include "app/event_wait_policy.hpp"
#include "app/idle_wait.hpp"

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
        CHECK(!updateWindowVisibilityState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 2);

        // Entering minimized: clears redrawFrames and skips frame.
        CHECK(updateWindowVisibilityState(true, wasMinimized, redrawFrames));
        CHECK(wasMinimized);
        CHECK(redrawFrames == 0);

        // Background wakeup raises redrawFrames while still minimized: cleared again.
        redrawFrames = 2;
        CHECK(updateWindowVisibilityState(true, wasMinimized, redrawFrames));
        CHECK(wasMinimized);
        CHECK(redrawFrames == 0);

        // Leaving minimized with redrawFrames == 0 (e.g. display server omitted expose):
        // raises redrawFrames to 2 and does not skip.
        CHECK(!updateWindowVisibilityState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 2);

        // Next visible frame after restore: does not bump redrawFrames again.
        redrawFrames = 0;
        CHECK(!updateWindowVisibilityState(false, wasMinimized, redrawFrames));
        CHECK(!wasMinimized);
        CHECK(redrawFrames == 0);

        // Leaving minimized when redrawFrames is already > 2 preserves the higher count.
        CHECK(updateWindowVisibilityState(true, wasMinimized, redrawFrames));
        redrawFrames = 4;
        CHECK(!updateWindowVisibilityState(false, wasMinimized, redrawFrames));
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

    // 10. Animation scheduling policy runs only when visible, focused, on
    //     Workbench tab, playing multi-frame animation, and not upscaling.
    {
        using upix::gui::JobPhase;

        const AnimationScheduleInput base{
            .windowVisible = true,
            .windowFocused = true,
            .activeTab = 0,
            .animPlaying = true,
            .animTotalFrames = 8,
            .jobPhase = JobPhase::Idle,
        };
        CHECK(shouldScheduleAnimation(base));

        // Unfocused visible window disables animation scheduling.
        AnimationScheduleInput unfocused = base;
        unfocused.windowFocused = false;
        CHECK(!shouldScheduleAnimation(unfocused));

        // Non-visible window disables animation scheduling even if focused.
        AnimationScheduleInput nonVisible = base;
        nonVisible.windowVisible = false;
        CHECK(!shouldScheduleAnimation(nonVisible));

        // Non-Workbench tabs disable animation scheduling.
        for (int tab : {1, 2, 3}) {
            AnimationScheduleInput otherTab = base;
            otherTab.activeTab = tab;
            CHECK(!shouldScheduleAnimation(otherTab));
        }

        // Paused or static previews disable animation scheduling.
        AnimationScheduleInput paused = base;
        paused.animPlaying = false;
        CHECK(!shouldScheduleAnimation(paused));

        for (int frames : {0, 1}) {
            AnimationScheduleInput staticPreview = base;
            staticPreview.animTotalFrames = frames;
            CHECK(!shouldScheduleAnimation(staticPreview));
        }

        // Active upscaling phases (Running, Cancelling) disable animation scheduling.
        for (JobPhase phase : {JobPhase::Running, JobPhase::Cancelling}) {
            AnimationScheduleInput upscaling = base;
            upscaling.jobPhase = phase;
            CHECK(!shouldScheduleAnimation(upscaling));
        }

        // Terminal/idle job phases allow animation scheduling to resume.
        for (JobPhase phase :
             {JobPhase::Idle, JobPhase::Done, JobPhase::PartialFailure, JobPhase::Error, JobPhase::Cancelled}) {
            AnimationScheduleInput inactive = base;
            inactive.jobPhase = phase;
            CHECK(shouldScheduleAnimation(inactive));
        }
    }

    // 11. Animation schedule state transitions request a clock reset on resume
    //     from focus loss, non-visibility, tab switch, or upscaling.
    {
        using upix::gui::JobPhase;

        const AnimationScheduleInput playing{
            .windowVisible = true,
            .windowFocused = true,
            .activeTab = 0,
            .animPlaying = true,
            .animTotalFrames = 12,
            .jobPhase = JobPhase::Idle,
        };
        bool wasActive = false;
        bool resetClock = false;

        // First active tick resets clock once; subsequent steady ticks do not.
        CHECK(updateAnimationScheduleState(playing, wasActive, resetClock));
        CHECK(wasActive);
        CHECK(resetClock);

        CHECK(updateAnimationScheduleState(playing, wasActive, resetClock));
        CHECK(wasActive);
        CHECK(!resetClock);

        // Focus loss suspends without resetting; regaining focus triggers clock reset.
        AnimationScheduleInput unfocused = playing;
        unfocused.windowFocused = false;
        CHECK(!updateAnimationScheduleState(unfocused, wasActive, resetClock));
        CHECK(!wasActive);
        CHECK(!resetClock);

        CHECK(updateAnimationScheduleState(playing, wasActive, resetClock));
        CHECK(wasActive);
        CHECK(resetClock);

        // Upscaling Running -> Cancelling -> Done suspends and resets clock on Done.
        AnimationScheduleInput running = playing;
        running.jobPhase = JobPhase::Running;
        CHECK(!updateAnimationScheduleState(running, wasActive, resetClock));
        CHECK(!wasActive);
        CHECK(!resetClock);

        AnimationScheduleInput cancelling = playing;
        cancelling.jobPhase = JobPhase::Cancelling;
        CHECK(!updateAnimationScheduleState(cancelling, wasActive, resetClock));
        CHECK(!wasActive);
        CHECK(!resetClock);

        AnimationScheduleInput done = playing;
        done.jobPhase = JobPhase::Done;
        CHECK(updateAnimationScheduleState(done, wasActive, resetClock));
        CHECK(wasActive);
        CHECK(resetClock);
    }

    // 12. Setting redrawFrames to 1 on an animation tick produces exactly one
    //     poll cycle followed by a blocking wait.
    {
        int redrawFrames = 0;

        // Animation tick raises redrawFrames to 1.
        redrawFrames = std::max(redrawFrames, 1);
        const auto dRender = decideEventWait({
            .redrawFrames = redrawFrames,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dRender.mode == EventWaitMode::Poll);

        // Frame renders and decrements redrawFrames to 0; next iteration blocks.
        --redrawFrames;
        CHECK(redrawFrames == 0);
        const auto dWait = decideEventWait({
            .redrawFrames = redrawFrames,
            .hasShotPath = false,
            .minimized = false,
            .noticeToastTimerActive = false,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(dWait.mode == EventWaitMode::WaitTimeout);
        CHECK(dWait.timeoutMs == kIdleWaitTimeoutMs);
    }

    // 13. Typed redraw budgets: None (0), SingleFrame (1), LayoutSettle (2)
    //     and monotonic requestRedraw semantics.
    {
        CHECK(redrawFrameCount(RedrawBudget::None) == 0);
        CHECK(redrawFrameCount(RedrawBudget::SingleFrame) == 1);
        CHECK(redrawFrameCount(RedrawBudget::LayoutSettle) == 2);

        int redrawFrames = 0;
        requestRedraw(redrawFrames, RedrawBudget::None);
        CHECK(redrawFrames == 0);

        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
        CHECK(redrawFrames == 1);

        // Escalating from SingleFrame to LayoutSettle raises the budget to 2.
        requestRedraw(redrawFrames, RedrawBudget::LayoutSettle);
        CHECK(redrawFrames == 2);

        // Requesting a lower budget never shrinks an already-higher pending budget.
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
        CHECK(redrawFrames == 2);
        requestRedraw(redrawFrames, RedrawBudget::None);
        CHECK(redrawFrames == 2);

        redrawFrames = 4;
        requestRedraw(redrawFrames, RedrawBudget::LayoutSettle);
        CHECK(redrawFrames == 4);
    }

    // 14. Single-frame update (progress poll or animated preview frame advance)
    //     renders exactly one frame when motion is inactive, then sleeps.
    {
        int redrawFrames = 0;

        // No-op wakeup (no state change) schedules zero frames and stays in WaitTimeout.
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::WaitTimeout);

        // Discrete state change or animFrameIdx advance requests SingleFrame (1).
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
        CHECK(redrawFrames == 1);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::Poll);

        // After presenting that single frame with no active motion, budget reaches 0 and sleeps.
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 0);
        const auto waitDecision = decideEventWait({.redrawFrames = redrawFrames});
        CHECK(waitDecision.mode == EventWaitMode::WaitTimeout);
        CHECK(waitDecision.timeoutMs == kIdleWaitTimeoutMs);
    }

    // 15. Structural transition (LayoutSettle) renders exactly two settle frames, then sleeps.
    {
        int redrawFrames = 0;
        requestRedraw(redrawFrames, RedrawBudget::LayoutSettle);
        CHECK(redrawFrames == 2);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::Poll);

        // Frame 1 presented: one settle frame remains.
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 1);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::Poll);

        // Frame 2 presented: budget drained to 0, loop returns to WaitTimeout.
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 0);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::WaitTimeout);
    }

    // 16. Notice toast fade-out steps pace via the 16 ms timeout from computeNoticeToastWaitMs
    //     instead of polling back-to-back.
    {
        int redrawFrames = 0;

        // Timer tick schedules a single fade step frame.
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);
        CHECK(redrawFrames == 1);

        // Fade step does not force redrawFrames = 2; after presenting, budget reaches 0.
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 0);

        const auto waitDecision = decideEventWait({
            .redrawFrames = redrawFrames,
            .noticeToastTimerActive = true,
            .noticeToastRemainingSec = 0.0,
        });
        CHECK(waitDecision.mode == EventWaitMode::WaitTimeout);
        CHECK(waitDecision.timeoutMs == kToastMinWaitTimeoutMs);
        CHECK(computeNoticeToastWaitMs(kNoticeAutoDismissSec + 0.05, 0.0, true) == 16);
    }

    // 17. Active motion schedules single continuation frames and stops with zero tail frames
    //     on the exact frame hasActiveMotion transitions from true to false.
    {
        int redrawFrames = 0;
        requestRedraw(redrawFrames, RedrawBudget::SingleFrame);

        // Motion active across two frames keeps redrawFrames at 1 (Poll).
        completeFrameRedraw(redrawFrames, true);
        CHECK(redrawFrames == 1);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::Poll);

        completeFrameRedraw(redrawFrames, true);
        CHECK(redrawFrames == 1);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::Poll);

        // Motion settles on the next frame: redrawFrames immediately reaches 0 (WaitTimeout).
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 0);
        CHECK(decideEventWait({.redrawFrames = redrawFrames}).mode == EventWaitMode::WaitTimeout);

        // Defensive: negative redrawFrames clamps to 0 when motion is inactive.
        redrawFrames = -3;
        completeFrameRedraw(redrawFrames, false);
        CHECK(redrawFrames == 0);
    }

    // 18. Allowlist event redraw classifier: structural/drop events schedule
    //     LayoutSettle (2 frames) regardless of focus or hover state.
    {
        const EventRedrawCategory structuralEvents[] = {
            EventRedrawCategory::WindowShown,
            EventRedrawCategory::WindowExposed,
            EventRedrawCategory::WindowResized,
            EventRedrawCategory::WindowPixelSizeChanged,
            EventRedrawCategory::WindowMaximized,
            EventRedrawCategory::WindowRestored,
            EventRedrawCategory::WindowDisplayChanged,
            EventRedrawCategory::WindowDisplayScaleChanged,
            EventRedrawCategory::WindowEnterFullscreen,
            EventRedrawCategory::WindowLeaveFullscreen,
            EventRedrawCategory::DropFile,
            EventRedrawCategory::DropComplete,
        };
        for (const EventRedrawCategory cat : structuralEvents) {
            CHECK(classifyEventRedrawBudget({.category = cat, .windowFocused = false, .pointerHovered = false}) ==
                  RedrawBudget::LayoutSettle);
            CHECK(classifyEventRedrawBudget({.category = cat, .windowFocused = true, .pointerHovered = true}) ==
                  RedrawBudget::LayoutSettle);
        }
    }

    // 19. Allowlist event redraw classifier: interactive input and focus
    //     transitions schedule SingleFrame (1 frame), not LayoutSettle.
    {
        const EventRedrawCategory interactiveEvents[] = {
            EventRedrawCategory::KeyDown,          EventRedrawCategory::KeyUp,
            EventRedrawCategory::TextInput,        EventRedrawCategory::TextEditing,
            EventRedrawCategory::MouseButtonDown,  EventRedrawCategory::MouseButtonUp,
            EventRedrawCategory::MouseWheel,       EventRedrawCategory::WindowFocusGained,
            EventRedrawCategory::WindowFocusLost,  EventRedrawCategory::WindowMouseEnter,
            EventRedrawCategory::WindowMouseLeave,
        };
        for (const EventRedrawCategory cat : interactiveEvents) {
            CHECK(classifyEventRedrawBudget({.category = cat, .windowFocused = false, .pointerHovered = false}) ==
                  RedrawBudget::SingleFrame);
            CHECK(classifyEventRedrawBudget({.category = cat, .windowFocused = true, .pointerHovered = true}) ==
                  RedrawBudget::SingleFrame);
        }
    }

    // 20. Pointer motion is gated on window focus or active pointer hover inside
    //     the main window.
    {
        // Unfocused and not hovered -> zero frames (None).
        CHECK(classifyEventRedrawBudget({
                  .category = EventRedrawCategory::MouseMotion,
                  .windowFocused = false,
                  .pointerHovered = false,
              }) == RedrawBudget::None);

        // Focused (even when cursor leaves window, e.g. drag capture) -> SingleFrame.
        CHECK(classifyEventRedrawBudget({
                  .category = EventRedrawCategory::MouseMotion,
                  .windowFocused = true,
                  .pointerHovered = false,
              }) == RedrawBudget::SingleFrame);

        // Unfocused but actively hovered inside main window -> SingleFrame.
        CHECK(classifyEventRedrawBudget({
                  .category = EventRedrawCategory::MouseMotion,
                  .windowFocused = false,
                  .pointerHovered = true,
              }) == RedrawBudget::SingleFrame);

        // Focused and hovered -> SingleFrame.
        CHECK(classifyEventRedrawBudget({
                  .category = EventRedrawCategory::MouseMotion,
                  .windowFocused = true,
                  .pointerHovered = true,
              }) == RedrawBudget::SingleFrame);
    }

    // 21. Unlisted and background events default to RedrawBudget::None and keep
    //     the idle loop sleeping in WaitTimeout with zero Vulkan frames.
    {
        CHECK(classifyEventRedrawBudget({}) == RedrawBudget::None);
        for (bool focused : {false, true}) {
            for (bool hovered : {false, true}) {
                CHECK(classifyEventRedrawBudget({
                          .category = EventRedrawCategory::Other,
                          .windowFocused = focused,
                          .pointerHovered = hovered,
                      }) == RedrawBudget::None);
            }
        }

        int redrawFrames = 0;
        requestRedraw(redrawFrames, classifyEventRedrawBudget({
                                        .category = EventRedrawCategory::Other,
                                        .windowFocused = false,
                                        .pointerHovered = false,
                                    }));
        requestRedraw(redrawFrames, classifyEventRedrawBudget({
                                        .category = EventRedrawCategory::MouseMotion,
                                        .windowFocused = false,
                                        .pointerHovered = false,
                                    }));
        CHECK(redrawFrames == 0);
        const auto waitDecision = decideEventWait({.redrawFrames = redrawFrames});
        CHECK(waitDecision.mode == EventWaitMode::WaitTimeout);
        CHECK(waitDecision.timeoutMs == kIdleWaitTimeoutMs);
    }

    std::printf("test_event_wait_policy: PASS\n");
    return 0;
}
