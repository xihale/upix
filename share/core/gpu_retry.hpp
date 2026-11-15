#pragma once

// GPU device-loss recovery: retry classification + knobs.
//
// Root cause (kernel-log confirmed): NVIDIA Xid 13 — the driver frontend
// mis-schedules under dense small compute-kernel submission; every new
// Vulkan context fails with ~20% probability, concentrated in a process's
// first tile batches. Two phenotypes:
//   A (common): vkWaitForFences/vkQueueSubmit return VK_ERROR_DEVICE_LOST —
//     the error path is sound, but the batch loses those files.
//   B (rare): a fence wait hangs forever — without a watchdog the process
//     wedges (ncnn's submit_and_wait has no timeout).
//
// Recovery contract, decided from STRUCTURED markers stamped at the error's
// creation site — never from message text or code-range sniffing:
//   - EngineError::transient_gpu: submit/fence-level failures (codes 204 /
//     210 / 212-submit / 214) and the empty-GPU-output device-lost
//     signature. The retry layer may tear down the process-global Vulkan
//     stack, rebuild the engines and re-run just the failed files.
//   - EngineError::submit_stalled: the submit watchdog fired (phenotype B).
//     Final: no retry. The engine owner must LEAK the engine (and its
//     context objects) — the abandoned submit thread is pinned inside
//     submit_and_wait, and freeing Vulkan state it still references is
//     use-after-free. The leak keeps g_engines_alive > 0 forever, which
//     permanently refuses deep-idle releases for this process — the
//     accepted cost of not crashing.
//
// Classification constraint: a genuine allocation OOM that survives the
// per-image tile-shrink ladder is NOT retryable (a rebuild would fail
// again) — those errors carry no transient marker (preflight refusals,
// host-memory refusals). The one deliberate overlap is the empty-output
// blob: it is both OOM (so the shrink ladder still runs first) and marked
// transient (so a device-lost empty output that survives everything is
// retried — the observed end-state of phenotype A).

#include <chrono>

#include "core/engine.hpp"
#include "core/tile_processor.hpp"

namespace upix {

// ── Pure decision functions (unit-tested; no environment access) ────────────

// Rebuild the stack and re-run this file: only device-lost aftermath, never
// a stalled context, never anything unmarked.
inline bool is_retryable_gpu_failure(const EngineError& e) {
    return e.transient_gpu && !e.submit_stalled;
}
inline bool is_retryable_gpu_failure(const TileProcessorError& e) {
    return e.transient_gpu && !e.submit_stalled;
}

// The submit watchdog fired: the engine (and everything it borrowed from the
// old context) must be leaked, not destroyed.
inline bool is_stalled_gpu_failure(const EngineError& e) {
    return e.submit_stalled;
}
inline bool is_stalled_gpu_failure(const TileProcessorError& e) {
    return e.submit_stalled;
}

// ── Knobs (env-parsed once by the callers; pure + unit-tested here) ─────────

// UPIX_GPU_RETRY_MAX: how many stack-rebuild attempts the batch/single-file
// layer may spend on retryable GPU failures. Unset/blank → 2; garbage or
// negative → 2 with a warning; numeric values are clamped to [0, 5] (0
// disables the retry — the tests use that to pin the no-retry behavior).
int gpu_retry_budget_from_env();

// UPIX_GPU_SUBMIT_WATCHDOG_SECS: how long flush_slot waits for the u8
// pipeline's async submit thread before declaring it abandoned (phenotype B
// → clean stall error instead of a wedged process). Unset/blank → 120s;
// garbage/negative → 120s with a warning; 0 = disabled (the pre-watchdog
// unbounded wait); otherwise clamped to [5, 3600]. The float pipeline and
// the synchronous submit sites have no submit thread to watch — they keep
// the old unbounded wait by design (a hung engine thread has nothing to
// time out against).
std::chrono::seconds gpu_submit_watchdog_from_env();

} // namespace upix
