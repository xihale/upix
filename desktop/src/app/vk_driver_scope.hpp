// app/vk_driver_scope.hpp — cross-platform Vulkan loader driver scoping with
// RAII environment restoration and automatic unscoped fallback.
//
// Keeps discrete GPUs suspended during desktop GUI Vulkan initialization on
// Linux/BSD and Windows hybrid laptops while preserving user loader overrides
// and ensuring in-process ncnn compute probing always sees all installed GPUs.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace upix::app {

struct VulkanDriverScope {
    std::string envVar;
    std::string value;

    bool operator==(const VulkanDriverScope&) const = default;
};

struct VulkanLoaderEnvOverrides {
    std::optional<std::string> driversSelect = std::nullopt;
    std::optional<std::string> driversDisable = std::nullopt;
    std::optional<std::string> driverFiles = std::nullopt;
    std::optional<std::string> icdFilenames = std::nullopt;
};

struct PosixIcdScanInput {
    VulkanLoaderEnvOverrides overrides = {};
    std::optional<std::string> xdgDataDirs = std::nullopt;
    std::optional<std::string> xdgConfigDirs = std::nullopt;
    std::optional<std::string> addDriverFiles = std::nullopt;
    std::vector<std::filesystem::path> standardIcdDirs = {
        "/etc/vulkan/icd.d",
        "/usr/share/vulkan/icd.d",
        "/usr/local/share/vulkan/icd.d",
    };
};

// Returns true when any user-provided Vulkan loader driver override is set
// (VK_LOADER_DRIVERS_SELECT, VK_LOADER_DRIVERS_DISABLE, VK_DRIVER_FILES, or
// legacy VK_ICD_FILENAMES).
bool hasUserVulkanDriverOverride(const VulkanLoaderEnvOverrides& overrides);

// Reads current process Vulkan loader driver override environment variables.
VulkanLoaderEnvOverrides readProcessVulkanLoaderOverrides();

// Splits a PATH-style string on `delimiter` into non-empty segments.
std::vector<std::string> splitEnvPathList(std::string_view value, char delimiter);

// Scans Khronos ICD search directories and VK_ADD_DRIVER_FILES on Linux/BSD to
// build a VK_LOADER_DRIVERS_SELECT filter covering detected integrated GPU
// manifests (intel_icd*.json, intel_hasvk_icd*.json, radeon_icd*.json).
std::optional<VulkanDriverScope> detectPosixVulkanDriverScope(const PosixIcdScanInput& input);

// Classifies Windows Vulkan ICD manifest paths and returns a scoping directive
// when an integrated driver (such as igvk*, amd-vulkan*/amdvlk* paired with
// NVIDIA, or qcvk*) is present alongside a discrete driver (such as nv-vk*).
std::optional<VulkanDriverScope> classifyWindowsVulkanDrivers(const std::vector<std::string>& manifestPaths,
                                                              const VulkanLoaderEnvOverrides& overrides = {});

// Platform-aware entry point used by desktop startup.
std::optional<VulkanDriverScope> detectVulkanDriverScope();

// Cross-platform process environment helpers.
std::optional<std::string> getProcessEnvVar(const char* name);
bool setProcessEnvVar(const char* name, const std::string& value);
bool unsetProcessEnvVar(const char* name);

// RAII scope guard that temporarily sets a Vulkan loader environment variable
// and unconditionally restores its previous value (or unsets it) on restore()
// or destruction.
class VulkanDriverScopeGuard {
public:
    VulkanDriverScopeGuard() = default;
    explicit VulkanDriverScopeGuard(const VulkanDriverScope& scope);
    ~VulkanDriverScopeGuard();

    VulkanDriverScopeGuard(const VulkanDriverScopeGuard&) = delete;
    VulkanDriverScopeGuard& operator=(const VulkanDriverScopeGuard&) = delete;

    VulkanDriverScopeGuard(VulkanDriverScopeGuard&& other) noexcept;
    VulkanDriverScopeGuard& operator=(VulkanDriverScopeGuard&& other) noexcept;

    bool active() const noexcept { return active_; }
    const std::string& envVar() const noexcept { return envVar_; }

    void restore();

private:
    std::string envVar_;
    std::optional<std::string> previousValue_;
    bool active_ = false;
};

// Runs `initFn(bool isScopedAttempt)` with driver scoping active when `scope`
// is present. If the scoped attempt returns false, calls `cleanupFn()`,
// restores the environment immediately, and retries once unscoped via
// `initFn(false)`. If the unscoped attempt also fails, invokes `cleanupFn()`
// before returning false.
template <typename InitFn, typename CleanupFn>
bool runWithVulkanDriverScopeFallback(const std::optional<VulkanDriverScope>& scope, InitFn&& initFn,
                                      CleanupFn&& cleanupFn, bool* outUsedFallback = nullptr) {
    if (outUsedFallback) *outUsedFallback = false;
    if (scope.has_value()) {
        VulkanDriverScopeGuard guard(*scope);
        if (initFn(true)) {
            guard.restore();
            return true;
        }
        cleanupFn();
        guard.restore();
        if (outUsedFallback) *outUsedFallback = true;
        if (initFn(false)) {
            return true;
        }
        cleanupFn();
        return false;
    }
    if (initFn(false)) {
        return true;
    }
    cleanupFn();
    return false;
}

} // namespace upix::app
