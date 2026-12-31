#include "core/gpu_deep_idle.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "core/distributed/engine_lifecycle.hpp"
#include "core/ncnn_engine_impl.hpp"
#if NCNN_VULKAN
#include "core/ncnn_gpu_pipeline_internal.hpp"
#endif
#include "utils/image_internal.hpp"
#include "utils/logger.hpp"

#if defined(__GLIBC__) || defined(__ANDROID__)
#include <malloc.h>
#endif

namespace upix {

namespace {
// Same ceiling as the GUI daemon's idle preference (host.cpp clamps to
// [0, 86400]).
constexpr long long kMaxIdleSecs = 86400;

std::mutex g_deep_idle_mutex;
std::condition_variable_any g_deep_idle_cv;
// True once the ncnn GPU instance has actually been created through the
// engine init path (try_init_vulkan -> note_gpu_stack_present), cleared on a
// successful teardown. Teardown must never probe ncnn without this flag:
// ncnn::get_gpu_count() lazily creates the Vulkan instance on first call,
// which loads MoltenVK on a host that never initialized the GPU stack (fake
// engines / CPU-only runs) and crashes Intel macOS CI runners.
bool g_stack_present = false;
bool g_stack_torn_down = false;
bool g_warm_coordinator_disable_logged = false;
uint64_t g_policy_generation = 0;
std::atomic<int> g_engines_alive{0};
std::atomic<uint64_t> g_trim_count{0};
} // namespace

void note_engine_alive(int delta) {
    const int prev = g_engines_alive.fetch_add(delta, std::memory_order_acq_rel);
    if (delta < 0 && prev + delta == 0) {
        // Synchronize with reaper_loop's predicate check under g_deep_idle_mutex
        // so the transition to zero live engines can never be missed.
        {
            std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        }
        g_deep_idle_cv.notify_all();
    }
}

std::chrono::seconds GpuDeepIdlePolicy::idle_timeout_from_env() {
    return parse_idle_timeout_from_env(
        "UPIX_GPU_DEEP_IDLE_SECS",
        kDefaultIdleTimeout,
        /*max_seconds=*/kMaxIdleSecs,
        "Engine",
        "keep the Vulkan stack for the process lifetime",
        "the global Vulkan stack stays for the process lifetime");
}

GpuDeepIdlePolicy& gpu_deep_idle_policy() {
    // First use parses the window from the environment; call sites (tests
    // included) set it before touching the GPU stack.
    static GpuDeepIdlePolicy policy{GpuDeepIdlePolicy::idle_timeout_from_env()};
    return policy;
}

void note_gpu_activity() {
    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        const auto now = std::chrono::steady_clock::now();
        const bool was_armed = gpu_deep_idle_policy().remaining(now).has_value();
        gpu_deep_idle_policy().note_used(now);
        should_notify = !was_armed && g_stack_present && !g_stack_torn_down &&
                        g_engines_alive.load(std::memory_order_acquire) == 0;
    }
    if (should_notify) {
        g_deep_idle_cv.notify_all();
    }
}

void note_gpu_stack_present() {
    // Callers hold g_vulkan_init_mutex; lock ordering everywhere is
    // init -> deep_idle, never the reverse.
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        g_stack_present = true;
        g_stack_torn_down = false;
        gpu_deep_idle_policy().note_used(std::chrono::steady_clock::now());
    }
    g_deep_idle_cv.notify_all();
}

// Shared teardown body; callers hold g_vulkan_init_mutex and have passed the
// g_engines_alive / torn-down checks under g_deep_idle_mutex.
static bool teardown_vulkan_stack_locked(const char* why) {
#if NCNN_VULKAN
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (!g_stack_present) {
            return false; // never created, CPU-only, or already released
        }
    }
    if (ncnn::get_gpu_count() == 0) {
        // The stack was recorded present but ncnn no longer sees a device
        // (e.g. created/destroyed outside the engine path). Do not tear down
        // something that is already gone; stop probing it.
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        g_stack_present = false;
        return false;
    }
    ncnn::destroy_gpu_instance();
    detail::clear_vulkan_device_submit_mutexes();
    detail::clear_vulkan_device_model_load_mutexes();
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        g_stack_present = false;
        g_stack_torn_down = true;
    }
    LOG_INFO("Engine",
             "GPU stack released ({}): the next job pays the full re-init",
             why);
    trim_process_memory();
    return true;
#else
    (void)why;
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        g_stack_present = false;
    }
    return false;
#endif
}

bool deep_idle_release_gpu_if_expired() {
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (!g_stack_present || g_stack_torn_down ||
            !gpu_deep_idle_policy().expired(std::chrono::steady_clock::now())) {
            return false;
        }
    }

    // The always-warm coupling: a live coordinator engine holds ncnn device
    // pointers that a global teardown would strand, so the user's explicit
    // "keep the engine warm" choice also keeps the Vulkan stack alive. Read
    // fresh only once a teardown deadline has actually expired so idle checks
    // never touch the environment.
    if (EngineIdlePolicy::idle_timeout_from_env().count() == 0) {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (!g_warm_coordinator_disable_logged) {
            g_warm_coordinator_disable_logged = true;
            LOG_INFO("Engine",
                     "GPU deep idle disabled: UPIX_COORDINATOR_ENGINE_IDLE_SECS=0 "
                     "keeps a warm engine that pins the Vulkan stack");
        }
        return false;
    }

    // Serialize with engine init/probing, then re-check and tear down. The
    // re-check matters: initialize_engine runs on the same mutex, so a job
    // that raced us here re-arms the clock before we get the lock. ncnn's
    // get_gpu_count() keeps reporting devices after destroy_gpu_instance
    // (bookkeeping survives), so the torn-down flag is what makes repeat
    // sweeps no-ops. The live-engine count is the hard guard: any engine
    // (GPU or CPU, any owner) still alive holds ncnn device/net state a
    // global teardown would strand — the release skips and the next sweep
    // retries instead of corrupting it.
    std::lock_guard<std::mutex> init_lock(detail::g_vulkan_init_mutex);
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (!g_stack_present || g_stack_torn_down ||
            !gpu_deep_idle_policy().expired(std::chrono::steady_clock::now()) ||
            g_engines_alive.load(std::memory_order_acquire) != 0) {
            return false;
        }
    }
    const bool released = teardown_vulkan_stack_locked("idle window expired");
    if (released) {
        note_gpu_activity();
    }
    return released;
}

bool deep_idle_force_release_gpu() {
    // No quiet-time check, no always-warm coupling — but the same live-engine
    // hard guard and the same init-mutex serialization as the idle path (an
    // engine rebuild that races us re-creates engines under this mutex, and
    // the guard re-check below sees their constructors' count).
    std::lock_guard<std::mutex> init_lock(detail::g_vulkan_init_mutex);
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (g_engines_alive.load(std::memory_order_acquire) != 0) {
            LOG_WARNING("Engine",
                        "Refusing forced GPU stack release: {} engine(s) still "
                        "alive (a global teardown would strand their device "
                        "state)",
                        g_engines_alive.load(std::memory_order_acquire));
            return false;
        }
        if (g_stack_torn_down) {
            return true;  // idempotent: nothing left to release
        }
    }
    const bool released = teardown_vulkan_stack_locked("forced after device loss");
    if (released) {
        note_gpu_activity();
    }
    return released;
}

bool deep_idle_release_probe_gpu_stack() {
    // Preserve init -> deep_idle lock order and the live-engine hard guard so
    // an active upscaling job or warm coordinator engine is never disrupted.
    // Ignores UPIX_GPU_DEEP_IDLE_SECS=0 and always-warm idle coupling because
    // this only tears down a stack created solely for device enumeration.
    std::lock_guard<std::mutex> init_lock(detail::g_vulkan_init_mutex);
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        if (g_engines_alive.load(std::memory_order_acquire) != 0) {
            return false;
        }
        if (!g_stack_present || g_stack_torn_down) {
            return false;
        }
    }
    const bool released = teardown_vulkan_stack_locked("probe-only enumeration completed");
    if (released) {
        note_gpu_activity();
    }
    return released;
}

void trim_process_memory() {
    detail::release_png_worker_pool_idle_resources();
#if defined(__GLIBC__)
    malloc_trim(0);
#elif defined(__ANDROID__)
#if defined(M_PURGE_ALL)
    if (mallopt(M_PURGE_ALL, 0) == 0) {
#if defined(M_PURGE)
        mallopt(M_PURGE, 0);
#endif
    }
#elif defined(M_PURGE)
    mallopt(M_PURGE, 0);
#endif
#endif
    g_trim_count.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t trim_process_memory_count() { return g_trim_count.load(std::memory_order_acquire); }

int live_engine_count() {
    return g_engines_alive.load(std::memory_order_acquire);
}

bool is_gpu_stack_present() {
    std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
    return g_stack_present;
}

bool is_gpu_stack_torn_down() {
    std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
    return g_stack_torn_down;
}

void reload_gpu_deep_idle_policy_from_env() {
    {
        std::lock_guard<std::mutex> lock(g_deep_idle_mutex);
        gpu_deep_idle_policy() = GpuDeepIdlePolicy{GpuDeepIdlePolicy::idle_timeout_from_env()};
        ++g_policy_generation;
    }
    g_deep_idle_cv.notify_all();
}

namespace {

struct ReaperState {
    std::mutex mutex;
    size_t active_handles = 0;
    std::jthread thread;
    std::atomic<uint64_t> thread_starts{0};
    std::atomic<uint64_t> sweeps{0};
};

ReaperState& reaper_state() {
    static ReaperState state;
    return state;
}

void reaper_loop(std::stop_token st) {
    auto& state = reaper_state();
    std::unique_lock<std::mutex> lk(g_deep_idle_mutex);
    while (!st.stop_requested()) {
        if (!gpu_deep_idle_policy().enabled()) {
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        const auto wait = gpu_deep_idle_policy().remaining(now);
        const bool armed = g_stack_present && !g_stack_torn_down &&
                           g_engines_alive.load(std::memory_order_acquire) == 0 &&
                           wait.has_value();
        if (!armed) {
            // Park indefinitely with zero timer wakeups until the Vulkan stack
            // is present, all live engines have exited, and activity has armed
            // a deadline (or the policy is disabled / stop is requested).
            g_deep_idle_cv.wait(lk, st, [] {
                if (!gpu_deep_idle_policy().enabled()) {
                    return true;
                }
                return g_stack_present && !g_stack_torn_down &&
                       g_engines_alive.load(std::memory_order_acquire) == 0 &&
                       gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now()).has_value();
            });
            continue;
        }
        const uint64_t gen = g_policy_generation;
        if (wait->count() > 0) {
            // Sleep directly until the exact expiration deadline; if
            // note_gpu_activity() extends the deadline while we sleep, we
            // recompute remaining(now) on wakeup without firing teardown.
            g_deep_idle_cv.wait_for(lk, st, *wait, [gen] {
                return g_policy_generation != gen ||
                       !gpu_deep_idle_policy().enabled() ||
                       !g_stack_present || g_stack_torn_down ||
                       g_engines_alive.load(std::memory_order_acquire) != 0;
            });
            continue;
        }
        // Release g_deep_idle_mutex before calling deep_idle_release_gpu_if_expired(),
        // which acquires detail::g_vulkan_init_mutex -> g_deep_idle_mutex.
        lk.unlock();
        const bool released = deep_idle_release_gpu_if_expired();
        state.sweeps.fetch_add(1, std::memory_order_release);
        lk.lock();
        if (!released && !st.stop_requested()) {
            // If teardown was suppressed (e.g. UPIX_COORDINATOR_ENGINE_IDLE_SECS=0)
            // while still armed and expired, park until state or policy changes
            // instead of spinning.
            const auto after = gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now());
            const bool still_expired = g_stack_present && !g_stack_torn_down &&
                                       g_engines_alive.load(std::memory_order_acquire) == 0 &&
                                       after.has_value() && after->count() == 0;
            if (still_expired) {
                g_deep_idle_cv.wait(lk, st, [gen] {
                    if (g_policy_generation != gen || !gpu_deep_idle_policy().enabled() ||
                        !g_stack_present || g_stack_torn_down ||
                        g_engines_alive.load(std::memory_order_acquire) != 0) {
                        return true;
                    }
                    const auto rem =
                        gpu_deep_idle_policy().remaining(std::chrono::steady_clock::now());
                    return !rem.has_value() || rem->count() > 0;
                });
            }
        }
    }
}

void release_reaper_handle() noexcept {
    auto& state = reaper_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.active_handles == 0) {
        return;
    }
    --state.active_handles;
    if (state.active_handles == 0 && state.thread.joinable()) {
        state.thread.request_stop();
        state.thread.join();
    }
}

} // namespace

GpuDeepIdleReaper::Handle::~Handle() {
    reset();
}

GpuDeepIdleReaper::Handle::Handle(Handle&& other) noexcept
    : active_(std::exchange(other.active_, false)) {}

GpuDeepIdleReaper::Handle& GpuDeepIdleReaper::Handle::operator=(Handle&& other) noexcept {
    if (this != &other) {
        reset();
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

void GpuDeepIdleReaper::Handle::reset() noexcept {
    if (std::exchange(active_, false)) {
        release_reaper_handle();
    }
}

GpuDeepIdleReaper::Handle GpuDeepIdleReaper::acquire() {
    auto& state = reaper_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    ++state.active_handles;
    if (state.active_handles == 1 && !state.thread.joinable()) {
        bool enabled = false;
        {
            std::lock_guard<std::mutex> policy_lk(g_deep_idle_mutex);
            enabled = gpu_deep_idle_policy().enabled();
        }
        if (enabled) {
            state.thread_starts.fetch_add(1, std::memory_order_relaxed);
            state.thread = std::jthread([](std::stop_token st) { reaper_loop(st); });
        }
    }
    return Handle{true};
}

size_t GpuDeepIdleReaper::active_handles() {
    auto& state = reaper_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.active_handles;
}

bool GpuDeepIdleReaper::is_running() {
    auto& state = reaper_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.thread.joinable();
}

uint64_t GpuDeepIdleReaper::thread_start_count() {
    return reaper_state().thread_starts.load(std::memory_order_acquire);
}

uint64_t GpuDeepIdleReaper::sweep_count() {
    return reaper_state().sweeps.load(std::memory_order_acquire);
}

} // namespace upix
