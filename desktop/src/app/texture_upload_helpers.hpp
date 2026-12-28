// app/texture_upload_helpers.hpp — pure staging alignment and output-path cache helpers.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace upix::app {

// Aligns a staging buffer sub-allocation offset to satisfy both
// VkPhysicalDeviceLimits::optimalBufferCopyOffsetAlignment and 4-byte RGBA8 texel alignment.
inline constexpr uint64_t alignStagingOffset(uint64_t offset, uint64_t optimalBufferCopyOffsetAlignment) noexcept {
    const uint64_t limitAlign = std::max<uint64_t>(1u, optimalBufferCopyOffsetAlignment);
    const uint64_t align = std::lcm<uint64_t>(4u, limitAlign);
    const uint64_t rem = offset % align;
    return rem == 0u ? offset : (offset + (align - rem));
}

// Staging ring slots at or below this size stay warm for small uploads; slots
// above this cap are reclaimed once aged out or after one idle timeout.
inline constexpr uint64_t kStagingSlotRetainCapBytes = 1024ull * 1024ull;
inline constexpr std::chrono::milliseconds kStagingIdleTrimDelay{5000};

// Decides whether a staging ring slot is eligible for release. Slots with
// pending uploads or zero capacity are never released.
inline constexpr bool shouldReleaseStagingSlot(uint64_t capacityBytes, uint64_t lastUsedFrame, uint64_t currentFrame,
                                               uint64_t retireLagFrames, bool hasPendingUploads,
                                               bool forceRelease = false,
                                               uint64_t retainCapBytes = kStagingSlotRetainCapBytes) noexcept {
    if (capacityBytes == 0 || hasPendingUploads) {
        return false;
    }
    if (forceRelease) {
        return true;
    }
    if (capacityBytes <= retainCapBytes) {
        return false;
    }
    if (lastUsedFrame == UINT64_MAX) {
        return true;
    }
    return currentFrame >= lastUsedFrame && (currentFrame - lastUsedFrame) >= retireLagFrames;
}

// Computes the single one-shot SDL_WaitEventTimeout deadline (in ms) before
// reclaiming oversized staging buffers on idle. Returns std::nullopt when no
// trim timer is needed, 0 when the delay has already elapsed, or a positive
// millisecond count clamped to [1, INT32_MAX].
inline std::optional<int32_t>
computeStagingTrimWaitMs(bool hasOversizedBuffers, std::chrono::steady_clock::time_point lastUploadAt,
                         std::chrono::steady_clock::time_point now,
                         std::chrono::milliseconds delay = kStagingIdleTrimDelay) noexcept {
    if (!hasOversizedBuffers || lastUploadAt == std::chrono::steady_clock::time_point{}) {
        return std::nullopt;
    }
    if (delay.count() <= 0) {
        return int32_t{0};
    }
    const auto elapsed = (now > lastUploadAt) ? (now - lastUploadAt) : std::chrono::steady_clock::duration::zero();
    if (elapsed >= delay) {
        return int32_t{0};
    }
    const auto remaining = delay - elapsed;
    const auto remMs = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    const auto clamped = std::clamp<int64_t>(remMs, 1, std::numeric_limits<int32_t>::max());
    return static_cast<int32_t>(clamped);
}

struct OutputPathCacheEntry {
    bool exists = false;
    std::chrono::steady_clock::time_point checkedAt{};
};

// Bounded TTL cache for output path existence checks in ensureStageTextures.
// Refreshes immediately when job outputs or the active input's output path change,
// or once the short expiry elapses (detecting external file removal/creation).
struct OutputPathExistsCache {
    static constexpr std::chrono::milliseconds kDefaultTtl{1000};
    static constexpr size_t kMaxEntries = 1024;

    std::unordered_map<std::string, OutputPathCacheEntry> entries;
    size_t lastOutputsCount = 0;
    std::string lastOutputBack;
    std::string lastActiveOutputPath;

    void syncOutputs(const std::vector<std::string>& outputs,
                     const std::string& activeOutputPath) {
        const std::string back = outputs.empty() ? std::string{} : outputs.back();
        if (outputs.size() != lastOutputsCount || back != lastOutputBack) {
            entries.clear();
            lastOutputsCount = outputs.size();
            lastOutputBack = back;
            lastActiveOutputPath = activeOutputPath;
            return;
        }
        if (activeOutputPath != lastActiveOutputPath) {
            if (!activeOutputPath.empty()) {
                entries.erase(activeOutputPath);
            }
            lastActiveOutputPath = activeOutputPath;
        }
    }

    template <typename ExistsFn>
    bool exists(const std::string& path,
                std::chrono::steady_clock::time_point now,
                ExistsFn&& existsFn,
                std::chrono::milliseconds ttl = kDefaultTtl) {
        if (path.empty()) return false;
        auto it = entries.find(path);
        if (it != entries.end() && (now - it->second.checkedAt) < ttl) {
            return it->second.exists;
        }
        if (entries.size() >= kMaxEntries) {
            entries.clear();
        }
        const bool ex = static_cast<bool>(existsFn(path));
        entries[path] = OutputPathCacheEntry{ex, now};
        return ex;
    }

    bool exists(const std::string& path,
                std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now(),
                std::chrono::milliseconds ttl = kDefaultTtl) {
        return exists(
            path,
            now,
            [](const std::string& p) {
                std::error_code ec;
                return std::filesystem::exists(p, ec);
            },
            ttl);
    }

    void clear() {
        entries.clear();
        lastOutputsCount = 0;
        lastOutputBack.clear();
        lastActiveOutputPath.clear();
    }
};

} // namespace upix::app
