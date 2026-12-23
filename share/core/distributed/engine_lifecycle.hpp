#pragma once

// Idle-release lifecycle for the Coordinator's long-lived inference engine.
//
// Why: the desktop GUI process hosts two engine owners — the Coordinator
// (phone submissions, lazily created on the first task and, before this, kept
// warm for the whole process lifetime) and the local batch pipeline
// (share/core/batch.cpp builds an EnginePool for its jobs). Each holds its own
// copy of the model weights (AnimeSharp-x4 ≈ 31 MB; larger models more), so an
// idle GUI permanently pinned roughly twice the weights it needed.
//
// The convergence: release the Coordinator's engine once it has been idle for
// a configurable window, and recreate it through the same factory on the next
// submission. Remote service availability is unchanged — a task never fails
// because the engine was released; it just pays the (re-)initialization cost
// once, after a long idle. `UPIX_COORDINATOR_ENGINE_IDLE_SECS=0` disables the
// behavior and restores the always-warm engine.
//
// Everything here is deliberately free of clocks, threads and real engines: the
// decision takes `now` as an argument and engine creation is injected, so the
// policies are unit-testable with a fake engine (desktop/tests/
// test_engine_lifecycle.cpp).

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/engine.hpp"
#include "utils/expected.hpp"

namespace upix {

// Pure idle-window bookkeeping: when may the engine be destroyed, how often
// should the reaper wake up, and where does the configured window come from.
class EngineIdlePolicy {
public:
    // Long enough that a phone batch's inter-image gap (write output, save
    // checkpoint, submit the next image) never pays a re-init, short enough
    // that an idle GUI gives the weights back promptly.
    static constexpr std::chrono::seconds kDefaultIdleTimeout{120};

    // `idle_timeout <= 0` disables idle release (engine stays warm forever).
    explicit EngineIdlePolicy(
        std::chrono::seconds idle_timeout = kDefaultIdleTimeout);

    bool enabled() const { return idle_timeout_.count() > 0; }
    std::chrono::seconds idle_timeout() const { return idle_timeout_; }

    // Record engine activity at `now`.
    void note_used(std::chrono::steady_clock::time_point now);

    // True when the engine may be destroyed now: the policy is enabled and at
    // least `idle_timeout()` has passed since the last recorded activity.
    bool expired(std::chrono::steady_clock::time_point now) const;

    // Time left until `expired(now)` turns true: the exact deadline for an
    // event-driven caller to sleep until instead of polling. nullopt when
    // disabled or never used; 0ms once the window has already elapsed.
    auto remaining(std::chrono::steady_clock::time_point now) const
        -> std::optional<std::chrono::milliseconds>;

    // Wake interval for the thread that drives expired(): a quarter of the
    // timeout clamped to [1s, 15s] — close enough to the deadline to bound the
    // residency overshoot, coarse enough never to spin. {0} when disabled.
    std::chrono::milliseconds sweep_interval() const;

    // UPIX_COORDINATOR_ENGINE_IDLE_SECS: unset/blank -> kDefaultIdleTimeout,
    // "0" -> disabled, positive -> that many seconds. Anything unparsable (or
    // negative) falls back to the default and logs a warning rather than
    // silently picking a random window.
    static std::chrono::seconds idle_timeout_from_env();

private:
    std::chrono::seconds idle_timeout_;
    std::chrono::steady_clock::time_point last_used_{};
    bool used_ = false;
};

// Owns the single lazily created engine of a long-lived process and releases
// it when idle. Creation goes through an injected factory, so the
// release/recreate path is testable without a real engine.
//
// NOT thread-safe by design: the owner (Coordinator) serializes every call
// under its engine mutex — which is also what guarantees no inference is in
// flight while the engine is being destroyed.
class IdleEngineSlot {
public:
    using Factory =
        std::function<expected<std::unique_ptr<Engine>, std::string>()>;

    IdleEngineSlot(Factory factory, EngineIdlePolicy policy);
    ~IdleEngineSlot() = default;
    IdleEngineSlot(const IdleEngineSlot&) = delete;
    IdleEngineSlot& operator=(const IdleEngineSlot&) = delete;

    // The live engine, created on first use and recreated after a release.
    // On factory failure nothing is cached (a retry may succeed) and the
    // factory's error is returned.
    auto acquire(std::chrono::steady_clock::time_point now)
        -> expected<Engine*, std::string>;

    // Record activity on the current engine; no-op when there is none.
    void touch(std::chrono::steady_clock::time_point now);

    // Destroy the engine when the policy says it has been idle long enough.
    // Returns true when it was released (the caller must then invalidate any
    // state derived from it, e.g. the loaded model name).
    bool release_if_idle(std::chrono::steady_clock::time_point now);

    bool has_engine() const { return engine_ != nullptr; }
    // Raw engine for callers that already acquired it (may be nullptr).
    Engine* engine() const { return engine_.get(); }
    const EngineIdlePolicy& policy() const { return policy_; }
    // Re-arm the idle policy (owner serializes; used before start()).
    void set_policy(EngineIdlePolicy policy) { policy_ = policy; }
    // Replace the engine creation factory (owner serializes; used before start()).
    void set_factory(Factory factory) { factory_ = std::move(factory); }
    // Explicitly destroy any held engine (e.g. on failed startup cleanup).
    void reset() { engine_.reset(); }
    // Creation attempts that succeeded, for logging/tests.
    size_t created() const { return created_; }

private:
    Factory factory_;
    EngineIdlePolicy policy_;
    std::unique_ptr<Engine> engine_;
    size_t created_ = 0;
};

} // namespace upix
