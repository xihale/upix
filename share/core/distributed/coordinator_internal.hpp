#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

namespace upix::detail {

// Raw upscaled pixels are a transient buffer (encoded to jpg/png before
// transport), so they may exceed MAX_NETWORK_PAYLOAD (utils/network.hpp).
// Bound PC memory instead.
inline constexpr uint64_t MAX_RAW_OUTPUT_BYTES = 512ULL * 1024 * 1024;

// Idle timeout between frames of a persistent phone session: submit N+1
// only leaves the phone after output N has been written to SAF and the
// checkpoint saved, so the gap must tolerate file IO, not just framing.
inline constexpr int SESSION_FRAME_TIMEOUT_MS = 60 * 1000;

// Deadline for the whole pre-session phase of an accepted connection: waiting
// for the first frame, the ECDH handshake, and the pairing request. Accepted
// sockets carry no timeout of their own, so without this a peer that connects
// and never writes pins a handler thread in a blocking recv() forever — the
// accept loop would spawn threads without bound, and stop() (which joins the
// handlers) would never return. Ten seconds is far beyond any legitimate
// exchange on a LAN; the session then installs its own longer timeouts.
inline constexpr int HANDSHAKE_TIMEOUT_MS = 10 * 1000;

// While a task runs on its worker thread, the connection handler polls for
// new frames with this receive timeout instead of blocking for the full
// session timeout — a MSG_TASK_CANCEL (or a dead peer, or a stop() request)
// is then noticed within one tick, and the io lock is released between
// polls so the worker's progress/response sends can interleave.
inline constexpr int TASK_FRAME_POLL_MS = 200;

// Human-readable byte count for logs: "6.66 MB", "512.0 KB", "723 bytes".
inline std::string format_bytes(uint64_t bytes) {
    constexpr uint64_t KB = 1024;
    constexpr uint64_t MB = 1024 * KB;
    constexpr uint64_t GB = 1024 * MB;
    const double b = static_cast<double>(bytes);
    if (bytes >= GB) {
        return std::format("{:.2f} GB", b / static_cast<double>(GB));
    }
    if (bytes >= MB) {
        return std::format("{:.2f} MB", b / static_cast<double>(MB));
    }
    if (bytes >= KB) {
        return std::format("{:.1f} KB", b / static_cast<double>(KB));
    }
    return std::format("{} bytes", bytes);
}

// Human-readable duration for logs: "340 ms" or "3.21 s".
inline std::string format_seconds(double s) {
    if (s < 1.0) {
        return std::format("{:.0f} ms", s * 1000.0);
    }
    return std::format("{:.2f} s", s);
}

// Wire structs carry fixed-width char[] fields that the peer controls and that
// are NOT guaranteed NUL-terminated. Constructing std::string straight from the
// array scans past the field — and, for a trailing field, past the struct
// itself (a stack over-read whose bytes can then be echoed back to the peer).
// Copy with an explicit bound instead; the serve daemon uses the same rule.
inline std::string bounded_string(const char* src, size_t capacity) {
    return {src, ::strnlen(src, capacity)};  // POSIX: not in std:: on glibc
}

// Replace `path` with exactly `size` bytes from `data`. Callers stage into a
// temp path and rename, so a short write can never masquerade as a complete
// file. Returns false on open/write/close failure.
inline bool write_file(const std::filesystem::path& path, const uint8_t* data,
                       size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(data),
              static_cast<std::streamsize>(size));
    out.close();
    return static_cast<bool>(out);
}

// Must stay in sync with Coordinator::kMaxInflightTasks (checked via
// static_assert in coordinator_session.cpp).
inline constexpr size_t kCoordinatorMaxInflightTasks = 3;
inline constexpr size_t kCoordinatorInferenceHeadroom = 1;

// Per-worker codec thread budget for Coordinator session workers
// (kMaxInflightTasks inflight task workers + 1 ahead-decode prefetch worker).
struct CoordinatorCodecThreadBudgets {
    size_t worker_slots = kCoordinatorMaxInflightTasks + 1;
    size_t inference_headroom = kCoordinatorInferenceHeadroom;
    int worker_codec_threads = 1;
};

// Pure deterministic CPU thread partitioning for Coordinator worker threads:
// reserves `inference_headroom` threads for active inference under
// engine_mutex_ and divides remaining host threads across
// `max_inflight_tasks + 1` worker slots with a floor of 1 thread per worker.
inline auto plan_coordinator_codec_thread_budgets(
    unsigned int hw_threads, size_t max_inflight_tasks = kCoordinatorMaxInflightTasks,
    size_t inference_headroom = kCoordinatorInferenceHeadroom) noexcept -> CoordinatorCodecThreadBudgets {
    CoordinatorCodecThreadBudgets plan;
    plan.worker_slots = std::max(size_t{1}, max_inflight_tasks + size_t{1});
    plan.inference_headroom = inference_headroom;

    const size_t total_hw = static_cast<size_t>(hw_threads);
    const size_t available = total_hw > inference_headroom ? (total_hw - inference_headroom) : size_t{0};
    const size_t per_worker = std::max(size_t{1}, available / plan.worker_slots);
    plan.worker_codec_threads = static_cast<int>(per_worker);
    return plan;
}

} // namespace upix::detail
