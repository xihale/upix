#pragma once

// Deep-idle release of ncnn's process-global Vulkan stack.
//
// Why: the engine idle-release (EngineIdlePolicy, b0b510e) gives the model
// weights' VRAM back after 120s, but the *process-global* Vulkan instance —
// NVIDIA driver user-space, pipeline caches, the SPIR-V pack — measures
// ~130 MB RSS that survives every engine teardown, because nothing ever calls
// ncnn::destroy_gpu_instance(). This module does, once the whole GPU stack has
// been quiet long enough; the next job pays a full (~0.4s) re-init through the
// normal initialize_engine path, which the user accepted for the GUI.
//
// Contract mirrors EngineIdlePolicy (core/distributed/engine_lifecycle.hpp):
// a pure policy with injected `now` (unit-testable), an env-parsed window,
// and the same "0 disables" semantics family as the other warm-engine idle
// switches. The default mirrors the GUI daemon's 300s idle preference; by
// then the coordinator engine (120s) is long gone and only the global Vulkan
// stack still holds memory.
//
// Safety invariants of the teardown:
//  - It serializes with engine init/probing on g_vulkan_init_mutex.
//  - It refuses to fire while UPIX_COORDINATOR_ENGINE_IDLE_SECS=0 keeps a
//    warm coordinator engine alive (a live engine holds ncnn device pointers
//    that a global teardown would strand).
//  - Live work keeps the activity clock fresh (local batches note per tile,
//    the coordinator notes per submission), so nothing with in-flight
//    submits is running when the window expires.

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "core/idle_policy.hpp"

namespace upix {

class GpuDeepIdlePolicy : public IdlePolicy {
public:
    // Aligned with DaemonState's daemon idle default (300s).
    static constexpr std::chrono::seconds kDefaultIdleTimeout{300};

    // `idle_timeout <= 0` disables deep release (the global Vulkan stack stays
    // for the process lifetime).
    explicit GpuDeepIdlePolicy(
        std::chrono::seconds idle_timeout = kDefaultIdleTimeout)
        : IdlePolicy(idle_timeout) {}

    // UPIX_GPU_DEEP_IDLE_SECS: unset/blank -> kDefaultIdleTimeout, "0" ->
    // disabled, positive -> seconds clamped to 86400 (same cap as the daemon's
    // idle setting). Unparsable or negative falls back to the default with a
    // warning rather than silently picking a random window.
    static std::chrono::seconds idle_timeout_from_env();
};

// The process-global policy used by the entry points below. Its window is
// parsed from the environment on first use.
GpuDeepIdlePolicy& gpu_deep_idle_policy();

// Live-engine bookkeeping (called from the Engine base ctor/dtor; counts GPU
// and CPU engines alike — a CPU job keeps the activity clock fresh anyway, so
// counting it too only delays the release until the engine is gone).
void note_engine_alive(int delta);

// Internal hook for the GPU init/probing path: records that the ncnn global
// instance is present again (re-cleared by a successful deep release) and arms
// the deep-idle policy clock. Callers hold g_vulkan_init_mutex.
void note_gpu_stack_present();

// Record GPU-stack activity (job/coordinator sites call this per tile or per
// submission). Thread-safe.
void note_gpu_activity();

// Tear down ncnn's process-global Vulkan instance when the deep-idle policy
// has expired and nothing else holds it up (see the invariants above).
// Returns true when it actually released the stack. Thread-safe; safe to call
// from anywhere, including when no Vulkan support was compiled in.
bool deep_idle_release_gpu_if_expired();

// Force-release the process-global Vulkan stack, ignoring the quiet-time
// policy — the GPU device-loss retry needs the teardown RIGHT NOW, not
// after UPIX_GPU_DEEP_IDLE_SECS of quiet, and the always-warm coupling
// (UPIX_COORDINATOR_ENGINE_IDLE_SECS=0) is a policy about idle-time
// bookkeeping, not a safety boundary for recovery. The LIVE-ENGINE hard
// guard is kept: g_engines_alive != 0 → refused (false), because any live
// engine holds ncnn device/net state a global teardown would strand. That
// guard is also what keeps a stalled-submit process safe: the leaked
// engines never run their destructors, the count never reaches 0, and both
// this entry point and the desktop reaper refuse forever after. Idempotent
// when the stack is already torn down (returns true). Caller must have
// destroyed its engines first. Serializes on g_vulkan_init_mutex, so it
// cannot race engine creation or the desktop reaper. Calls
// note_gpu_activity() after a successful release so the idle clock starts
// fresh.
bool deep_idle_force_release_gpu();

// Immediately release a probe-only process-global Vulkan stack (e.g. after
// Settings device enumeration), ignoring UPIX_GPU_DEEP_IDLE_SECS=0 and
// UPIX_COORDINATOR_ENGINE_IDLE_SECS=0. Preserves g_vulkan_init_mutex lock
// ordering and the g_engines_alive == 0 hard guard so an active inference job
// or warm coordinator engine is never disrupted. Calls trim_process_memory()
// when teardown occurs. Returns true if the stack was released.
bool deep_idle_release_probe_gpu_stack();

// Return free heap to the OS where the allocator supports it (glibc
// malloc_trim, Android Bionic mallopt(M_PURGE_ALL/M_PURGE); no-op elsewhere),
// after releasing idle PNG worker inline scratch buffers.
// Call after a job's big transient buffers die and after a deep release, so
// post-job RSS settles at the true floor.
void trim_process_memory();

// Diagnostic / unit-test counter incremented on every trim_process_memory() call.
uint64_t trim_process_memory_count();

// Current live Engine count (maintained by Engine base ctor/dtor).
int live_engine_count();

// True when the global Vulkan stack has been initialized through the engine
// init/probing path and has not been torn down.
bool is_gpu_stack_present();

// True when teardown_vulkan_stack_locked() has torn down the global Vulkan
// stack and no subsequent initialize has re-armed it.
bool is_gpu_stack_torn_down();

// Re-parse UPIX_GPU_DEEP_IDLE_SECS into the process-global policy (for tests
// that toggle the env var across cases in the same process).
void reload_gpu_deep_idle_policy_from_env();

// Process-wide, reference-counted GPU deep-idle reaper service.
//
// Long-lived modes (Desktop GUI, standalone/embedded Coordinator, ServeDaemon)
// each hold a Handle for their active lifetime. At most one background sweep
// thread runs per process regardless of how many handles are active; the
// thread starts when the first handle is acquired (unless disabled via
// UPIX_GPU_DEEP_IDLE_SECS=0) and stops/joins cleanly when the last handle is
// released.
class GpuDeepIdleReaper {
public:
    class Handle {
    public:
        Handle() noexcept = default;
        ~Handle();
        Handle(Handle&& other) noexcept;
        Handle& operator=(Handle&& other) noexcept;
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;

        explicit operator bool() const noexcept { return active_; }
        void reset() noexcept;

    private:
        friend class GpuDeepIdleReaper;
        explicit Handle(bool active) noexcept : active_(active) {}
        bool active_ = false;
    };

    // Acquire a reference-counted handle to the process-wide reaper.
    static Handle acquire();

    // Diagnostics / unit-test observability.
    static size_t active_handles();
    static bool is_running();
    static uint64_t thread_start_count();
    static uint64_t sweep_count();
};

} // namespace upix
