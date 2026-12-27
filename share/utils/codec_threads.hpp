#pragma once

#include <thread>

namespace upix {

namespace detail {

inline auto codec_thread_budget_slot() noexcept -> int& {
    // 0 = unset (single-image / non-batch callers keep full hardware concurrency).
    static thread_local int budget = 0;
    return budget;
}

}  // namespace detail

// Active per-worker codec thread cap on the calling thread, or 0 when unset.
inline auto current_codec_thread_budget() noexcept -> int {
    return detail::codec_thread_budget_slot();
}

// RAII guard that binds a per-worker codec thread cap on the calling thread
// and restores the previous cap on scope exit (nestable, exception-safe).
// Non-positive values clear the cap (restoring full hardware concurrency).
class ScopedCodecThreadBudget {
public:
    explicit ScopedCodecThreadBudget(int budget) noexcept
        : prev_(detail::codec_thread_budget_slot()) {
        detail::codec_thread_budget_slot() = budget > 0 ? budget : 0;
    }

    ~ScopedCodecThreadBudget() noexcept {
        detail::codec_thread_budget_slot() = prev_;
    }

    ScopedCodecThreadBudget(const ScopedCodecThreadBudget&) = delete;
    ScopedCodecThreadBudget& operator=(const ScopedCodecThreadBudget&) = delete;
    ScopedCodecThreadBudget(ScopedCodecThreadBudget&&) = delete;
    ScopedCodecThreadBudget& operator=(ScopedCodecThreadBudget&&) = delete;

private:
    int prev_;
};

// Fallback concurrency when std::thread::hardware_concurrency() returns 0.
inline constexpr int kDefaultCodecThreadsFallback = 4;

// Effective codec thread count for the current thread:
//   - Active positive ScopedCodecThreadBudget -> that cap (>= 1).
//   - Unset -> full hardware concurrency (or 4 if unavailable).
inline auto effective_codec_threads(
    unsigned int hw_threads = std::thread::hardware_concurrency()) noexcept -> int {
    if (const int budget = current_codec_thread_budget(); budget > 0) {
        return budget;
    }
    return hw_threads > 0 ? static_cast<int>(hw_threads) : kDefaultCodecThreadsFallback;
}

// Resolve AVIF encoder thread count:
//   - Positive requested_avif_threads (--avif-threads) always overrides.
//   - 0 (auto) uses effective_codec_threads().
inline auto resolve_avif_encoder_threads(
    int requested_avif_threads,
    unsigned int hw_threads = std::thread::hardware_concurrency()) noexcept -> int {
    if (requested_avif_threads > 0) {
        return requested_avif_threads;
    }
    return effective_codec_threads(hw_threads);
}

// Resolve libwebp's boolean use_threads / thread_level flag (0 or 1):
//   - 1 when effective_codec_threads() >= 2.
//   - 0 when effective_codec_threads() == 1.
inline auto webp_decode_use_threads(
    unsigned int hw_threads = std::thread::hardware_concurrency()) noexcept -> int {
    return effective_codec_threads(hw_threads) >= 2 ? 1 : 0;
}

}  // namespace upix
