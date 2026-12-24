#pragma once

#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace upix::gui {

struct DiagnosticDeviceInfo {
    int device_index = -1;
    std::string name;
    std::size_t memory_mb = 0;
};

struct DiagnosticInfo {
    std::string version;
    bool gpu = true;
    int gpu_id = -1;
    std::vector<DiagnosticDeviceInfo> gpu_devices;
    int tile_size = 0;
    std::string models_dir;
    std::string logs_dir;
};

inline std::string_view osPlatformSummary() noexcept {
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "Windows (arm64)";
#elif defined(_M_X64) || defined(__x86_64__)
    return "Windows (x86_64)";
#else
    return "Windows";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "macOS (arm64)";
#elif defined(__x86_64__)
    return "macOS (x86_64)";
#else
    return "macOS";
#endif
#elif defined(__ANDROID__)
    return "Android";
#elif defined(__linux__)
#if defined(__aarch64__)
    return "Linux (arm64)";
#elif defined(__x86_64__)
    return "Linux (x86_64)";
#else
    return "Linux";
#endif
#else
    return "Unknown";
#endif
}

inline std::string formatDiagnosticReport(const DiagnosticInfo& info,
                                          const std::vector<std::string>& logLines) {
    std::string out;
    out.reserve(512 + logLines.size() * 96);

    const std::string_view ver = info.version.empty() ? std::string_view("0.2.0")
                                                      : std::string_view(info.version);
    out += "Upix Diagnostic Report\n";
    out += "======================\n";
    out += std::format("Version: {}\n", ver);
    out += std::format("OS: {}\n", osPlatformSummary());

    if (info.gpu) {
        if (info.gpu_id < 0) {
            out += "Compute Device: GPU (Vulkan, Auto)\n";
        } else {
            std::string selectedName;
            for (const auto& d : info.gpu_devices) {
                if (d.device_index == info.gpu_id) {
                    selectedName = d.name;
                    break;
                }
            }
            if (!selectedName.empty()) {
                out += std::format("Compute Device: GPU (Vulkan, {}: {})\n", info.gpu_id, selectedName);
            } else {
                out += std::format("Compute Device: GPU (Vulkan, index {})\n", info.gpu_id);
            }
        }
    } else {
        out += "Compute Device: CPU\n";
    }

    out += "GPU Devices:\n";
    if (info.gpu_devices.empty()) {
        out += "  - None detected\n";
    } else {
        for (const auto& d : info.gpu_devices) {
            if (d.memory_mb > 0) {
                out += std::format("  - [{}] {} ({} MB)\n", d.device_index, d.name, d.memory_mb);
            } else {
                out += std::format("  - [{}] {}\n", d.device_index, d.name);
            }
        }
    }

    if (info.tile_size <= 0) {
        out += "Tile Size: Auto\n";
    } else {
        out += std::format("Tile Size: {}\n", info.tile_size);
    }

    out += std::format("Models Directory: {}\n",
                       info.models_dir.empty() ? std::string_view("(unset)")
                                               : std::string_view(info.models_dir));
    out += std::format("Logs Directory: {}\n",
                       info.logs_dir.empty() ? std::string_view("(unset)")
                                             : std::string_view(info.logs_dir));

    out += std::format("\nRecent Logs ({} lines):\n", logLines.size());
    if (logLines.empty()) {
        out += "(no log entries yet)\n";
    } else {
        for (const auto& line : logLines) {
            out += line;
            out.push_back('\n');
        }
    }
    return out;
}

} // namespace upix::gui
