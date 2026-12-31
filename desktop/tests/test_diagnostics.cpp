#include "diagnostics.hpp"
#include "utils/logger.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "CHECK failed (%s:%d): %s\n", __FILE__, __LINE__,  \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace fs = std::filesystem;

namespace {

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    CHECK(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

fs::path makeTempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() / ("upix_test_diag_" + std::to_string(stamp));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CHECK(!ec);
    return dir;
}

void testSgrStripping() {
    CHECK(upix::Logger::strip_sgr("plain text") == "plain text");
    CHECK(upix::Logger::strip_sgr("\033[31mERROR\033[0m: fail") == "ERROR: fail");
    CHECK(upix::Logger::strip_sgr("\033[1;33mWARN\033[0m \033[36m[Tag]\033[0m") == "WARN [Tag]");
    CHECK(upix::Logger::strip_sgr("prefix\033[32m") == "prefix");
    // Unterminated CSI sequence is preserved literally rather than reading out of bounds.
    CHECK(upix::Logger::strip_sgr("abc\033[31") == "abc\033[31");
}

void testRingBufferWrapAround() {
    auto& logger = upix::Logger::instance();
    logger.set_log_file({});
    logger.set_ring_capacity(upix::Logger::kDefaultRingCapacity);
    logger.clear_recent_lines();

    const std::uint64_t seq0 = logger.recent_lines_seq();
    CHECK(logger.recent_lines().empty());

    // Write more than 512 lines and verify FIFO wrap-around.
    constexpr int kTotal = 540;
    for (int i = 0; i < kTotal; ++i) {
        logger.info("RingTest", "entry-{}", i);
    }

    const auto lines = logger.recent_lines();
    CHECK(lines.size() == upix::Logger::kDefaultRingCapacity);
    CHECK(logger.recent_lines_seq() == seq0 + static_cast<std::uint64_t>(kTotal));
    // Oldest retained entry should be entry-(540 - 512) = entry-28.
    CHECK(lines.front().find("entry-28") != std::string::npos);
    CHECK(lines.back().find("entry-539") != std::string::npos);
    // Ring-buffer lines must never contain ANSI escape codes.
    for (const auto& line : lines) {
        CHECK(line.find('\033') == std::string::npos);
    }
}

void testRotatingFileSinkAndSgrCleaning(const fs::path& tempDir) {
    auto& logger = upix::Logger::instance();
    logger.clear_recent_lines();

    const fs::path logPath = tempDir / "logs" / "desktop.log";
    fs::path backupPath = logPath;
    backupPath += ".1";
    fs::path secondBackupPath = logPath;
    secondBackupPath += ".2";

    // Small 256-byte cap so a handful of log lines force multiple rotations.
    CHECK(logger.set_log_file(logPath, 256));

    // Embedded SGR sequences in tag and message must be stripped from ring buffer and file.
    logger.error("\033[36mVulkan\033[0m", "\033[31mVkResult = -2\033[0m");

    const auto afterFirst = logger.recent_lines();
    CHECK(afterFirst.size() == 1);
    CHECK(afterFirst[0].find('\033') == std::string::npos);
    CHECK(afterFirst[0].find("[Vulkan] [ERROR] VkResult = -2") != std::string::npos);

    for (int i = 0; i < 20; ++i) {
        logger.info("Rotate", "payload-line-{:02d}-abcdefghijklmnopqrstuvwxyz", i);
    }

    // Close file sink to flush cleanly before reading.
    CHECK(logger.set_log_file({}));

    CHECK(fs::exists(logPath));
    CHECK(fs::exists(backupPath));
    CHECK(!fs::exists(secondBackupPath));

    const std::string activeContent = readFile(logPath);
    const std::string backupContent = readFile(backupPath);
    CHECK(!activeContent.empty());
    CHECK(!backupContent.empty());
    CHECK(activeContent.find('\033') == std::string::npos);
    CHECK(backupContent.find('\033') == std::string::npos);
    CHECK(activeContent.find("payload-line-19") != std::string::npos);
    CHECK(activeContent.size() <= 256);
    CHECK(backupContent.size() <= 256);
}

void testUnwritableLogPathResilience(const fs::path& tempDir) {
    auto& logger = upix::Logger::instance();
    logger.clear_recent_lines();

    // Create a regular file and attempt to use it as a parent directory.
    const fs::path blocker = tempDir / "not_a_dir";
    {
        std::ofstream out(blocker, std::ios::binary | std::ios::trunc);
        out << "block";
    }
    const fs::path badPath = blocker / "desktop.log";

    CHECK(!logger.set_log_file(badPath));
    logger.warning("Diag", "still captured in ring buffer");

    const auto lines = logger.recent_lines();
    CHECK(lines.size() == 1);
    CHECK(lines[0].find("[Diag] [WARN] still captured in ring buffer") != std::string::npos);
}

void testDiagnosticReportFormatting() {
    upix::gui::DiagnosticInfo info;
    info.version = "0.2.0";
    info.gpu = true;
    info.gpu_id = 0;
    info.gpu_devices = {
        {0, "NVIDIA GeForce RTX 4070", 12288},
        {1, "Intel UHD Graphics", 0},
    };
    info.tile_size = 256;
    info.models_dir = "/home/user/.local/share/upix/models";
    info.logs_dir = "/home/user/.config/upix/logs";

    const std::vector<std::string> logs = {
        "[2026-12-24 14:22:01.104] [Vulkan] [INFO] Selected GPU 0: NVIDIA GeForce RTX 4070",
        "[2026-12-24 14:22:14.021] [Vulkan] [ERROR] Out of device memory",
    };

    const std::string report = upix::gui::formatDiagnosticReport(info, logs);
    CHECK(report.find("Version: 0.2.0") != std::string::npos);
    CHECK(report.find("OS: ") != std::string::npos);
    CHECK(report.find("Compute Device: GPU (Vulkan, 0: NVIDIA GeForce RTX 4070)") != std::string::npos);
    CHECK(report.find("[0] NVIDIA GeForce RTX 4070 (12288 MB)") != std::string::npos);
    CHECK(report.find("[1] Intel UHD Graphics") != std::string::npos);
    CHECK(report.find("Tile Size: 256") != std::string::npos);
    CHECK(report.find("Bit Depth: Auto") != std::string::npos);
    CHECK(report.find("Models Directory: /home/user/.local/share/upix/models") != std::string::npos);
    CHECK(report.find("Logs Directory: /home/user/.config/upix/logs") != std::string::npos);
    CHECK(report.find("Recent Logs (2 lines):") != std::string::npos);
    CHECK(report.find("Out of device memory") != std::string::npos);

    // Auto Multi-GPU + 16-bit depth formatting.
    upix::gui::DiagnosticInfo autoMultiInfo = info;
    autoMultiInfo.gpu_id = -1;
    autoMultiInfo.auto_multi_gpu = true;
    autoMultiInfo.bit_depth = upix::BitDepth::Bit16;
    const std::string autoMultiReport = upix::gui::formatDiagnosticReport(autoMultiInfo, {});
    CHECK(autoMultiReport.find("Compute Device: GPU (Vulkan, Auto Multi-GPU)") != std::string::npos);
    CHECK(autoMultiReport.find("Bit Depth: 16-bit") != std::string::npos);

    // Explicit Multi-GPU device indices + 8-bit depth formatting.
    upix::gui::DiagnosticInfo explicitMultiInfo = info;
    explicitMultiInfo.gpu_id = -1;
    explicitMultiInfo.auto_multi_gpu = false;
    explicitMultiInfo.gpu_ids = {0, 1};
    explicitMultiInfo.bit_depth = upix::BitDepth::Bit8;
    const std::string explicitMultiReport = upix::gui::formatDiagnosticReport(explicitMultiInfo, {});
    CHECK(explicitMultiReport.find(
              "Compute Device: GPU (Vulkan, Multi-GPU [2]: 0: NVIDIA GeForce RTX 4070, 1: Intel UHD Graphics)") !=
          std::string::npos);
    CHECK(explicitMultiReport.find("Bit Depth: 8-bit") != std::string::npos);

    // Empty logs + CPU mode + Auto tile size + no GPUs must still output system details.
    upix::gui::DiagnosticInfo emptyInfo;
    emptyInfo.version = "";
    emptyInfo.gpu = false;
    emptyInfo.tile_size = 0;
    const std::string emptyReport = upix::gui::formatDiagnosticReport(emptyInfo, {});
    CHECK(emptyReport.find("Version: 0.2.0") != std::string::npos);
    CHECK(emptyReport.find("Compute Device: CPU") != std::string::npos);
    CHECK(emptyReport.find("None detected") != std::string::npos);
    CHECK(emptyReport.find("Tile Size: Auto") != std::string::npos);
    CHECK(emptyReport.find("Recent Logs (0 lines):") != std::string::npos);
    CHECK(emptyReport.find("(no log entries yet)") != std::string::npos);

    // GPU mode before deferred enumeration runs must report "Not probed yet".
    upix::gui::DiagnosticInfo deferredGpuInfo;
    deferredGpuInfo.version = "0.2.0";
    deferredGpuInfo.gpu = true;
    deferredGpuInfo.gpu_devices_probed = false;
    const std::string deferredReport = upix::gui::formatDiagnosticReport(deferredGpuInfo, {});
    CHECK(deferredReport.find("Compute Device: GPU (Vulkan, Auto)") != std::string::npos);
    CHECK(deferredReport.find("Not probed yet") != std::string::npos);
    CHECK(deferredReport.find("None detected") == std::string::npos);
}

} // namespace

int main() {
    const fs::path tempDir = makeTempDir();
    testSgrStripping();
    testRingBufferWrapAround();
    testRotatingFileSinkAndSgrCleaning(tempDir);
    testUnwritableLogPathResilience(tempDir);
    testDiagnosticReportFormatting();

    std::error_code ec;
    fs::remove_all(tempDir, ec);
    std::puts("test_diagnostics: PASS");
    return 0;
}
