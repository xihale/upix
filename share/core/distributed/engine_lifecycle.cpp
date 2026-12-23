#include "engine_lifecycle.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "utils/logger.hpp"

namespace upix {

namespace {
constexpr auto kMinSweepInterval = std::chrono::seconds{1};
constexpr auto kMaxSweepInterval = std::chrono::seconds{15};
}  // namespace

EngineIdlePolicy::EngineIdlePolicy(std::chrono::seconds idle_timeout)
    : idle_timeout_(idle_timeout) {}

void EngineIdlePolicy::note_used(std::chrono::steady_clock::time_point now) {
    last_used_ = now;
    used_ = true;
}

bool EngineIdlePolicy::expired(std::chrono::steady_clock::time_point now) const {
    if (!enabled() || !used_) {
        return false;
    }
    // `now` may precede last_used_ in tests that feed synthetic times; a
    // negative duration is simply "not expired".
    return now - last_used_ >= idle_timeout_;
}

std::optional<std::chrono::milliseconds> EngineIdlePolicy::remaining(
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

std::chrono::milliseconds EngineIdlePolicy::sweep_interval() const {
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

std::chrono::seconds EngineIdlePolicy::idle_timeout_from_env() {
    constexpr const char* kVar = "UPIX_COORDINATOR_ENGINE_IDLE_SECS";
    const char* raw = std::getenv(kVar);
    if (raw == nullptr || raw[0] == '\0') {
        return kDefaultIdleTimeout;
    }
    errno = 0;
    char* end = nullptr;
    const long long secs = std::strtoll(raw, &end, 10);
    const bool parsed = end != raw && errno == 0 && *end == '\0';
    if (!parsed || secs < 0) {
        LOG_WARNING("Coordinator",
                    "Ignoring invalid {}={} (expected seconds >= 0, 0 = keep the "
                    "engine warm); using the {}s default",
                    kVar, raw, kDefaultIdleTimeout.count());
        return kDefaultIdleTimeout;
    }
    if (secs == 0) {
        LOG_INFO("Coordinator",
                 "{} = 0: the local engine stays warm for the process lifetime",
                 kVar);
    }
    return std::chrono::seconds{secs};
}

IdleEngineSlot::IdleEngineSlot(Factory factory, EngineIdlePolicy policy)
    : factory_(std::move(factory)), policy_(policy) {}

auto IdleEngineSlot::acquire(std::chrono::steady_clock::time_point now)
    -> expected<Engine*, std::string> {
    if (engine_ == nullptr) {
        // A stale last-use time would otherwise make the freshly created
        // engine look idle the moment it returns.
        auto made = factory_();
        if (!made) {
            return std::unexpected(made.error());
        }
        engine_ = std::move(*made);
        ++created_;
    }
    policy_.note_used(now);
    return engine_.get();
}

void IdleEngineSlot::touch(std::chrono::steady_clock::time_point now) {
    if (engine_ != nullptr) {
        policy_.note_used(now);
    }
}

bool IdleEngineSlot::release_if_idle(std::chrono::steady_clock::time_point now) {
    if (engine_ == nullptr || !policy_.expired(now)) {
        return false;
    }
    // Destroying the engine is what actually gives the model weights back.
    engine_.reset();
    return true;
}

} // namespace upix
