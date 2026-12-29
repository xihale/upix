// Local serve daemon: holds a warm ncnn engine across many client invocations
// so that `upix process` single-image calls skip the ~490 ms Vulkan-init
// + model-load fixed cost (see docs/PERF_REPORT_REAL_IMAGES.md §4).
//
// Architecture: the daemon owns one Engine (initialized + model-loaded once).
// It listens on a local endpoint (AF_UNIX socket on Linux/macOS, named pipe
// on Windows). Each accepted connection: read one ServeRequest + image
// bytes, run TileProcessor::process_image_u8 (identical path to the
// single-file CLI branch, so output is byte-identical), send ServeResponse +
// result bytes. Engine access is serialized by a mutex because Vulkan does
// not support concurrent submits from multiple threads (engine.hpp:96).
// Model is lazily reloaded when a request names a different model than the
// one currently loaded.
//
// The engine requires ncnn + Vulkan on every platform; the endpoint
// transport is the only per-platform part (utils/local_socket.hpp).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/distributed/engine_lifecycle.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/platform.hpp"

namespace upix {

class Engine;
class ModelManager;
class LocalServer;
class LocalSocket;
class TileProcessor;

enum class ServeDevice { CPU = 0, GPU = 1 };

class ServeDaemon {
public:
    ServeDaemon();
    ~ServeDaemon();

    ServeDaemon(const ServeDaemon&) = delete;
    ServeDaemon& operator=(const ServeDaemon&) = delete;

    // Initialize the engine (init + load_model) and start listening on
    // socket_path. Returns 0 on success, non-zero on error (engine init or
    // model load failure, or socket bind failure). If `err_out` is non-null,
    // it receives the exact failure reason on non-zero return. After this
    // returns 0 the daemon is ready to accept connections; call run() to enter
    // the accept loop. models_dir locates .param/.bin files; model_name selects
    // the initial model (empty = first available).
    auto start(const std::string& socket_path,
               const std::string& models_dir,
               const std::string& model_name,
               ServeDevice device,
               std::string* err_out = nullptr,
               int gpu_id = -1) -> int;

    // Blocking accept loop. Spawns one tracked jthread per connection. Returns
    // when stop() is called (from a signal handler or another thread) or on a
    // fatal server error, or when the idle timeout elapses (see
    // set_idle_timeout). On return all connection threads have been joined.
    auto run() -> void;

    // Request shutdown from any thread or POSIX signal handler. Wakes the
    // accept loop immediately.
    auto stop() -> void;

    // Exit run() after `seconds` with no in-flight connection and no new one.
    // The accept loop sleeps until the exact remaining deadline rather than
    // polling. 0 (the default) disables the idle exit; the positive default for
    // the CLI is set by cmd_daemon (600 s).
    auto set_idle_timeout(int seconds) -> void;

    // Idle window after which the daemon's engine and tile processor are
    // destroyed (and recreated lazily on the next request) while keeping the
    // socket open. Defaults to UPIX_COORDINATOR_ENGINE_IDLE_SECS or 120s;
    // 0 disables idle engine release.
    void set_engine_idle_timeout(std::chrono::seconds idle_timeout);
    auto engine_idle_timeout() const -> std::chrono::seconds;

    // Override the engine creation factory (for unit tests; call before start()).
    void set_engine_factory(IdleEngineSlot::Factory factory);

    // Destroy the idle engine and processor when active_conns_ is zero and the
    // engine idle policy has expired. Returns true if released.
    bool release_engine_if_idle();

    // True when an engine instance is currently live in the slot.
    bool has_engine() const;

    // Snapshot the currently loaded model name and scale without contending on
    // engine_mutex_ during inference. Preserved while the engine is unloaded
    // during idle periods so SR-marker checks and output prep keep working.
    auto current_loaded_model_meta() const -> std::pair<std::string, int>;

private:
    // Handle one client connection on its own thread. Takes ownership of the
    // socket; the fd is closed exactly once when sock is destroyed on return.
    // The body runs inside handle_client's try/catch so an allocation failure
    // answers the client instead of terminating the daemon. `cancel` is the
    // owning ConnThread's flag: drain_connections() sets it so an in-flight
    // inference aborts at the next tile boundary instead of holding teardown
    // (and the process) hostage until the whole image is done.
    auto handle_client(std::unique_ptr<LocalSocket> sock,
                       const std::atomic<bool>& cancel) -> void;
    auto handle_client_inner(std::unique_ptr<LocalSocket>& sock,
                             const std::atomic<bool>& cancel) -> void;

    // Ensure engine has `model_name` loaded; reload if it differs. Serialized
    // by engine_mutex_. Returns the param/bin resolution error if lookup fails.
    auto ensure_model_loaded(const std::string& model_name) -> int;

    // Join every connection thread. Interrupts blocked socket reads first (via
    // ::shutdown on a per-connection watch fd) so a client that connected but
    // never sent bytes cannot hang teardown forever.
    auto drain_connections() -> void;

    // Join and drop connection threads whose handler already returned, closing
    // their watch fds. Called from the accept loop: without this, every served
    // connection would hold its watch fd (and thread handle) until process
    // exit — a daemon serving ~ulimit-n requests would exhaust its fd table.
    auto reap_finished_connections() -> void;

    // One accepted connection: its thread plus a duplicated handle (watch
    // handle — dup() on POSIX, DuplicateHandle on Windows) used only to
    // interrupt it during teardown (waking a recv()/ReadFile() that is
    // blocked on an unresponsive client). The copy is released after the
    // wake. `cancel` is read by the connection's request pipeline
    // (TileProcessor polls it between tiles) so teardown also interrupts a
    // long inference.
    struct ConnThread {
        std::jthread thread;
        intptr_t watch_fd = -1;
        std::atomic<bool> done{false};
        std::atomic<bool> cancel{false};
    };

    IdleEngineSlot engine_slot_;
    bool custom_engine_factory_ = false;
    std::unique_ptr<ModelManager> models_;
    std::unique_ptr<LocalServer> server_;
    std::unique_ptr<TileProcessor> processor_;
    mutable std::mutex engine_mutex_;  // serializes engine access (Vulkan constraint)
    // Reference-counted handle to the process-wide GPU deep-idle reaper,
    // acquired in start() and released on shutdown.
    GpuDeepIdleReaper::Handle gpu_reaper_handle_;
    // Single shutdown source of truth: stop() requests it, run()'s accept loop
    // and drain_connections() poll the derived token.
    std::stop_source stop_src_;
    // Heap-held per-connection records: each connection's thread writes its
    // own `done` flag through a stable pointer while the accept loop erases
    // finished entries (a plain vector<ConnThread> would reallocate).
    std::vector<std::unique_ptr<ConnThread>> conn_threads_;
    std::atomic<int> active_conns_{0};        // connections accepted but not finished
    std::atomic<int64_t> last_active_ms_{0};  // steady-clock ms of last accept/completion
    int idle_timeout_s_ = 0;
    std::string socket_path_;
    std::string loaded_model_name_;
    mutable std::mutex model_meta_mutex_;
    std::string cached_model_name_;
    int cached_model_scale_ = 0;
    ServeDevice device_ = ServeDevice::GPU;
    int gpu_id_ = -1;
};

// Warm-daemon endpoint. POSIX: `$XDG_CACHE_HOME/upix/serve.sock` (a
// filesystem socket, owner-chmod 0600). Windows: the named pipe
// `upix-serve-<username>` — pipe names live in a machine-global namespace,
// so the per-user suffix scopes the endpoint the way the 0600 file does on
// POSIX. Inline here (was daemon.cpp) so protocol clients (desktop,
// docs/SPEC-frontends.md §3 stage 1) share the exact path without linking
// the daemon TU.
inline auto default_serve_socket_path() -> std::string {
#ifdef _WIN32
    std::string user;
    if (const char* name = std::getenv("USERNAME")) user = name;
    // Pipe names are NT path components: keep [A-Za-z0-9._-] only.
    std::string safe;
    for (char c : user) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
            safe += c;
        }
    }
    return "upix-serve-" + (safe.empty() ? "user" : safe);
#else
    const char* cache = std::getenv("XDG_CACHE_HOME");
    std::string base;
    if (cache && *cache) {
        base = cache;
    } else {
        const char* home = user_home();
        if (!home || !*home) return {};
        base = std::string(home) + "/.cache";
    }
    return base + "/upix/serve.sock";
#endif
}

// Where the daemon's pid file lives, derived from the endpoint. POSIX: next
// to the socket. Windows: pipe names are not filesystem paths, so the pid
// file goes to %LOCALAPPDATA% (fallback %USERPROFILE%)/upix/.
inline auto serve_pid_file_path(const std::string& socket_path) -> std::string {
#ifdef _WIN32
    std::string base;
    if (const char* lad = std::getenv("LOCALAPPDATA"); lad && *lad) {
        base = lad;
    } else if (const char* profile = user_home(); profile && *profile) {
        base = profile;
    }
    if (base.empty()) return {};
    return base + "\\upix\\" + socket_path + ".pid";
#else
    return socket_path + ".pid";
#endif
}

// Current process id (daemon logging + pid file).
inline auto current_pid() -> uint32_t {
#ifdef _WIN32
    return ::GetCurrentProcessId();
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

} // namespace upix
