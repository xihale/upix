#include "core/idle_policy.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>

#include "utils/logger.hpp"

namespace upix {

namespace {
constexpr auto kMinSweepInterval = std::chrono::seconds{1};
constexpr auto kMaxSweepInterval = std::chrono::seconds{15};
} // namespace

IdlePolicy::IdlePolicy(std::chrono::seconds idle_timeout)
    : idle_timeout_(idle_timeout) {}

void IdlePolicy::note_used(std::chrono::steady_clock::time_point now) {
    last_used_ = now;
    used_ = true;
}

bool IdlePolicy::expired(std::chrono::steady_clock::time_point now) const {
    if (!enabled() || !used_) {
        return false;
    }
    // `now` may precede last_used_ in tests that feed synthetic times; a
    // negative duration is simply "not expired".
    return now - last_used_ >= idle_timeout_;
}

std::optional<std::chrono::milliseconds> IdlePolicy::remaining(
    std::chrono::steady_clock::time_point now) const {
    if (!enabled() || !used_) {
        return std::nullopt;
    }
    // `now` may precede last_used_ in tests that feed synthetic times; the
    // full window is still ahead then.
    const auto left = idle_timeout_ - (now - last_used_);
    if (left <= std::chrono::seconds::zero()) {
        return std::chrono::milliseconds{0};
    }
    // Round up so an event-driven sleeper never wakes a sub-millisecond early
    // and busy-loops until the deadline.
    return std::chrono::ceil<std::chrono::milliseconds>(left);
}

std::chrono::milliseconds IdlePolicy::sweep_interval() const {
    if (!enabled()) {
        return std::chrono::milliseconds{0};
    }
    auto interval = std::chrono::duration_cast<std::chrono::seconds>(
        idle_timeout_ / 4);
    if (interval < kMinSweepInterval) {
        interval = kMinSweepInterval;
    }
    if (interval > kMaxSweepInterval) {
        interval = kMaxSweepInterval;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(interval);
}

std::chrono::seconds parse_idle_timeout_from_env(
    const char* env_var,
    std::chrono::seconds default_timeout,
    std::optional<long long> max_seconds,
    std::string_view log_tag,
    std::string_view zero_meaning,
    std::string_view disabled_message) {
    const char* raw = std::getenv(env_var);
    if (raw == nullptr || raw[0] == '\0') {
        return default_timeout;
    }
    errno = 0;
    char* end = nullptr;
    const long long secs = std::strtoll(raw, &end, 10);
    const bool parsed = end != raw && errno == 0 && *end == '\0';
    if (!parsed || secs < 0) {
        LOG_WARNING(log_tag,
                    "Ignoring invalid {}={} (expected seconds >= 0, 0 = {}); using the {}s default",
                    env_var, raw, zero_meaning, default_timeout.count());
        return default_timeout;
    }
    if (secs == 0) {
        LOG_INFO(log_tag, "{} = 0: {}", env_var, disabled_message);
    }
    if (max_seconds.has_value()) {
        return std::chrono::seconds{std::min(secs, *max_seconds)};
    }
    return std::chrono::seconds{secs};
}

} // namespace upix
