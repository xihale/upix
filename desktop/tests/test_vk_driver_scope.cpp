// Headless unit tests for cross-platform Vulkan driver scoping, user override
// preservation, RAII environment restoration, and unscoped fallback retry
// (no GPU, SDL, or Vulkan runtime needed).
#include "app/vk_driver_scope.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            std::fprintf(stderr, "CHECK failed (%s:%d): %s\n", __FILE__, __LINE__, #expr);                             \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

namespace {

struct TempDir {
    fs::path path;

    TempDir() {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("upix_test_vk_driver_scope_" + std::to_string(now));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void touchFile(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p);
    ofs << "{}";
}

struct EnvVarBackup {
    std::string name;
    std::optional<std::string> prev;

    explicit EnvVarBackup(std::string n) : name(std::move(n)), prev(upix::app::getProcessEnvVar(name.c_str())) {}

    ~EnvVarBackup() {
        if (prev.has_value()) {
            upix::app::setProcessEnvVar(name.c_str(), *prev);
        } else {
            upix::app::unsetProcessEnvVar(name.c_str());
        }
    }
};

} // namespace

int main() {
    using namespace upix::app;

    // 1. Linux ICD discovery across /usr/share/vulkan/icd.d, /etc/vulkan/icd.d,
    //    /usr/local/share/vulkan/icd.d, XDG_DATA_DIRS, XDG_CONFIG_DIRS, and
    //    VK_ADD_DRIVER_FILES for Intel and AMD manifests.
    {
        TempDir tmp;
        const fs::path usrShareIcd = tmp.path / "usr" / "share" / "vulkan" / "icd.d";
        const fs::path etcIcd = tmp.path / "etc" / "vulkan" / "icd.d";
        const fs::path localShareIcd = tmp.path / "usr" / "local" / "share" / "vulkan" / "icd.d";

        // 1a. Intel manifest under /usr/share/vulkan/icd.d alongside NVIDIA dGPU.
        touchFile(usrShareIcd / "intel_icd.x86_64.json");
        touchFile(usrShareIcd / "nvidia_icd.json");
        {
            PosixIcdScanInput in;
            in.standardIcdDirs = {etcIcd, usrShareIcd, localShareIcd};
            const auto scope = detectPosixVulkanDriverScope(in);
            CHECK(scope.has_value());
            CHECK(scope->envVar == "VK_LOADER_DRIVERS_SELECT");
            CHECK(scope->value == "intel*");
        }

        // 1b. AMD RADV manifest under /etc/vulkan/icd.d (with Intel removed).
        fs::remove(usrShareIcd / "intel_icd.x86_64.json");
        touchFile(etcIcd / "radeon_icd.x86_64.json");
        {
            PosixIcdScanInput in;
            in.standardIcdDirs = {etcIcd, usrShareIcd, localShareIcd};
            const auto scope = detectPosixVulkanDriverScope(in);
            CHECK(scope.has_value());
            CHECK(scope->envVar == "VK_LOADER_DRIVERS_SELECT");
            CHECK(scope->value == "radeon*");
        }

        // 1c. Custom XDG_DATA_DIRS (e.g. NixOS/Flatpak) with Intel Haswell/legacy
        //     manifest combined with AMD manifest in /etc/vulkan/icd.d -> deduplicated.
        const fs::path nixData = tmp.path / "nix" / "store" / "mesa-share";
        const fs::path flatpakData = tmp.path / "flatpak" / "share";
        touchFile(nixData / "vulkan" / "icd.d" / "intel_hasvk_icd.x86_64.json");
        touchFile(flatpakData / "vulkan" / "icd.d" / "intel_icd.i686.json");
        {
            PosixIcdScanInput in;
            in.standardIcdDirs = {etcIcd, usrShareIcd, localShareIcd};
            in.xdgDataDirs = nixData.string() + "::" + flatpakData.string() + ":" + (tmp.path / "missing").string();
            const auto scope = detectPosixVulkanDriverScope(in);
            CHECK(scope.has_value());
            CHECK(scope->envVar == "VK_LOADER_DRIVERS_SELECT");
            CHECK(scope->value == "intel*,radeon*");
        }

        // 1d. XDG_CONFIG_DIRS and VK_ADD_DRIVER_FILES (both file and directory).
        const fs::path xdgCfg = tmp.path / "xdg_cfg";
        const fs::path addFile = tmp.path / "extra" / "radeon_icd.json";
        const fs::path addDir = tmp.path / "extra_dir";
        touchFile(xdgCfg / "vulkan" / "icd.d" / "intel_icd.json");
        touchFile(addFile);
        touchFile(addDir / "nvidia_icd.json");
        {
            PosixIcdScanInput in;
            in.standardIcdDirs = {localShareIcd};
            in.xdgConfigDirs = xdgCfg.string();
            in.addDriverFiles = addFile.string() + ":" + addDir.string();
            const auto scope = detectPosixVulkanDriverScope(in);
            CHECK(scope.has_value());
            CHECK(scope->envVar == "VK_LOADER_DRIVERS_SELECT");
            CHECK(scope->value == "intel*,radeon*");
        }

        // 1e. Discrete-only / software-only Linux system -> no scoping.
        {
            const fs::path discreteOnlyDir = tmp.path / "discrete_only";
            touchFile(discreteOnlyDir / "nvidia_icd.json");
            touchFile(discreteOnlyDir / "lvp_icd.x86_64.json");
            PosixIcdScanInput in;
            in.standardIcdDirs = {discreteOnlyDir};
            const auto scope = detectPosixVulkanDriverScope(in);
            CHECK(!scope.has_value());
        }

        // 1f. Symlinked manifest (common on NixOS) is discovered.
        {
            const fs::path targetFile = tmp.path / "store" / "real_radeon.json";
            const fs::path linkDir = tmp.path / "linked_icd";
            touchFile(targetFile);
            fs::create_directories(linkDir);
            std::error_code ec;
            fs::create_symlink(targetFile, linkDir / "radeon_icd.x86_64.json", ec);
            if (!ec) {
                PosixIcdScanInput in;
                in.standardIcdDirs = {linkDir};
                const auto scope = detectPosixVulkanDriverScope(in);
                CHECK(scope.has_value());
                CHECK(scope->value == "radeon*");
            }
        }
    }

    // 2. Windows manifest classification (Intel+NVIDIA, Intel+AMD, AMD+NVIDIA,
    //    Qualcomm+NVIDIA, case-insensitivity, and single/discrete-only systems).
    {
        // Intel iGPU + NVIDIA dGPU.
        const auto intelNv = classifyWindowsVulkanDrivers({
            R"(C:\Windows\System32\DriverStore\FileRepository\iigd_dch.inf\igvk64.json)",
            R"(C:\Windows\System32\DriverStore\FileRepository\nv_dispi.inf\nv-vk64.json)",
        });
        CHECK(intelNv.has_value());
        CHECK(intelNv->envVar == "VK_LOADER_DRIVERS_SELECT");
        CHECK(intelNv->value == "igvk*");

        // Intel iGPU + AMD dGPU.
        const auto intelAmd = classifyWindowsVulkanDrivers({
            R"(C:\Windows\System32\IGVK64.JSON)",
            R"(C:\Windows\System32\amd-vulkan64.json)",
        });
        CHECK(intelAmd.has_value());
        CHECK(intelAmd->envVar == "VK_LOADER_DRIVERS_SELECT");
        CHECK(intelAmd->value == "igvk*");

        // AMD APU + NVIDIA dGPU.
        const auto amdNv = classifyWindowsVulkanDrivers({
            R"(C:\Windows\System32\DriverStore\FileRepository\u040.inf\amd-vulkan64.json)",
            R"(C:\Windows\System32\DriverStore\FileRepository\nv_dispi.inf\NV-VK64.JSON)",
        });
        CHECK(amdNv.has_value());
        CHECK(amdNv->envVar == "VK_LOADER_DRIVERS_SELECT");
        CHECK(amdNv->value == "amd-vulkan*");

        // AMD amdvlk + NVIDIA dGPU.
        const auto amdVlkNv = classifyWindowsVulkanDrivers({
            "C:/Windows/System32/amdvlk64.json",
            "C:/Windows/System32/nv-vk64.json",
        });
        CHECK(amdVlkNv.has_value());
        CHECK(amdVlkNv->value == "amdvlk*");

        // Qualcomm iGPU + NVIDIA dGPU.
        const auto qcNv = classifyWindowsVulkanDrivers({
            R"(C:\Windows\System32\qcvk64.json)",
            R"(C:\Windows\System32\nv-vk64.json)",
        });
        CHECK(qcNv.has_value());
        CHECK(qcNv->value == "qcvk*");

        // Single-GPU and discrete-only Windows systems -> no scoping needed.
        CHECK(!classifyWindowsVulkanDrivers({R"(C:\Windows\System32\igvk64.json)"}).has_value());
        CHECK(!classifyWindowsVulkanDrivers({R"(C:\Windows\System32\nv-vk64.json)"}).has_value());
        CHECK(!classifyWindowsVulkanDrivers({R"(C:\Windows\System32\amd-vulkan64.json)"}).has_value());
        CHECK(!classifyWindowsVulkanDrivers({}).has_value());
    }

    // 3. User environment override preservation (VK_LOADER_DRIVERS_SELECT,
    //    VK_LOADER_DRIVERS_DISABLE, VK_DRIVER_FILES, VK_ICD_FILENAMES).
    {
        CHECK(!hasUserVulkanDriverOverride({}));
        CHECK(!hasUserVulkanDriverOverride({.driversSelect = ""}));
        CHECK(hasUserVulkanDriverOverride({.driversSelect = "nvidia*"}));
        CHECK(hasUserVulkanDriverOverride({.driversDisable = "intel*"}));
        CHECK(hasUserVulkanDriverOverride({.driverFiles = "/custom/icd.json"}));
        CHECK(hasUserVulkanDriverOverride({.icdFilenames = "/legacy/icd.json"}));

        TempDir tmp;
        const fs::path icdDir = tmp.path / "icd.d";
        touchFile(icdDir / "intel_icd.x86_64.json");

        PosixIcdScanInput linuxWithSelect;
        linuxWithSelect.standardIcdDirs = {icdDir};
        linuxWithSelect.overrides.driversSelect = "nvidia*";
        CHECK(!detectPosixVulkanDriverScope(linuxWithSelect).has_value());

        PosixIcdScanInput linuxWithDisable;
        linuxWithDisable.standardIcdDirs = {icdDir};
        linuxWithDisable.overrides.driversDisable = "radeon*";
        CHECK(!detectPosixVulkanDriverScope(linuxWithDisable).has_value());

        PosixIcdScanInput linuxWithDriverFiles;
        linuxWithDriverFiles.standardIcdDirs = {icdDir};
        linuxWithDriverFiles.overrides.driverFiles = "/custom/icd.json";
        CHECK(!detectPosixVulkanDriverScope(linuxWithDriverFiles).has_value());

        const std::vector<std::string> winHybrid = {
            R"(C:\Windows\System32\igvk64.json)",
            R"(C:\Windows\System32\nv-vk64.json)",
        };
        CHECK(!classifyWindowsVulkanDrivers(winHybrid, {.driversSelect = "nv-vk*"}).has_value());
        CHECK(!classifyWindowsVulkanDrivers(winHybrid, {.driversDisable = "igvk*"}).has_value());
        CHECK(!classifyWindowsVulkanDrivers(winHybrid, {.driverFiles = R"(C:\custom\icd.json)"}).has_value());
    }

    // 4. RAII environment restoration (previously unset, previously set,
    //    explicit restore, and move semantics).
    {
        constexpr const char* kTestVar = "UPIX_TEST_VK_LOADER_DRIVERS_SELECT";
        EnvVarBackup backup(kTestVar);
        unsetProcessEnvVar(kTestVar);
        CHECK(!getProcessEnvVar(kTestVar).has_value());

        // 4a. Unset -> scoped -> unset on destruction.
        {
            VulkanDriverScopeGuard guard({kTestVar, "intel*,radeon*"});
            CHECK(guard.active());
            CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("intel*,radeon*"));
        }
        CHECK(!getProcessEnvVar(kTestVar).has_value());

        // 4b. Pre-existing value -> overwritten -> exact value restored.
        setProcessEnvVar(kTestVar, "custom_driver*");
        {
            VulkanDriverScopeGuard guard({kTestVar, "igvk*"});
            CHECK(guard.active());
            CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("igvk*"));
            guard.restore();
            CHECK(!guard.active());
            CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("custom_driver*"));
        }
        CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("custom_driver*"));

        // 4c. Move transfers ownership without premature restoration.
        unsetProcessEnvVar(kTestVar);
        {
            VulkanDriverScopeGuard guard1({kTestVar, "radeon*"});
            VulkanDriverScopeGuard guard2(std::move(guard1));
            CHECK(!guard1.active());
            CHECK(guard2.active());
            CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("radeon*"));
        }
        CHECK(!getProcessEnvVar(kTestVar).has_value());
    }

    // 5. Fallback orchestration on scoped success, empty physical device failure,
    //    WSI surface failure, total failure, and unscoped direct path.
    {
        constexpr const char* kTestVar = "UPIX_TEST_VK_LOADER_DRIVERS_SELECT";
        EnvVarBackup backup(kTestVar);
        unsetProcessEnvVar(kTestVar);

        const VulkanDriverScope scope{kTestVar, "intel*"};

        // 5a. Scoped attempt succeeds: single attempt, no cleanup, env restored.
        {
            int attempts = 0;
            int cleanups = 0;
            bool usedFallback = true;
            const bool ok = runWithVulkanDriverScopeFallback(
                scope,
                [&](bool isScoped) {
                    ++attempts;
                    CHECK(isScoped);
                    CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("intel*"));
                    return true;
                },
                [&]() { ++cleanups; }, &usedFallback);
            CHECK(ok);
            CHECK(attempts == 1);
            CHECK(cleanups == 0);
            CHECK(!usedFallback);
            CHECK(!getProcessEnvVar(kTestVar).has_value());
        }

        // 5b. Scoped attempt fails (e.g., 0 physical devices or WSI unsupported):
        //     cleans up partial handles, restores env, and succeeds on unscoped retry.
        {
            int attempts = 0;
            int cleanups = 0;
            bool partialHandleAlive = false;
            bool usedFallback = false;
            const bool ok = runWithVulkanDriverScopeFallback(
                scope,
                [&](bool isScoped) {
                    ++attempts;
                    if (isScoped) {
                        CHECK(getProcessEnvVar(kTestVar) == std::optional<std::string>("intel*"));
                        partialHandleAlive = true; // e.g., VkInstance created before WSI failed
                        return false;
                    }
                    // Unscoped retry must observe cleaned handles and restored env.
                    CHECK(!partialHandleAlive);
                    CHECK(!getProcessEnvVar(kTestVar).has_value());
                    return true;
                },
                [&]() {
                    ++cleanups;
                    partialHandleAlive = false;
                },
                &usedFallback);
            CHECK(ok);
            CHECK(attempts == 2);
            CHECK(cleanups == 1);
            CHECK(usedFallback);
            CHECK(!getProcessEnvVar(kTestVar).has_value());
        }

        // 5c. Both scoped and unscoped attempts fail: cleans up both and restores env.
        {
            int attempts = 0;
            int cleanups = 0;
            bool usedFallback = false;
            const bool ok = runWithVulkanDriverScopeFallback(
                scope,
                [&](bool /*isScoped*/) {
                    ++attempts;
                    return false;
                },
                [&]() { ++cleanups; }, &usedFallback);
            CHECK(!ok);
            CHECK(attempts == 2);
            CHECK(cleanups == 2);
            CHECK(usedFallback);
            CHECK(!getProcessEnvVar(kTestVar).has_value());
        }

        // 5d. No scope selected (e.g., user override active): single unscoped attempt.
        {
            int attempts = 0;
            int cleanups = 0;
            bool usedFallback = true;
            const bool ok = runWithVulkanDriverScopeFallback(
                std::nullopt,
                [&](bool isScoped) {
                    ++attempts;
                    CHECK(!isScoped);
                    CHECK(!getProcessEnvVar(kTestVar).has_value());
                    return true;
                },
                [&]() { ++cleanups; }, &usedFallback);
            CHECK(ok);
            CHECK(attempts == 1);
            CHECK(cleanups == 0);
            CHECK(!usedFallback);
        }
    }

    std::printf("test_vk_driver_scope: PASS\n");
    return 0;
}
