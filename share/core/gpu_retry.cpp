#include "core/gpu_retry.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>

#include "utils/logger.hpp"

namespace upix {

namespace {
// Retry attempts are cheap-ish (a full re-init is ~0.4s) but not free, and
// each attempt re-runs whole images — cap the blast radius.
constexpr int kDefaultRetryBudget = 2;
constexpr int kMinRetryBudget = 0;
constexpr int kMaxRetryBudget = 5;

// A fence that has not signalled after two minutes is never going to: the
// observed phenotype-B hangs never recover. Floor keeps a too-eager value
// from racing legitimate slow chunks on weak devices; ceiling keeps a typo
// from disabling the watchdog entirely.
constexpr long long kDefaultWatchdogSecs = 120;
constexpr long long kMinWatchdogSecs = 5;
constexpr long long kMaxWatchdogSecs = 3600;
} // namespace

int gpu_retry_budget_from_env() {
    constexpr const char* kVar = "UPIX_GPU_RETRY_MAX";
    const char* raw = std::getenv(kVar);
    if (raw == nullptr || raw[0] == '\0') {
        return kDefaultRetryBudget;
    }
    errno = 0;
    char* end = nullptr;
    const long long parsed = std::strtoll(raw, &end, 10);
    const bool ok = end != raw && errno == 0 && *end == '\0';
    if (!ok || parsed < 0) {
        LOG_WARNING("Engine",
                    "Ignoring invalid {}={} (expected a retry count >= 0, "
                    "0 = never rebuild after device loss); using the {} default",
                    kVar, raw, kDefaultRetryBudget);
        return kDefaultRetryBudget;
    }
    return static_cast<int>(std::clamp(parsed,
                                       static_cast<long long>(kMinRetryBudget),
                                       static_cast<long long>(kMaxRetryBudget)));
}

std::chrono::seconds gpu_submit_watchdog_from_env() {
    constexpr const char* kVar = "UPIX_GPU_SUBMIT_WATCHDOG_SECS";
    const char* raw = std::getenv(kVar);
    if (raw == nullptr || raw[0] == '\0') {
        return std::chrono::seconds{kDefaultWatchdogSecs};
    }
    errno = 0;
    char* end = nullptr;
    const long long secs = std::strtoll(raw, &end, 10);
    const bool ok = end != raw && errno == 0 && *end == '\0';
    if (!ok || secs < 0) {
        LOG_WARNING("Engine",
                    "Ignoring invalid {}={} (expected seconds >= 0, 0 = wait "
                    "unboundedly for the u8 submit thread); using the {}s default",
                    kVar, raw, kDefaultWatchdogSecs);
        return std::chrono::seconds{kDefaultWatchdogSecs};
    }
    if (secs == 0) {
        LOG_INFO("Engine",
                 "{} = 0: the u8 submit watchdog is disabled (a stalled "
                 "submit wedges the process, as before)", kVar);
        return std::chrono::seconds{0};
    }
    return std::chrono::seconds{std::clamp(secs, kMinWatchdogSecs, kMaxWatchdogSecs)};
}

} // namespace upix
