// Shared CLI helpers — see common.hpp for the interface.
#include "common.hpp"
#include "utils/platform.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <print>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <cstdio>
#include <cerrno>
#include <csignal>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#include <iostream>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "qrcodegen.hpp"

#include "args.hpp"
#include "utils/logger.hpp"
#include "utils/network.hpp"
#ifndef _WIN32
#include "utils/wake_signal.hpp"
#endif
#include "core/config.hpp"
#include "core/distributed/identity.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"  // ProcessingProgress

// ── Global run-state ────────────────────────────────────────────────────────
std::atomic<bool> g_running{true};
std::atomic<bool> g_cancel_requested{false};

// ── Signal handlers ─────────────────────────────────────────────────────────
namespace {

#ifndef _WIN32
static_assert(std::atomic<int>::is_always_lock_free,
              "signal_handler requires lock-free atomic<int> for self-pipe fd");
std::atomic<int> g_signal_pipe_write_fd{-1};
#endif

class CliCancelSignalRelay {
public:
    static auto instance() -> CliCancelSignalRelay& {
        static CliCancelSignalRelay relay;
        return relay;
    }

    void ensure_started() {
        std::call_once(init_once_, [this]() { start_impl(); });
        if (g_cancel_requested.load(std::memory_order_acquire)) {
            stop_source_.request_stop();
        }
    }

    auto stop_token() -> std::stop_token {
        ensure_started();
        return stop_source_.get_token();
    }

    void request_stop() {
        stop_source_.request_stop();
    }

    ~CliCancelSignalRelay() {
#ifdef _WIN32
        if (console_handler_installed_) {
            ::SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
        }
#else
        const int wfd = g_signal_pipe_write_fd.exchange(-1, std::memory_order_acq_rel);
        if (wfd >= 0) {
            const uint8_t b = 0;
            const ssize_t ignored = ::write(wfd, &b, 1);
            (void)ignored;
            ::close(wfd);
        }
        if (relay_thread_.joinable()) {
            relay_thread_.join();
        }
        if (pipe_read_fd_ >= 0) {
            ::close(pipe_read_fd_);
            pipe_read_fd_ = -1;
        }
#endif
    }

private:
    CliCancelSignalRelay() = default;

#ifdef _WIN32
    static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
        switch (ctrl_type) {
            case CTRL_C_EVENT:
            case CTRL_BREAK_EVENT:
            case CTRL_CLOSE_EVENT:
                g_running.store(false, std::memory_order_relaxed);
                g_cancel_requested.store(true, std::memory_order_release);
                instance().request_stop();
                return TRUE;
            default:
                return FALSE;
        }
    }
#endif

    void start_impl() {
#ifdef _WIN32
        if (::SetConsoleCtrlHandler(console_ctrl_handler, TRUE)) {
            console_handler_installed_ = true;
            stop_source_ = std::stop_source{};
        }
#else
        int fds[2]{-1, -1};
        if (::pipe(fds) != 0) {
            return;
        }
        (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        const int flags = ::fcntl(fds[1], F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
        }
        stop_source_ = std::stop_source{};
        pipe_read_fd_ = fds[0];
        g_signal_pipe_write_fd.store(fds[1], std::memory_order_release);
        relay_thread_ = std::jthread([this]() {
            uint8_t byte = 0;
            while (true) {
                const ssize_t n = ::read(pipe_read_fd_, &byte, 1);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0 || byte == 0) {
                    break;
                }
                stop_source_.request_stop();
            }
        });
#endif
    }

    std::once_flag init_once_;
    std::stop_source stop_source_{std::nostopstate};
#ifdef _WIN32
    bool console_handler_installed_ = false;
#else
    int pipe_read_fd_ = -1;
    std::jthread relay_thread_;
#endif
};

}  // namespace

void signal_handler(int) {
    g_running.store(false, std::memory_order_relaxed);
    g_cancel_requested.store(true, std::memory_order_release);
#ifndef _WIN32
    const int saved_errno = errno;
    const int fd = g_signal_pipe_write_fd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        const uint8_t b = 1;
        const ssize_t ignored = ::write(fd, &b, 1);
        (void)ignored;
    }
    errno = saved_errno;
#endif
}

void install_cli_signal_handlers() {
    CliCancelSignalRelay::instance().ensure_started();
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
}

auto cli_cancel_stop_token() -> std::stop_token {
    return CliCancelSignalRelay::instance().stop_token();
}

auto resolve_processing_config(const args::Process& a) -> std::expected<EffectiveProcessingConfig, std::string> {
    EffectiveProcessingConfig effective;
    auto& config = effective.config;
    bool loaded = false;
    if (!a.config_file.empty()) {
        auto result = upix::ProcessingConfig::load(a.config_file);
        if (!result) {
            return std::unexpected(result.error());
        }
        config = std::move(*result);
        loaded = true;
        LOG_INFO("Config", "Loaded config from {}", a.config_file);
    }
    if (a.tile_size_explicit) {
        config.tile_size = a.tile_size;
        // A fixed CLI size overrides file-enabled auto sizing; supplying both
        // CLI options retains the existing --auto-tile behavior.
        config.auto_tile_size = false;
    }
    if (a.tile_overlap_explicit) config.tile_overlap = a.tile_overlap;
    if (a.batch_size_explicit) config.batch_size = a.batch_size;
    if (a.auto_tile_explicit) config.auto_tile_size = a.auto_tile;
    if (a.min_tile_explicit) config.min_tile_size = a.min_tile;
    if (a.max_tile_explicit) config.max_tile_size = a.max_tile;
    if (a.gpu_id_explicit) {
        if (!a.gpu_id_spec.empty()) {
            if (auto parsed = upix::parse_gpu_id_spec(a.gpu_id_spec)) {
                config.gpu_id = parsed->gpu_id;
                config.gpu_ids = std::move(parsed->gpu_ids);
                config.auto_multi_gpu = parsed->auto_multi_gpu;
            }
        } else if (a.gpu_auto_all) {
            config.gpu_id = -1;
            config.gpu_ids.clear();
            config.auto_multi_gpu = true;
        } else if (!a.gpu_ids.empty()) {
            config.gpu_ids = a.gpu_ids;
            config.gpu_id = a.gpu_ids.front();
            config.auto_multi_gpu = false;
        } else {
            config.gpu_id = a.gpu_id;
            config.gpu_ids.clear();
            config.auto_multi_gpu = false;
        }
    }
    if (a.output_quality >= 0) config.output_quality = a.output_quality;
    if (!a.output_format.empty()) {
        config.output_format = upix::normalize_output_format(a.output_format);
    }
    if (a.bit_depth_explicit || !a.bit_depth.empty()) {
        if (auto parsed = upix::parse_bit_depth(a.bit_depth)) {
            config.bit_depth = *parsed;
            config.encoder.bit_depth = *parsed;
        }
    }
    if (a.filename_template_explicit || !a.filename_template.empty()) {
        config.filename_template = a.filename_template;
    }
    if (a.skip_existing) {
        config.overwrite_policy = upix::OverwritePolicy::Skip;
    } else if (a.overwrite_policy_explicit || !a.overwrite_policy.empty()) {
        if (auto parsed = upix::parse_overwrite_policy(a.overwrite_policy)) {
            config.overwrite_policy = *parsed;
        }
    }
    if (a.output_scale_explicit) {
        config.output_scale = a.output_scale;
        config.output_width = 0;
        config.output_height = 0;
    } else if (a.output_width_explicit || a.output_height_explicit) {
        config.output_scale = 0.0;
        if (a.output_width_explicit) config.output_width = a.output_width;
        if (a.output_height_explicit) config.output_height = a.output_height;
    }
    if (a.resize_filter_explicit) config.resize_filter = a.resize_filter;
    if (a.png_level_explicit) config.encoder.png_level = a.png_level;
    if (a.jpeg_subsampling_explicit) config.encoder.jpeg_subsampling = a.jpeg_subsampling;
    if (a.webp_method_explicit) config.encoder.webp_method = a.webp_method;
    if (a.webp_lossless_explicit) config.encoder.webp_lossless = a.webp_lossless;
    if (a.avif_speed_explicit) config.encoder.avif_speed = a.avif_speed;
    if (a.avif_subsampling_explicit) config.encoder.avif_subsampling = a.avif_subsampling;
    if (a.avif_threads_explicit) config.encoder.avif_threads = a.avif_threads;
    if (a.tta_mode_explicit) config.tta_mode = a.tta_mode;
    if (a.double_upscale_explicit) config.double_upscale = a.double_upscale;
    effective.recommend_tile_size = !loaded && !a.tile_size_explicit &&
                                    !config.auto_tile_size;
    return effective;
}

// ── Defaults ────────────────────────────────────────────────────────────────
// Models directory resolution: `--models-dir` flag (bound by cli_app.cpp) >
// $UPIX_MODELS_DIR > the per-user store $XDG_DATA_HOME/upix/models
// (~/.local/share/upix/models by default). A fixed user-level location,
// so the CLI finds its models from any cwd and never scatters a ./models
// directory into whatever folder it was launched from.



// ── Machine-readable output ─────────────────────────────────────────────────
namespace {
std::atomic<bool> g_machine_output{false};
}  // namespace

auto machine_output_enabled() -> bool {
    return g_machine_output.load(std::memory_order_relaxed);
}

void enable_machine_output() {
    if (g_machine_output.exchange(true, std::memory_order_relaxed)) return;
    // stdout now carries events; logs would corrupt the stream.
    upix::Logger::instance().set_output_stderr(true);
}

auto json_escape(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size() + 8);
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out += std::format("\\u{:04x}", c);
                } else {
                    out += c;
                }
        }
    }
    return out;
}

JsonObjectWriter::JsonObjectWriter() : buf_("{") {}

void JsonObjectWriter::append_key(std::string_view key) {
    if (!first_) {
        buf_.push_back(',');
    }
    first_ = false;
    buf_.push_back('"');
    buf_ += json_escape(key);
    buf_ += "\":";
}

auto JsonObjectWriter::field(std::string_view key, std::string_view value) -> JsonObjectWriter& {
    append_key(key);
    buf_.push_back('"');
    buf_ += json_escape(value);
    buf_.push_back('"');
    return *this;
}

auto JsonObjectWriter::field(std::string_view key, const char* value) -> JsonObjectWriter& {
    return field(key, value != nullptr ? std::string_view(value) : std::string_view{});
}

auto JsonObjectWriter::field(std::string_view key, bool value) -> JsonObjectWriter& {
    append_key(key);
    buf_ += value ? "true" : "false";
    return *this;
}

auto JsonObjectWriter::field(std::string_view key, int value) -> JsonObjectWriter& {
    append_key(key);
    buf_ += std::to_string(value);
    return *this;
}

auto JsonObjectWriter::field(std::string_view key, long long value) -> JsonObjectWriter& {
    append_key(key);
    buf_ += std::to_string(value);
    return *this;
}

auto JsonObjectWriter::field(std::string_view key, std::size_t value) -> JsonObjectWriter& {
    append_key(key);
    buf_ += std::to_string(value);
    return *this;
}

auto JsonObjectWriter::field_raw(std::string_view key, std::string_view raw_json) -> JsonObjectWriter& {
    append_key(key);
    buf_ += raw_json;
    return *this;
}

auto JsonObjectWriter::finish() -> std::string {
    buf_.push_back('}');
    return std::move(buf_);
}

JsonArrayWriter::JsonArrayWriter() : buf_("[") {}

auto JsonArrayWriter::element_string(std::string_view value) -> JsonArrayWriter& {
    if (!first_) {
        buf_.push_back(',');
    }
    first_ = false;
    buf_.push_back('"');
    buf_ += json_escape(value);
    buf_.push_back('"');
    return *this;
}

auto JsonArrayWriter::element_raw(std::string_view raw_json) -> JsonArrayWriter& {
    if (!first_) {
        buf_.push_back(',');
    }
    first_ = false;
    buf_ += raw_json;
    return *this;
}

auto JsonArrayWriter::finish() -> std::string {
    buf_.push_back(']');
    return std::move(buf_);
}

namespace {
auto event_filename_or_path(std::string_view path) -> std::string {
    const std::string name = std::filesystem::path(path).filename().string();
    return name.empty() ? std::string(path) : name;
}
}  // namespace

auto format_current_event(std::string_view file) -> std::string {
    JsonObjectWriter w;
    w.field("t", "current").field("file", event_filename_or_path(file));
    return w.finish();
}

auto format_saved_event(std::string_view path) -> std::string {
    JsonObjectWriter w;
    w.field("t", "saved").field("path", path);
    return w.finish();
}

auto format_saved_event(std::string_view path, bool wrote_static_fallback, int frame_count) -> std::string {
    JsonObjectWriter w;
    w.field("t", "saved").field("path", path);
    if (wrote_static_fallback || frame_count > 1) {
        w.field("wrote_static_fallback", wrote_static_fallback)
            .field("frame_count", frame_count);
    }
    return w.finish();
}

auto format_skipped_event(std::string_view path, std::string_view reason) -> std::string {
    JsonObjectWriter w;
    w.field("t", "skipped")
        .field("file", event_filename_or_path(path))
        .field("reason", reason);
    return w.finish();
}

auto format_note_event(std::string_view message) -> std::string {
    JsonObjectWriter w;
    w.field("t", "note").field("message", message);
    return w.finish();
}

auto format_gpu_list_json(std::span<const upix::DeviceCapability> devices) -> std::string {
    JsonArrayWriter gpus;
    for (const auto& d : devices) {
        if (d.type == upix::DeviceType::GPU_VULKAN) {
            JsonObjectWriter entry;
            entry.field("index", d.device_index).field("name", d.name);
            gpus.element_raw(entry.finish());
        }
    }
    JsonObjectWriter root;
    root.field_raw("gpus", gpus.finish());
    return root.finish();
}

void emit_json_line(const std::string& json) {
    std::println("{}", json);
    // GUI consumers read incrementally; the pairing prompt blocks on stdin
    // right after an event, so buffering here would deadlock the handshake.
    std::fflush(stdout);
}

auto read_line_interruptible(std::string& line, const std::function<bool()>& still_waiting,
                             std::stop_token stop_token) -> bool {
    line.clear();
#ifdef _WIN32
    HANDLE h = ::GetStdHandle(STD_INPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const DWORD type = ::GetFileType(h);

    struct HandleGuard {
        HANDLE handle = nullptr;
        ~HandleGuard() {
            if (handle != nullptr) {
                ::CloseHandle(handle);
            }
        }
        HandleGuard() = default;
        HandleGuard(const HandleGuard&) = delete;
        HandleGuard& operator=(const HandleGuard&) = delete;
    };

    HandleGuard stop_event;
    struct SetEventOnStop {
        HANDLE ev = nullptr;
        void operator()() const noexcept {
            if (ev != nullptr) {
                (void)::SetEvent(ev);
            }
        }
    };
    std::optional<std::stop_callback<SetEventOnStop>> on_console_stop;
    if (type == FILE_TYPE_CHAR && stop_token.stop_possible()) {
        stop_event.handle = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_event.handle != nullptr) {
            on_console_stop.emplace(stop_token, SetEventOnStop{stop_event.handle});
        }
    }

    HandleGuard thread_handle;
    struct PipeCancelState {
        HANDLE thread = nullptr;
        std::atomic<bool> in_read{false};
        std::atomic<bool> canceled{false};
    };
    PipeCancelState pipe_cancel;
    struct CancelPipeOnStop {
        PipeCancelState* state = nullptr;
        void operator()() const noexcept {
            if (state == nullptr || state->thread == nullptr) {
                return;
            }
            state->canceled.store(true, std::memory_order_seq_cst);
            while (state->in_read.load(std::memory_order_seq_cst)) {
                if (::CancelSynchronousIo(state->thread) != 0) {
                    break;
                }
                if (::GetLastError() != ERROR_NOT_FOUND) {
                    break;
                }
                ::Sleep(1);
            }
        }
    };
    std::optional<std::stop_callback<CancelPipeOnStop>> on_pipe_stop;
    if (type == FILE_TYPE_PIPE && stop_token.stop_possible()) {
        if (::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(), &thread_handle.handle,
                              THREAD_TERMINATE, FALSE, 0) != 0) {
            pipe_cancel.thread = thread_handle.handle;
            on_pipe_stop.emplace(stop_token, CancelPipeOnStop{&pipe_cancel});
        }
    }

    for (;;) {
        if (stop_token.stop_requested() || !still_waiting()) return false;
        bool ready = (type == FILE_TYPE_DISK);
        if (type == FILE_TYPE_PIPE) {
            if (pipe_cancel.thread != nullptr) {
                ready = true; // blocking ReadFile canceled via CancelSynchronousIo
            } else {
                DWORD avail = 0;
                if (!::PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
                    return !line.empty(); // broken pipe / EOF
                }
                ready = avail > 0;
            }
        } else if (type == FILE_TYPE_CHAR) {
            if (stop_event.handle != nullptr) {
                HANDLE handles[2] = {h, stop_event.handle};
                const DWORD wr = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0 + 1) {
                    return false;
                }
                if (wr == WAIT_FAILED) {
                    return !line.empty();
                }
                ready = (wr == WAIT_OBJECT_0);
            } else {
                ready = ::WaitForSingleObject(h, 200) == WAIT_OBJECT_0;
            }
            if (stop_token.stop_requested() || !still_waiting()) return false;
            if (ready) {
                INPUT_RECORD rec{};
                DWORD nread = 0;
                if (::PeekConsoleInputA(h, &rec, 1, &nread) && nread > 0 &&
                    rec.EventType != KEY_EVENT) {
                    ::ReadConsoleInputA(h, &rec, 1, &nread);
                    ready = false;
                }
            }
        }
        if (!ready) {
            if (type == FILE_TYPE_PIPE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }
        char ch = 0;
        DWORD nread = 0;
        if (type == FILE_TYPE_PIPE && pipe_cancel.thread != nullptr) {
            pipe_cancel.in_read.store(true, std::memory_order_seq_cst);
            if (pipe_cancel.canceled.load(std::memory_order_seq_cst) || stop_token.stop_requested() ||
                !still_waiting()) {
                pipe_cancel.in_read.store(false, std::memory_order_release);
                return false;
            }
            const BOOL ok = ::ReadFile(h, &ch, 1, &nread, nullptr);
            const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
            pipe_cancel.in_read.store(false, std::memory_order_release);
            if (!ok) {
                if (err == ERROR_OPERATION_ABORTED || pipe_cancel.canceled.load(std::memory_order_acquire) ||
                    stop_token.stop_requested()) {
                    return false;
                }
                return !line.empty(); // broken pipe / EOF
            }
            if (nread == 0) {
                return !line.empty();
            }
        } else if (!::ReadFile(h, &ch, 1, &nread, nullptr) || nread == 0) {
            return !line.empty();
        }
        if (ch == '\r') continue;
        if (ch == '\n') return true;
        line.push_back(ch);
        if (line.size() >= kMaxPromptLineBytes) return true;
    }
#else
    std::optional<upix::WakeSignal> wake;
    if (stop_token.stop_possible()) {
        wake.emplace();
    }
    const bool use_wake = wake.has_value() && wake->valid();
    struct WakeOnStop {
        const upix::WakeSignal* wake = nullptr;
        void operator()() const noexcept {
            if (wake != nullptr) {
                wake->signal();
            }
        }
    };
    std::optional<std::stop_callback<WakeOnStop>> on_stop;
    if (use_wake) {
        on_stop.emplace(stop_token, WakeOnStop{&*wake});
    }

    for (;;) {
        if (stop_token.stop_requested() || !still_waiting()) {
            return false;  // shutting down: the caller answers the request
        }
        pollfd pfds[2]{};
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        int timeout_ms = 200;
        if (use_wake) {
            pfds[1].fd = wake->fd();
            pfds[1].events = POLLIN;
            nfds = 2;
            timeout_ms = -1;
        }
        const int pr = ::poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue; // signal: re-check stop_token / still_waiting()
            return false;
        }
        if (pr == 0) {
            continue; // fallback tick when stop_token is non-stoppable or wake handle failed
        }
        if (use_wake && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            wake->drain();
            if (stop_token.stop_requested() || !still_waiting()) {
                return false;
            }
        }
        if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            if ((pfds[0].revents & POLLNVAL) != 0) {
                return false;
            }
            continue;
        }
        if (stop_token.stop_requested() || !still_waiting()) {
            return false;
        }
        // Bytes are ready, so a single read() cannot block. A partial line from
        // a GUI writer (no '\n' yet) loops back into poll() with the wake fd,
        // so a stop signal still cancels immediately.
        char buf[256];
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            // EOF: bytes already read count as the answer (std::getline
            // behaved the same); an empty buffer means stdin is unusable.
            return !line.empty();
        }
        line.append(buf, static_cast<size_t>(n));
        const size_t nl = line.find('\n');
        if (nl != std::string::npos) {
            line.resize(nl);
            return true;
        }
        if (line.size() > kMaxPromptLineBytes) {
            line.resize(kMaxPromptLineBytes);
            return true;
        }
    }
#endif
}

// Shared ETA estimate: 0 until a full second of throughput is observable and
// once the last tile is done (matches what the human line always showed).
auto progress_eta_seconds(const upix::ProcessingProgress& prog,
                          std::chrono::steady_clock::time_point start_time)
    -> long long {
    if (prog.completed_tiles <= 0 || prog.completed_tiles >= prog.total_tiles)
        return 0;
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time)
            .count();
    if (elapsed <= 0.1) return 0;
    const double tiles_per_sec = prog.completed_tiles / elapsed;
    return std::llround((prog.total_tiles - prog.completed_tiles) / tiles_per_sec);
}

namespace {

auto stderr_is_tty() -> bool {
#ifdef _WIN32
    return ::_isatty(::_fileno(stderr)) == 1;
#else
    return ::isatty(STDERR_FILENO) == 1;
#endif
}

struct NonTtyProgressState {
    std::mutex mtx;
    bool active = false;
    int last_completed = 0;
    int last_total = 0;
    std::chrono::steady_clock::time_point last_emit{};
};

auto non_tty_progress_state() -> NonTtyProgressState& {
    static NonTtyProgressState state;
    return state;
}

}  // namespace

void report_progress(const upix::ProcessingProgress& prog,
                     long long eta_sec) {
    if (prog.total_tiles <= 0) return;
    if (machine_output_enabled()) {
        JsonObjectWriter w;
        w.field("t", "progress")
            .field_raw("pct", std::format("{:.0f}", prog.percentage()))
            .field("done", prog.completed_tiles)
            .field("total", prog.total_tiles)
            .field("eta", std::max<long long>(0, eta_sec));
        emit_json_line(w.finish());
        return;
    }
    print_progress_stderr(prog, eta_sec);
}

void report_progress(const upix::ProcessingProgress& prog,
                     std::chrono::steady_clock::time_point start_time) {
    report_progress(prog, progress_eta_seconds(prog, start_time));
}

void print_progress_stderr(const upix::ProcessingProgress& prog,
                           long long eta_sec) {
    if (prog.total_tiles <= 0) return;

    std::string line = std::format("{:.0f}% ({}/{}", prog.percentage(),
                                   prog.completed_tiles, prog.total_tiles);
    if (eta_sec > 0) {
        line += std::format(", ETA {}s", eta_sec);
    }
    line += ')';

    const bool done = prog.completed_tiles >= prog.total_tiles;
    auto& state = non_tty_progress_state();
    std::lock_guard<std::mutex> lock(state.mtx);

    if (stderr_is_tty()) {
        if (done) {
            std::print(stderr, "\r{}\033[K\n", line);
        } else {
            std::print(stderr, "\r{}\033[K", line);
        }
        std::fflush(stderr);
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (done) {
        std::println(stderr, "{}", line);
        std::fflush(stderr);
        state.active = false;
        state.last_completed = 0;
        state.last_total = 0;
        return;
    }

    if (!state.active || prog.completed_tiles < state.last_completed ||
        prog.total_tiles != state.last_total) {
        state.active = true;
        state.last_emit = now;
        state.last_completed = prog.completed_tiles;
        state.last_total = prog.total_tiles;
        return;
    }

    state.last_completed = prog.completed_tiles;
    state.last_total = prog.total_tiles;
    if (now - state.last_emit >= std::chrono::seconds(1)) {
        std::println(stderr, "{}", line);
        std::fflush(stderr);
        state.last_emit = now;
    }
}

// Internal helper: convert an image's channel count (1/2/3/4) to a target count.
// Default output location when the user gave none (`upix img.png`):
// sibling of the input, tagged with the model that produced it so results from
// different models coexist — `img.png` → `img_<model>.png` (input extension
// kept when it maps to a known output format, else .png), and a directory
// input `shots/` → `shots_<model>/` next to it.

// convert_image_channels / normalize_channels_for_model now live in
// share/utils/image (upix::) so the coordinator's remote task path applies the
// exact same conversion; the CLI wrapper keeps the historical signature.
auto normalize_channels_for_model(upix::Image& image,
                                  int expected_channels,
                                  const std::string& image_path) -> bool {
    return upix::normalize_image_channels(image, expected_channels, image_path);
}

// ── QR / connection card ────────────────────────────────────────────────────
auto generate_qr_ascii(const std::string& text) -> std::string {
    using namespace qrcodegen;

    const QrCode qr = QrCode::encodeText(text.c_str(), QrCode::Ecc::MEDIUM);

    // 半块字符渲染：两模块竖叠一字符，配合 1:2 终端字体格得到 ~1:1 方形模块。
    // quiet zone 取标准 4 模块——此前用 2 模块在暗色终端/滚动边框干扰下
    // 识别率明显下降。
    std::string result;
    constexpr int border = 4;

    for (int y = -border; y < qr.getSize() + border; y += 2) {
        for (int x = -border; x < qr.getSize() + border; ++x) {
            bool top = qr.getModule(x, y);
            bool bottom = (y + 1 < qr.getSize() + border) ? qr.getModule(x, y + 1) : false;

            if (top && bottom) result += "█";
            else if (top && !bottom) result += "▀";
            else if (!top && bottom) result += "▄";
            else result += " ";
        }
        result += "\n";
    }

    return result;
}


void print_connection_card(uint16_t port, const std::array<uint8_t, 32>& identity_pubkey) {
    const ConnectionCard card = build_connection_card(port, identity_pubkey);

    std::println("\nConnection Information:");
    for (size_t i = 0; i < card.addresses.size(); ++i) {
        std::print("  IP: {}", card.addresses[i]);
        if (i == 0) std::print("  (default for QR)");
        std::println("");
    }
    std::println("  Port: {}", card.port);
    std::println("  Fingerprint: {}\n", card.fingerprint);
    std::println("QR Code (scan with Android app):\n");

    // 极性：QR 规定亮底暗码。半块字符靠前景色渲染码块、空格露出背景，
    // 深色终端下会呈现反色的黑底白码，扫码器（含 ZXing）无法识别。
    // 在彩色终端上强制 SGR 白底黑前景（47/30），与终端主题无关。
    // 无色环境（管道/NO_COLOR）保持纯文本，由查看环境决定极性。
    const std::string qr_text = generate_qr_ascii(card.qr_payload);
    if (upix::console_color_enabled()) {
        for (const auto& line : qr_text | std::views::split('\n')) {
            const std::string_view seg(line.begin(), line.end());
            if (seg.empty()) continue;
            std::println("\033[47m\033[30m{}\033[0m", seg);
        }
    } else {
        std::println("{}", qr_text);
    }
    std::fflush(stdout);
}
