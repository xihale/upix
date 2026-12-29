// Shared helpers used across multiple CLI subcommands.
//
// These are the functions and globals that used to live at the top of the old
// monolithic main.cpp. They are kept here so each cmd_*.cpp can `#include` them
// without dragging in unrelated subcommand logic.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include <expected>
#include "utils/image.hpp"

#include "core/config.hpp"
#include "core/distributed/connection_card.hpp"
#include "core/model_manager.hpp"

namespace upix {
struct DeviceCapability;
struct ProcessingProgress;
}  // namespace upix

namespace args { struct Process; }

// ── Global run-state ────────────────────────────────────────────────────────
// Set false by signal handlers; long-running loops (process, host, daemon)
// poll these to support graceful shutdown.
extern std::atomic<bool> g_running;
extern std::atomic<bool> g_cancel_requested;

// ── Signal handlers ─────────────────────────────────────────────────────────
void signal_handler(int);

// Install SIGINT/SIGTERM handlers bridged to a process-wide std::stop_source
// (via an async-signal-safe self-pipe relay on POSIX or SetConsoleCtrlHandler
// on Windows) and return its stop_token for zero-polling cancellation waits.
void install_cli_signal_handlers();
auto cli_cancel_stop_token() -> std::stop_token;

// ── Defaults ────────────────────────────────────────────────────────────────
// The one models-dir policy lives in share (core/model_manager.hpp) — the
// desktop and the daemon resolve the same path without asking the CLI.
inline auto default_models_dir() -> std::string {
    return upix::default_models_dir();
}

// ── Image / format helpers ──────────────────────────────────────────────────
// Both moved into share/core/config.hpp (the batch core + desktop single-file
// runs share them); kept here under the historical names.
inline auto infer_format_from_extension(const std::string& path) -> std::string {
    return upix::infer_format_from_extension(path);
}

inline auto derive_default_output(const std::string& input_path,
                                  const std::string& model_name,
                                  bool input_is_dir,
                                  std::string_view filename_template = {},
                                  double scale = 0.0,
                                  int width = 0,
                                  int height = 0) -> std::string {
    return upix::derive_default_output(input_path, model_name, input_is_dir,
                                       filename_template, scale, width, height);
}

// Render a progress line to stderr:  45% (12/27, ETA 3s)
void print_progress_stderr(const upix::ProcessingProgress& prog,
                           long long eta_sec);

// ── Machine-readable output ─────────────────────────────────────────────────
// JSON event mode for GUI/script consumers: `--json` on model/daemon/host,
// `UPIX_PROGRESS=json` on the process paths. Events are one compact JSON
// object per '\n'-terminated line on stdout; the Logger moves to stderr so
// the event stream stays parseable. Progress numbers are identical to the
// human path — only the encoding differs.
auto machine_output_enabled() -> bool;
void enable_machine_output();  // idempotent; also routes Logger to stderr

// Escape a UTF-8 string for embedding in a JSON string literal (quotes,
// backslashes, control chars; bytes >= 0x20 pass through untouched).
auto json_escape(std::string_view s) -> std::string;

// Lightweight structured JSON writers backed by `json_escape` (no third-party
// JSON dependency). Every string key/value is escaped and delimiters are
// emitted mechanically so malformed quotes/braces cannot slip through.
class JsonObjectWriter {
public:
    JsonObjectWriter();
    auto field(std::string_view key, std::string_view value) -> JsonObjectWriter&;
    auto field(std::string_view key, const char* value) -> JsonObjectWriter&;
    auto field(std::string_view key, bool value) -> JsonObjectWriter&;
    auto field(std::string_view key, int value) -> JsonObjectWriter&;
    auto field(std::string_view key, long long value) -> JsonObjectWriter&;
    auto field(std::string_view key, std::size_t value) -> JsonObjectWriter&;
    auto field_raw(std::string_view key, std::string_view raw_json) -> JsonObjectWriter&;
    auto finish() -> std::string;

private:
    void append_key(std::string_view key);
    std::string buf_;
    bool first_ = true;
};

class JsonArrayWriter {
public:
    JsonArrayWriter();
    auto element_string(std::string_view value) -> JsonArrayWriter&;
    auto element_raw(std::string_view raw_json) -> JsonArrayWriter&;
    auto finish() -> std::string;

private:
    std::string buf_;
    bool first_ = true;
};

// Typed machine-output event & document formatters.
auto format_current_event(std::string_view file) -> std::string;
auto format_saved_event(std::string_view path) -> std::string;
auto format_saved_event(std::string_view path, bool wrote_static_fallback, int frame_count) -> std::string;
auto format_skipped_event(std::string_view path, std::string_view reason) -> std::string;
auto format_note_event(std::string_view message) -> std::string;
auto format_gpu_list_json(std::span<const upix::DeviceCapability> devices) -> std::string;

// ── Interruptible stdin ─────────────────────────────────────────────────────
// Read one line from stdin while multiplexing with `stop_token`, so a signal
// can end the wait immediately with zero periodic polling: std::signal()
// installs its handler with SA_RESTART, so a blocked std::getline() would be
// restarted rather than returning EINTR — pressing Ctrl+C at a prompt would
// otherwise look like a hang until Enter is pressed.
// When `stop_token` is stoppable, cancellation wakes the blocked wait directly
// (WakeSignal + poll on Unix; manual-reset Event + WaitForMultipleObjects on
// Windows consoles; CancelSynchronousIo on Windows pipes). If `stop_token` is
// non-stoppable or OS wake-handle creation fails, falls back to a bounded poll
// timeout and re-checks `still_waiting`. When `stop_token` fires,
// `still_waiting` returns false, or stdin is at EOF with nothing buffered, the
// wait is abandoned and the function returns false (callers treat that as
// "no approval").
// Returns true when a complete line was read; the trailing '\n' is stripped.
inline constexpr size_t kMaxPromptLineBytes = 4096;  // bound a silent/hostile writer
auto read_line_interruptible(std::string& line, const std::function<bool()>& still_waiting,
                             std::stop_token stop_token = {}) -> bool;

// Write one machine event line to stdout and flush (GUI consumers read
// incrementally; pairing prompts block on stdin right after an event).
void emit_json_line(const std::string& json);

// Tile-progress update: machine JSON event when enabled, else the human
// `\r` line on stderr. Producers: inline single image, daemon delegate,
// directory batch — one call site each.
void report_progress(const upix::ProcessingProgress& prog,
                     std::chrono::steady_clock::time_point start_time);
void report_progress(const upix::ProcessingProgress& prog,
                     long long eta_sec);

// Normalize model input channels, preserving RGBA for the tile alpha bypass.
// Logs and returns false on failure.
auto normalize_channels_for_model(upix::Image& image,
                                  int expected_channels,
                                  const std::string& image_path) -> bool;

// Defaults -> config file -> explicitly supplied CLI flags. The recommendation
// is deferred until an engine exists, and only applies without a loaded config
// or an explicit tile size. A loaded file owns its defaulted fields too.
struct EffectiveProcessingConfig {
    upix::ProcessingConfig config;
    bool recommend_tile_size = true;
};
auto resolve_processing_config(const args::Process& a) -> std::expected<EffectiveProcessingConfig, std::string>;

// ── QR / connection card ────────────────────────────────────────────────────
// Render text as a 2-row-per-line block of Unicode half-blocks.
auto generate_qr_ascii(const std::string& text) -> std::string;

// Card data + builder moved to share (core/distributed/connection_card.hpp) —
// the desktop builds the identical card in-process now (SPEC-frontends S1).
using ConnectionCard = upix::ConnectionCard;
inline auto build_connection_card(uint16_t port,
                                  const std::array<uint8_t, 32>& identity_pubkey)
    -> ConnectionCard {
    return upix::build_connection_card(port, identity_pubkey);
}

// Print the connection card shown to the user: all local IPv4 addresses
// (first non-loopback one is used as the QR default), the identity fingerprint,
// and a QR code carrying the JSON the Android app's JoinInviteParser.parseJsonInvite()
// understands (v2: fingerprint + base64 pubkey). Shared by `host start` and
// `host info` to stay in sync.
void print_connection_card(uint16_t port, const std::array<uint8_t, 32>& identity_pubkey);
