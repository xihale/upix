// app/texture_upload_helpers.hpp — pure staging alignment and output-path cache helpers.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <numeric>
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
