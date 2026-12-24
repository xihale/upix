#pragma once

// Shared idle-window policy and environment timeout parser.
//
// Deliberately a pure leaf header (no engine, Vulkan, or ncnn includes) so both
// `core/gpu_deep_idle.hpp` (included by `core/engine.hpp`) and
// `core/distributed/engine_lifecycle.hpp` (which includes `core/engine.hpp`)
// can inherit from `IdlePolicy` without creating header cycles.

#include <chrono>
#include <optional>
#include <string_view>

namespace upix {

// Pure idle-window bookkeeping: when may a resource be released, how long
// remains until expiry, and how often should a reaper wake up.
class IdlePolicy {
public:
    // `idle_timeout <= 0` disables idle release (resource stays alive forever).
    explicit IdlePolicy(std::chrono::seconds idle_timeout);

    bool enabled() const { return idle_timeout_.count() > 0; }
    std::chrono::seconds idle_timeout() const { return idle_timeout_; }

    // Record resource activity at `now`.
    void note_used(std::chrono::steady_clock::time_point now);

    // True when enabled, used at least once, and at least `idle_timeout()` has
    // passed since the last recorded activity.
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

private:
    std::chrono::seconds idle_timeout_;
    std::chrono::steady_clock::time_point last_used_{};
    bool used_ = false;
};

// Parse a non-negative idle timeout (in seconds) from `env_var`:
//  - unset or empty -> `default_timeout` (no log)
//  - "0" -> 0s (logs info with `disabled_message`)
//  - positive integer -> that many seconds, clamped to `max_seconds` if set
//  - negative, non-numeric, trailing characters, or overflow -> logs warning
//    with `zero_meaning` and falls back to `default_timeout`.
std::chrono::seconds parse_idle_timeout_from_env(
    const char* env_var,
    std::chrono::seconds default_timeout,
    std::optional<long long> max_seconds,
    std::string_view log_tag,
    std::string_view zero_meaning,
    std::string_view disabled_message);

} // namespace upix
