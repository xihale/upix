#include "app/vk_driver_scope.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace upix::app {

namespace {

bool isNonEmpty(const std::optional<std::string>& v) { return v.has_value() && !v->empty(); }

std::string asciiLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string extractFileNameLower(std::string_view path) {
    const size_t pos = path.find_last_of("/\\");
    const std::string_view base = (pos == std::string_view::npos) ? path : path.substr(pos + 1);
    return asciiLower(base);
}

bool endsWithJson(std::string_view lowerName) { return lowerName.ends_with(".json"); }

bool isPosixIntelManifest(std::string_view lowerName) {
    if (!endsWithJson(lowerName)) return false;
    return lowerName.starts_with("intel_icd") || lowerName.starts_with("intel_hasvk_icd");
}

bool isPosixRadeonManifest(std::string_view lowerName) {
    if (!endsWithJson(lowerName)) return false;
    return lowerName.starts_with("radeon_icd");
}

void scanIcdDirectoryForJsonFiles(const fs::path& dir, std::vector<std::string>& outNames) {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
    for (const auto& entry : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code fileEc;
        if (!fs::is_regular_file(entry.path(), fileEc) || fileEc) continue;
        const std::string lower = asciiLower(entry.path().filename().string());
        if (endsWithJson(lower)) {
            outNames.push_back(lower);
        }
    }
}

void scanAddDriverPath(const fs::path& p, std::vector<std::string>& outNames) {
    std::error_code ec;
    if (!fs::exists(p, ec) || ec) return;
    if (fs::is_directory(p, ec) && !ec) {
        scanIcdDirectoryForJsonFiles(p, outNames);
        return;
    }
    if (fs::is_regular_file(p, ec) && !ec) {
        const std::string lower = asciiLower(p.filename().string());
        if (endsWithJson(lower)) {
            outNames.push_back(lower);
        }
    }
}

#ifdef _WIN32
std::string wideToUtf8(std::wstring_view ws) {
    if (ws.empty()) return {};
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

void collectRegistryVulkanDrivers(std::vector<std::string>& outPaths) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", 0, KEY_READ, &key) == ERROR_SUCCESS) {
        DWORD index = 0;
        std::wstring valueName(1024, L'\0');
        while (true) {
            DWORD nameLen = static_cast<DWORD>(valueName.size());
            DWORD type = 0;
            DWORD dwordData = 1;
            DWORD dataSize = sizeof(dwordData);
            const LONG rc = RegEnumValueW(key, index++, valueName.data(), &nameLen, nullptr, &type,
                                          reinterpret_cast<LPBYTE>(&dwordData), &dataSize);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc == ERROR_MORE_DATA) {
                if (nameLen >= valueName.size() - 1 && valueName.size() < 32768) {
                    valueName.resize(valueName.size() * 2);
                    --index;
                }
                continue;
            }
            if (rc == ERROR_SUCCESS && type == REG_DWORD && dwordData == 0 && nameLen > 0) {
                outPaths.push_back(wideToUtf8(std::wstring_view(valueName.data(), nameLen)));
            }
        }
        RegCloseKey(key);
    }

    HKEY classKey = nullptr;
    constexpr const wchar_t* kDisplayClassPath =
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kDisplayClassPath, 0, KEY_READ, &classKey) == ERROR_SUCCESS) {
        DWORD subIndex = 0;
        wchar_t subName[256] = {};
        while (true) {
            DWORD subLen = static_cast<DWORD>(std::size(subName));
            const LONG rc = RegEnumKeyExW(classKey, subIndex++, subName, &subLen, nullptr, nullptr, nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS) break;
            if (rc != ERROR_SUCCESS) continue;

            HKEY subKey = nullptr;
            if (RegOpenKeyExW(classKey, subName, 0, KEY_READ, &subKey) != ERROR_SUCCESS) continue;

            DWORD type = 0;
            DWORD byteLen = 0;
            if (RegQueryValueExW(subKey, L"VulkanDriverName", nullptr, &type, nullptr, &byteLen) == ERROR_SUCCESS &&
                byteLen >= sizeof(wchar_t) && (type == REG_SZ || type == REG_MULTI_SZ)) {
                std::wstring buf(byteLen / sizeof(wchar_t) + 1, L'\0');
                if (RegQueryValueExW(subKey, L"VulkanDriverName", nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()),
                                     &byteLen) == ERROR_SUCCESS) {
                    const size_t wcharCount = byteLen / sizeof(wchar_t);
                    size_t pos = 0;
                    while (pos < wcharCount) {
                        const size_t end = buf.find(L'\0', pos);
                        const size_t len =
                            (end == std::wstring::npos || end > wcharCount) ? (wcharCount - pos) : (end - pos);
                        if (len == 0) {
                            if (type == REG_MULTI_SZ) break;
                            ++pos;
                            continue;
                        }
                        outPaths.push_back(wideToUtf8(std::wstring_view(buf.data() + pos, len)));
                        if (type == REG_SZ) break;
                        pos += len + 1;
                    }
                }
            }
            RegCloseKey(subKey);
        }
        RegCloseKey(classKey);
    }
}

std::vector<std::string> collectWindowsVulkanManifestPaths() {
    std::vector<std::string> paths;
    collectRegistryVulkanDrivers(paths);

    if (const auto addFiles = getProcessEnvVar("VK_ADD_DRIVER_FILES")) {
        for (const auto& entry : splitEnvPathList(*addFiles, ';')) {
            scanAddDriverPath(fs::path(entry), paths);
        }
    }

    if (paths.empty()) {
        if (const auto sysRoot = getProcessEnvVar("SystemRoot")) {
            const fs::path sys32 = fs::path(*sysRoot) / "System32";
            constexpr const char* kFallbackManifests[] = {
                "igvk64.json",       "igvk32.json",   "nv-vk64.json", "nv-vk32.json",
                "amd-vulkan64.json", "amdvlk64.json", "qcvk64.json",
            };
            for (const char* name : kFallbackManifests) {
                std::error_code ec;
                const fs::path candidate = sys32 / name;
                if (fs::is_regular_file(candidate, ec) && !ec) {
                    paths.push_back(candidate.string());
                }
            }
        }
    }
    return paths;
}
#endif

} // namespace

bool hasUserVulkanDriverOverride(const VulkanLoaderEnvOverrides& overrides) {
    return isNonEmpty(overrides.driversSelect) || isNonEmpty(overrides.driversDisable) ||
           isNonEmpty(overrides.driverFiles) || isNonEmpty(overrides.icdFilenames);
}

VulkanLoaderEnvOverrides readProcessVulkanLoaderOverrides() {
    return VulkanLoaderEnvOverrides{
        .driversSelect = getProcessEnvVar("VK_LOADER_DRIVERS_SELECT"),
        .driversDisable = getProcessEnvVar("VK_LOADER_DRIVERS_DISABLE"),
        .driverFiles = getProcessEnvVar("VK_DRIVER_FILES"),
        .icdFilenames = getProcessEnvVar("VK_ICD_FILENAMES"),
    };
}

std::vector<std::string> splitEnvPathList(std::string_view value, char delimiter) {
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= value.size()) {
        const size_t pos = value.find(delimiter, start);
        const size_t len = (pos == std::string_view::npos) ? (value.size() - start) : (pos - start);
        if (len > 0) {
            result.emplace_back(value.substr(start, len));
        }
        if (pos == std::string_view::npos) break;
        start = pos + 1;
    }
    return result;
}

std::optional<VulkanDriverScope> detectPosixVulkanDriverScope(const PosixIcdScanInput& input) {
    if (hasUserVulkanDriverOverride(input.overrides)) {
        return std::nullopt;
    }

    std::vector<fs::path> searchDirs;
    std::unordered_set<std::string> seenDirs;
    auto addDir = [&](const fs::path& dir) {
        const std::string key = dir.lexically_normal().string();
        if (key.empty() || !seenDirs.insert(key).second) return;
        searchDirs.push_back(dir);
    };

    if (isNonEmpty(input.xdgConfigDirs)) {
        for (const auto& base : splitEnvPathList(*input.xdgConfigDirs, ':')) {
            addDir(fs::path(base) / "vulkan" / "icd.d");
        }
    }
    if (isNonEmpty(input.xdgDataDirs)) {
        for (const auto& base : splitEnvPathList(*input.xdgDataDirs, ':')) {
            addDir(fs::path(base) / "vulkan" / "icd.d");
        }
    }
    for (const auto& dir : input.standardIcdDirs) {
        addDir(dir);
    }

    std::vector<std::string> foundManifests;
    for (const auto& dir : searchDirs) {
        scanIcdDirectoryForJsonFiles(dir, foundManifests);
    }
    if (isNonEmpty(input.addDriverFiles)) {
        for (const auto& entry : splitEnvPathList(*input.addDriverFiles, ':')) {
            scanAddDriverPath(fs::path(entry), foundManifests);
        }
    }

    bool hasIntel = false;
    bool hasRadeon = false;
    for (const auto& lowerName : foundManifests) {
        if (isPosixIntelManifest(lowerName)) hasIntel = true;
        if (isPosixRadeonManifest(lowerName)) hasRadeon = true;
    }

    std::string selectValue;
    if (hasIntel) selectValue += "intel*";
    if (hasRadeon) {
        if (!selectValue.empty()) selectValue += ',';
        selectValue += "radeon*";
    }
    if (selectValue.empty()) {
        return std::nullopt;
    }

    return VulkanDriverScope{
        .envVar = "VK_LOADER_DRIVERS_SELECT",
        .value = std::move(selectValue),
    };
}

std::optional<VulkanDriverScope> classifyWindowsVulkanDrivers(const std::vector<std::string>& manifestPaths,
                                                              const VulkanLoaderEnvOverrides& overrides) {
    if (hasUserVulkanDriverOverride(overrides)) {
        return std::nullopt;
    }

    bool hasIntelIgvk = false;
    bool hasIntelIcd = false;
    bool hasAmdVulkan = false;
    bool hasAmdVlk = false;
    bool hasQualcomm = false;
    bool hasNvidia = false;

    for (const auto& rawPath : manifestPaths) {
        const std::string name = extractFileNameLower(rawPath);
        if (!endsWithJson(name)) continue;

        if (name.starts_with("igvk")) {
            hasIntelIgvk = true;
        } else if (name.starts_with("intel_icd") || name.starts_with("intel_hasvk_icd")) {
            hasIntelIcd = true;
        } else if (name.starts_with("nv-vk") || name.starts_with("nvidia")) {
            hasNvidia = true;
        } else if (name.starts_with("amd-vulkan")) {
            hasAmdVulkan = true;
        } else if (name.starts_with("amdvlk")) {
            hasAmdVlk = true;
        } else if (name.starts_with("qcvk")) {
            hasQualcomm = true;
        }
    }

    const bool hasIntel = hasIntelIgvk || hasIntelIcd;
    const bool hasAmd = hasAmdVulkan || hasAmdVlk;

    // Intel integrated + discrete NVIDIA or discrete AMD.
    if (hasIntel && (hasNvidia || hasAmd)) {
        std::string pattern;
        if (hasIntelIgvk) pattern += "igvk*";
        if (hasIntelIcd) {
            if (!pattern.empty()) pattern += ',';
            pattern += "intel*";
        }
        return VulkanDriverScope{
            .envVar = "VK_LOADER_DRIVERS_SELECT",
            .value = std::move(pattern),
        };
    }

    // AMD integrated APU + discrete NVIDIA.
    if (hasAmd && hasNvidia) {
        std::string pattern;
        if (hasAmdVulkan) pattern += "amd-vulkan*";
        if (hasAmdVlk) {
            if (!pattern.empty()) pattern += ',';
            pattern += "amdvlk*";
        }
        return VulkanDriverScope{
            .envVar = "VK_LOADER_DRIVERS_SELECT",
            .value = std::move(pattern),
        };
    }

    // Qualcomm integrated + discrete NVIDIA or AMD.
    if (hasQualcomm && (hasNvidia || hasAmd)) {
        return VulkanDriverScope{
            .envVar = "VK_LOADER_DRIVERS_SELECT",
            .value = "qcvk*",
        };
    }

    return std::nullopt;
}

std::optional<VulkanDriverScope> detectVulkanDriverScope() {
    const auto overrides = readProcessVulkanLoaderOverrides();
    if (hasUserVulkanDriverOverride(overrides)) {
        return std::nullopt;
    }

#if defined(_WIN32)
    return classifyWindowsVulkanDrivers(collectWindowsVulkanManifestPaths(), overrides);
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) ||                     \
    defined(__DragonFly__)
    PosixIcdScanInput input;
    input.overrides = overrides;
    input.xdgDataDirs = getProcessEnvVar("XDG_DATA_DIRS");
    input.xdgConfigDirs = getProcessEnvVar("XDG_CONFIG_DIRS");
    input.addDriverFiles = getProcessEnvVar("VK_ADD_DRIVER_FILES");
    return detectPosixVulkanDriverScope(input);
#else
    return std::nullopt;
#endif
}

std::optional<std::string> getProcessEnvVar(const char* name) {
    if (!name || name[0] == '\0') return std::nullopt;
    const char* val = std::getenv(name);
    if (!val) return std::nullopt;
    return std::string(val);
}

bool setProcessEnvVar(const char* name, const std::string& value) {
    if (!name || name[0] == '\0') return false;
#ifdef _WIN32
    return _putenv_s(name, value.c_str()) == 0;
#else
    return setenv(name, value.c_str(), 1) == 0;
#endif
}

bool unsetProcessEnvVar(const char* name) {
    if (!name || name[0] == '\0') return false;
#ifdef _WIN32
    return _putenv_s(name, "") == 0;
#else
    return unsetenv(name) == 0;
#endif
}

VulkanDriverScopeGuard::VulkanDriverScopeGuard(const VulkanDriverScope& scope) {
    if (scope.envVar.empty() || scope.value.empty()) return;
    previousValue_ = getProcessEnvVar(scope.envVar.c_str());
    if (setProcessEnvVar(scope.envVar.c_str(), scope.value)) {
        envVar_ = scope.envVar;
        active_ = true;
    }
}

VulkanDriverScopeGuard::~VulkanDriverScopeGuard() { restore(); }

VulkanDriverScopeGuard::VulkanDriverScopeGuard(VulkanDriverScopeGuard&& other) noexcept
    : envVar_(std::move(other.envVar_)), previousValue_(std::move(other.previousValue_)),
      active_(std::exchange(other.active_, false)) {}

VulkanDriverScopeGuard& VulkanDriverScopeGuard::operator=(VulkanDriverScopeGuard&& other) noexcept {
    if (this != &other) {
        restore();
        envVar_ = std::move(other.envVar_);
        previousValue_ = std::move(other.previousValue_);
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

void VulkanDriverScopeGuard::restore() {
    if (!active_) return;
    if (previousValue_.has_value()) {
        setProcessEnvVar(envVar_.c_str(), *previousValue_);
    } else {
        unsetProcessEnvVar(envVar_.c_str());
    }
    active_ = false;
}

} // namespace upix::app
