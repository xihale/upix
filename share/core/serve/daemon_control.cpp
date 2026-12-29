#include "core/serve/daemon_control.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <stop_token>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#endif
#endif

#include "core/distributed/protocol.hpp"
#include "core/model_manager.hpp"
#include "core/serve/daemon.hpp"
#include "utils/encoder_options.hpp"
#include "utils/local_socket.hpp"  // local_endpoint_exists
#include "utils/logger.hpp"
#include "utils/network.hpp"       // MAX_NETWORK_PAYLOAD

namespace fs = std::filesystem;

namespace upix {
namespace {

// Signals (POSIX) / console handlers (Windows) reach into the running daemon
// (a handler cannot capture state, so the address sits in file-static
// storage — exactly one daemon per process).
ServeDaemon* g_control_daemon = nullptr;

#ifdef _WIN32
extern "C" BOOL WINAPI control_daemon_console_handler(DWORD type) {
    // CTRL_C/CTRL_BREAK in a console run; CTRL_CLOSE when the console window
    // dies. Any of them means "stop serving": request shutdown, return TRUE
    // so the default termination waits for our normal unwind.
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
            if (g_control_daemon) g_control_daemon->stop();
            return TRUE;
        default:
            return FALSE;
    }
}

void install_shutdown_handlers() {
    ::SetConsoleCtrlHandler(control_daemon_console_handler, TRUE);
}

void sleep_ms(int ms) { ::Sleep(static_cast<DWORD>(ms)); }
#else
extern "C" void control_daemon_signal_handler(int) {
    if (g_control_daemon) g_control_daemon->stop();
}

void install_shutdown_handlers() {
    std::signal(SIGINT, control_daemon_signal_handler);
    std::signal(SIGTERM, control_daemon_signal_handler);
}

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
#endif

constexpr size_t kMaxStartupPipeBytes = 4096;
constexpr int kStartupPollSliceMs = 25;
constexpr int kStartupTimeoutMs = 30000;

// Child-side RAII writer for the daemon startup handshake pipe.
// Sends a single '\n'-terminated status line ("READY\n" or "ERROR:<msg>\n")
// and immediately closes the write end so the parent unblocks. Even if the
// child returns early or crashes, closing the write end delivers EOF.
class StartupPipeWriter {
public:
    explicit StartupPipeWriter(intptr_t handle) : handle_(handle) {}
    ~StartupPipeWriter() { close(); }

    StartupPipeWriter(const StartupPipeWriter&) = delete;
    StartupPipeWriter& operator=(const StartupPipeWriter&) = delete;

    auto valid() const -> bool {
#ifdef _WIN32
        return handle_ != -1 && handle_ != 0 &&
               reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_)) != INVALID_HANDLE_VALUE;
#else
        return handle_ >= 0;
#endif
    }

    auto send_ready() -> void {
        send_line("READY");
    }

    auto send_error(std::string_view message) -> void {
        std::string line = "ERROR:";
        line.reserve(6 + std::min<size_t>(message.size(), kMaxStartupPipeBytes - 8));
        for (char c : message) {
            if (line.size() >= kMaxStartupPipeBytes - 1) break;
            line.push_back((c == '\n' || c == '\r') ? ' ' : c);
        }
        send_line(line);
    }

    auto close() -> void {
        if (!valid()) return;
#ifdef _WIN32
        ::CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_)));
#else
        ::close(static_cast<int>(handle_));
#endif
        handle_ = -1;
    }

private:
    auto send_line(std::string_view line) -> void {
        if (!valid()) return;
        std::string payload(line);
        payload.push_back('\n');
#ifdef _WIN32
        HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_));
        size_t off = 0;
        while (off < payload.size()) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(
                std::min<size_t>(payload.size() - off, 0x7fffffffu));
            if (!::WriteFile(h, payload.data() + off, chunk, &written, nullptr) ||
                written == 0) {
                break;
            }
            off += written;
        }
#else
        const int fd = static_cast<int>(handle_);
        size_t off = 0;
        while (off < payload.size()) {
            const ssize_t n = ::write(fd, payload.data() + off, payload.size() - off);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
#endif
        close();
    }

    intptr_t handle_ = -1;
};

// Parent-side RAII reader for the daemon startup handshake pipe.
class StartupPipeReader {
public:
    explicit StartupPipeReader(intptr_t handle = -1) : handle_(handle) {}
    ~StartupPipeReader() { close(); }

    StartupPipeReader(const StartupPipeReader&) = delete;
    StartupPipeReader& operator=(const StartupPipeReader&) = delete;

    enum class Result { Ready, Error, Eof, Cancelled, Timeout };

    auto wait(int timeout_ms,
              const std::atomic<bool>* cancel,
              std::string& out_message) -> Result {
        out_message.clear();
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::string buf;

#ifdef _WIN32
        HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_));
        bool eof = false;
        while (true) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                return Result::Cancelled;
            }
            DWORD avail = 0;
            if (!::PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
                eof = true;
                break;
            }
            if (avail > 0) {
                char tmp[256];
                DWORD nread = 0;
                const DWORD to_read = static_cast<DWORD>(
                    std::min<DWORD>(avail, static_cast<DWORD>(sizeof(tmp))));
                if (!::ReadFile(h, tmp, to_read, &nread, nullptr) || nread == 0) {
                    eof = true;
                    break;
                }
                const size_t take = std::min<size_t>(
                    nread, kMaxStartupPipeBytes - buf.size());
                buf.append(tmp, take);
                if (buf.contains('\n') || buf.size() >= kMaxStartupPipeBytes) {
                    break;
                }
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return Result::Timeout;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count();
            sleep_ms(static_cast<int>(
                std::min<int64_t>(kStartupPollSliceMs, std::max<int64_t>(1, rem))));
        }
        (void)eof;
#else
        const int fd = static_cast<int>(handle_);
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        while (true) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                return Result::Cancelled;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return Result::Timeout;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count();
            const int slice = static_cast<int>(
                std::min<int64_t>(kStartupPollSliceMs, std::max<int64_t>(1, rem)));

            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int prc = ::poll(&pfd, 1, slice);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc == 0) {
                continue;
            }
            if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                bool done = false;
                char tmp[256];
                for (;;) {
                    const ssize_t n = ::read(fd, tmp, sizeof(tmp));
                    if (n > 0) {
                        const size_t take = std::min<size_t>(
                            static_cast<size_t>(n), kMaxStartupPipeBytes - buf.size());
                        buf.append(tmp, take);
                        if (buf.contains('\n') || buf.size() >= kMaxStartupPipeBytes) {
                            done = true;
                            break;
                        }
                        continue;
                    }
                    if (n == 0) {
                        done = true;
                        break;
                    }
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        if (pfd.revents & (POLLHUP | POLLERR)) done = true;
                        break;
                    }
                    done = true;
                    break;
                }
                if (done) break;
            }
        }
#endif

        // Trim at first newline / CR.
        if (const auto nl = buf.find('\n'); nl != std::string::npos) {
            buf.resize(nl);
        }
        while (!buf.empty() && (buf.back() == '\r' || buf.back() == '\n')) {
            buf.pop_back();
        }
        if (buf == "READY") {
            return Result::Ready;
        }
        if (buf.starts_with("ERROR:")) {
            out_message = buf.substr(6);
            return Result::Error;
        }
        return Result::Eof;
    }

    auto close() -> void {
#ifdef _WIN32
        if (handle_ != -1 && handle_ != 0 &&
            reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_)) != INVALID_HANDLE_VALUE) {
            ::CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle_)));
        }
#else
        if (handle_ >= 0) {
            ::close(static_cast<int>(handle_));
        }
#endif
        handle_ = -1;
    }

private:
    intptr_t handle_ = -1;
};

}  // namespace

#ifdef _WIN32
auto pid_is_upix_daemon(pid_t pid) -> bool {
    if (pid == 0) return false;
    // Windows has no zombies; a live process answers with a queryable
    // handle. PROCESS_QUERY_LIMITED_INFORMATION needs no elevation.
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t image[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    const bool named = ::QueryFullProcessImageNameW(h, 0, image, &size) != 0;
    ::CloseHandle(h);
    if (!named) return false;
    // Base name only — "upix.exe"/"upix-cli.exe" in ANY directory counts;
    // the pid file lives under the user's own LOCALAPPDATA\upix\, so the
    // recycling threat model is a same-user process, not a system one.
    const std::wstring_view full(image, size);
    const auto slash = full.find_last_of(L"\\/");
    const std::wstring_view base = slash == std::wstring_view::npos
                                       ? full : full.substr(slash + 1);
    return base.starts_with(L"upix");
}
#else
auto pid_is_upix_daemon(pid_t pid) -> bool {
    if (pid <= 0 || ::kill(pid, 0) != 0) {
        return false;
    }
#if defined(__linux__)
    // A zombie (parent not reaping) and any process that recycled this pid
    // both pass kill(0). The exe symlink is the reliable check: it fails for
    // zombies and names the real binary otherwise.
    std::error_code ec;
    const auto exe = fs::read_symlink(std::format("/proc/{}/exe", pid), ec);
    if (ec || !exe.string().contains("upix")) {
        return false;
    }
    // And it must be a daemon ("daemon" subcommand or the desktop's
    // "--serve-daemon" mode), not an unrelated upix process.
    std::ifstream cmd(std::format("/proc/{}/cmdline", pid), std::ios::binary);
    const std::string argv((std::istreambuf_iterator<char>(cmd)),
                           std::istreambuf_iterator<char>());
    return argv.contains("daemon");
#elif defined(__APPLE__)
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (::proc_pidpath(pid, path, sizeof(path)) <= 0) {
        return false;  // zombies fail here too
    }
    return std::string_view(path).contains("upix");
#else
    return true;  // no executable probe on this platform: keep kill(0) semantics
#endif
}
#endif

auto serve_daemon_status(const std::string& socket_path) -> ServeDaemonStatus {
    ServeDaemonStatus st;
    st.socket_path = socket_path;
    const std::string pid_path = serve_pid_file_path(socket_path);
    std::ifstream pf(pid_path);
    if (!pf) {
        return st;  // not running, not stale
    }
    pid_t pid = 0;
    pf >> pid;
    if (pid <= 0 || !pid_is_upix_daemon(pid)) {
        st.stale = true;
        return st;
    }
    st.running = true;
    st.pid = pid;
    st.socket_missing = !local_endpoint_exists(socket_path);
    std::string line;
    while (std::getline(pf, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.starts_with("gpu_id=")) {
            const std::string_view val = std::string_view(line).substr(7);
            int parsed = -1;
            const char* const begin = val.data();
            const char* const end = begin + val.size();
            auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec == std::errc{} && ptr == end && parsed >= -1 && parsed <= kGpuIdMax) {
                st.gpu_id = parsed;
            }
            break;
        }
    }
    return st;
}

auto serve_daemon_stop(const std::string& socket_path) -> bool {
    const std::string pid_path = serve_pid_file_path(socket_path);
    std::ifstream pf(pid_path);
    if (!pf) return false;
    pid_t pid = 0;
    pf >> pid;
    if (pid <= 0) {
        // Corrupt pid file: remove so the next start isn't confused.
        std::error_code ec;
        fs::remove(pid_path, ec);
        return false;
    }
    // Same guard the start path applies: the pid file is untrusted input.
    // Signalling whatever pid a stale or corrupted file names would turn
    // a stop into an arbitrary-pid kill primitive.
    if (!pid_is_upix_daemon(pid)) {
        std::error_code ec;
        fs::remove(pid_path, ec);
        return false;
    }
#ifdef _WIN32
    HANDLE h = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (!h) {
        LOG_ERROR("Daemon", "stop: OpenProcess pid {} failed ({})", pid,
                  ::GetLastError());
        return false;
    }
    if (!::TerminateProcess(h, 1)) {
        LOG_ERROR("Daemon", "stop: TerminateProcess pid {} failed ({})", pid,
                  ::GetLastError());
        ::CloseHandle(h);
        return false;
    }
    // Wait for the daemon to actually exit so a follow-up status check does
    // not report "running" for a moment after stop. The pipe name self-cleans
    // with the process; the pid file removal below matches POSIX semantics.
    const DWORD w = ::WaitForSingleObject(h, 3000);
    ::CloseHandle(h);
    if (w != WAIT_OBJECT_0) {
        LOG_WARNING("Daemon",
                    "stop signal sent; pid {} still exiting (processing a request?)",
                    pid);
    }
    std::error_code ec;
    fs::remove(pid_path, ec);
    return true;
#else
    if (::kill(pid, SIGTERM) < 0) {
        LOG_ERROR("Daemon", "stop: kill pid {} failed: {}", pid, std::strerror(errno));
        // Stale pid file: clean it up so next start isn't confused.
        if (errno == ESRCH) fs::remove(pid_path);
        return false;
    }
    // Wait for the daemon to actually exit: its accept() loop only wakes
    // on the next poll tick (~500 ms), so returning immediately would
    // leave a status check reporting "running" for a moment after stop.
    for (int i = 0; i < 60; ++i) {  // up to 3 s
        if (!pid_is_upix_daemon(pid)) {
            return true;
        }
        sleep_ms(50);
    }
    LOG_WARNING("Daemon",
                "stop signal sent; pid {} still exiting (processing a request?)", pid);
    return true;
#endif
}

auto run_serve_daemon(const ServeDaemonOptions& options) -> int {
#ifndef _WIN32
    // Avoid SIGPIPE killing the daemon if a parent cancels and closes the
    // startup handshake pipe (or if a client disconnects mid-response).
    std::signal(SIGPIPE, SIG_IGN);
#endif
    StartupPipeWriter startup_pipe(options.startup_pipe_fd);

    std::string socket_path = options.socket_path;
    if (socket_path.empty()) {
        socket_path = default_serve_socket_path();
    }
    if (socket_path.empty()) {
        const char* msg =
            "no default endpoint available (set XDG_CACHE_HOME or HOME)";
        LOG_ERROR("Daemon", "{}", msg);
        startup_pipe.send_error(msg);
        return 1;
    }
    const std::string pid_path = serve_pid_file_path(socket_path);

    // Windows: the pid file directory is %LOCALAPPDATA%\upix\ — create it.
#ifdef _WIN32
    {
        std::error_code ec;
        const fs::path p(pid_path);
        if (p.has_parent_path()) {
            fs::create_directories(p.parent_path(), ec);
        }
    }
#endif

    // Guard: if a pid file exists and names a live upix daemon, refuse
    // (already running). kill(0) alone would also bless zombies and recycled
    // pids and wedge every future start.
    {
        std::ifstream pf(pid_path);
        if (pf) {
            pid_t existing = 0;
            pf >> existing;
            if (pid_is_upix_daemon(existing)) {
                const std::string msg =
                    std::format("daemon already running (pid {})", existing);
                LOG_ERROR("Daemon", "{}", msg);
                startup_pipe.send_error(msg);
                return 1;
            }
            // pid file present but process dead → stale, overwritten below.
        }
    }

    ServeDaemon daemon;
    daemon.set_idle_timeout(options.idle_timeout_s);
    const int effective_gpu_id =
        (!options.force_cpu && options.gpu_id >= 0) ? options.gpu_id : -1;
    std::string start_err;
    int rc = daemon.start(socket_path, options.models_dir, options.model_name,
                          options.force_cpu ? ServeDevice::CPU : ServeDevice::GPU,
                          &start_err, effective_gpu_id);
    if (rc != 0) {
        startup_pipe.send_error(
            start_err.empty()
                ? std::format("daemon failed to start (code {})", rc)
                : start_err);
        // We never wrote the pid file on a failed start, so whatever sits
        // there belongs to someone else. Remove it only when it describes no
        // live upix daemon: a lost start race (bind refused because another
        // daemon holds the endpoint) must not unlink the winner's pid file.
        std::ifstream pf(pid_path);
        pid_t owner = 0;
        if (pf) pf >> owner;
        if (!pid_is_upix_daemon(owner)) {
            std::error_code ec;
            fs::remove(pid_path, ec);
        }
        return rc;
    }

    // Write pid file after successful start (so stop and status callers see
    // the live pid as soon as READY arrives over the startup pipe).
    {
        std::ofstream pf(pid_path);
#ifdef _WIN32
        pf << static_cast<unsigned long>(::GetCurrentProcessId());
#else
        pf << ::getpid();
#endif
        pf << '\n' << "gpu_id=" << effective_gpu_id << '\n';
    }

    g_control_daemon = &daemon;
    install_shutdown_handlers();

    // Signal readiness and close the handshake pipe before entering the loop.
    startup_pipe.send_ready();

    daemon.run();  // returns when stop_requested_ is set (via signal) or idle timeout

    g_control_daemon = nullptr;

    // Cleanup on shutdown: the daemon destructor unlinks the socket (no-op on
    // Windows — pipe names vanish with the handle); we unlink pid.
    std::error_code ec;
    fs::remove(pid_path, ec);
    LOG_INFO("Daemon", "daemon shutting down");
    return 0;
}

namespace {

constexpr uint32_t MAX_SERVE_CLIENT_PATH_BYTES = 4096u;
constexpr uint32_t MAX_SERVE_CLIENT_RESPONSE_BYTES =
    static_cast<uint32_t>(sizeof(ServeResponse)) + 65536u;

auto bounded_cstr(const char* src, size_t cap) -> std::string {
    const void* nul = std::memchr(src, '\0', cap);
    const size_t len = nul ? static_cast<size_t>(static_cast<const char*>(nul) - src)
                           : cap;
    return {src, len};
}

auto resolve_socket_or_default(const std::string& socket_path) -> std::string {
    return socket_path.empty() ? default_serve_socket_path() : socket_path;
}

auto probe_daemon_connect(const std::string& sock_path) -> bool {
    if (sock_path.empty() || !local_endpoint_exists(sock_path)) {
        return false;
    }
    LocalSocket sock;
    return sock.connect(sock_path).has_value();
}

#ifdef _WIN32
auto utf8_to_wide(std::string_view s) -> std::wstring {
    if (s.empty()) return {};
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                          w.data(), needed);
    return w;
}

auto append_quoted_win32_arg(std::wstring& cmdline, std::wstring_view arg) -> void {
    if (!cmdline.empty()) cmdline.push_back(L' ');
    const bool needs_quotes = arg.empty() ||
        arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        cmdline.append(arg);
        return;
    }
    cmdline.push_back(L'"');
    for (auto it = arg.begin(); ; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            cmdline.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            cmdline.append(backslashes * 2 + 1, L'\\');
            cmdline.push_back(L'"');
        } else {
            cmdline.append(backslashes, L'\\');
            cmdline.push_back(*it);
        }
    }
    cmdline.push_back(L'"');
}
#endif

}  // namespace

auto current_executable_path() -> std::optional<fs::path> {
#ifdef _WIN32
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(
            nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return std::nullopt;
        if (n < buf.size() - 1) {
            return fs::path(std::wstring_view(buf.data(), n));
        }
        if (buf.size() >= 32768) return std::nullopt;
        buf.resize(buf.size() * 2, L'\0');
    }
#elif defined(__APPLE__)
    uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    if (size == 0) return std::nullopt;
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) {
        return std::nullopt;
    }
    std::error_code ec;
    auto canonical = fs::weakly_canonical(fs::path(buf.c_str()), ec);
    return ec ? fs::path(buf.c_str()) : canonical;
#elif defined(__linux__)
    std::error_code ec;
    auto p = fs::read_symlink("/proc/self/exe", ec);
    if (ec || p.empty()) return std::nullopt;
    return p;
#else
    return std::nullopt;
#endif
}

auto daemon_endpoint_present(const std::string& socket_path) -> bool {
    const std::string resolved = resolve_socket_or_default(socket_path);
    if (resolved.empty()) return false;
    return local_endpoint_exists(resolved);
}

namespace {

auto spawn_serve_daemon_impl(const ServeDaemonOptions& options,
                             std::string& err,
                             intptr_t* out_read_handle) -> bool {
    err.clear();
    if (out_read_handle) *out_read_handle = -1;
    const std::string sock = resolve_socket_or_default(options.socket_path);
    if (sock.empty()) {
        err = "no default daemon socket path available";
        return false;
    }
    const auto exe = current_executable_path();
    if (!exe.has_value()) {
        err = "cannot locate current executable path";
        return false;
    }
    const std::string models_dir = options.models_dir.empty()
        ? default_models_dir()
        : options.models_dir;
    const std::string device = options.force_cpu ? "cpu" : "gpu";
    const std::string idle = std::to_string(
        options.idle_timeout_s > 0 ? options.idle_timeout_s : 0);

#ifdef _WIN32
    HANDLE read_h = nullptr;
    HANDLE write_h = nullptr;
    if (out_read_handle) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!::CreatePipe(&read_h, &write_h, &sa, 0)) {
            err = std::format("CreatePipe failed ({})", ::GetLastError());
            return false;
        }
        if (!::SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0)) {
            const DWORD gle = ::GetLastError();
            ::CloseHandle(read_h);
            ::CloseHandle(write_h);
            err = std::format("SetHandleInformation failed ({})", gle);
            return false;
        }
    }

    std::wstring cmdline;
    append_quoted_win32_arg(cmdline, exe->wstring());
    append_quoted_win32_arg(cmdline, L"--upix-internal-daemon");
    append_quoted_win32_arg(cmdline, utf8_to_wide(sock));
    append_quoted_win32_arg(cmdline, utf8_to_wide(models_dir));
    append_quoted_win32_arg(cmdline, utf8_to_wide(options.model_name));
    append_quoted_win32_arg(cmdline, utf8_to_wide(device));
    append_quoted_win32_arg(cmdline, utf8_to_wide(idle));
    if (!options.force_cpu && options.gpu_id >= 0) {
        append_quoted_win32_arg(
            cmdline, utf8_to_wide("--gpu-id=" + std::to_string(options.gpu_id)));
    }
    if (out_read_handle) {
        const auto hval = reinterpret_cast<uintptr_t>(write_h);
        append_quoted_win32_arg(
            cmdline, utf8_to_wide("--startup-pipe=" + std::to_string(hval)));
    }

    PROCESS_INFORMATION pi{};
    if (out_read_handle) {
        SIZE_T attr_size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<uint8_t> attr_buf(attr_size);
        auto* attr_list =
            reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        if (!::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
            const DWORD gle = ::GetLastError();
            ::CloseHandle(read_h);
            ::CloseHandle(write_h);
            err = std::format("InitializeProcThreadAttributeList failed ({})", gle);
            return false;
        }
        HANDLE inherit_handles[1] = {write_h};
        if (!::UpdateProcThreadAttribute(
                attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit_handles, sizeof(inherit_handles), nullptr, nullptr)) {
            const DWORD gle = ::GetLastError();
            ::DeleteProcThreadAttributeList(attr_list);
            ::CloseHandle(read_h);
            ::CloseHandle(write_h);
            err = std::format("UpdateProcThreadAttribute failed ({})", gle);
            return false;
        }
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.lpAttributeList = attr_list;
        const BOOL created = ::CreateProcessW(
            exe->c_str(),
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            DETACHED_PROCESS | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
            nullptr,
            nullptr,
            &si.StartupInfo,
            &pi);
        const DWORD gle = created ? 0 : ::GetLastError();
        ::DeleteProcThreadAttributeList(attr_list);
        ::CloseHandle(write_h);
        if (!created) {
            ::CloseHandle(read_h);
            err = std::format("CreateProcessW failed ({})", gle);
            return false;
        }
        *out_read_handle = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(read_h));
    } else {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        if (!::CreateProcessW(
                exe->c_str(),
                cmdline.data(),
                nullptr,
                nullptr,
                FALSE,
                DETACHED_PROCESS | CREATE_NO_WINDOW,
                nullptr,
                nullptr,
                &si,
                &pi)) {
            err = std::format("CreateProcessW failed ({})", ::GetLastError());
            return false;
        }
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
#else
    int pipe_read_fd = -1;
    int pipe_write_fd = -1;
    if (out_read_handle) {
        int fds[2] = {-1, -1};
        if (::pipe(fds) < 0) {
            err = std::format("pipe failed: {}", std::strerror(errno));
            return false;
        }
        pipe_read_fd = fds[0];
        pipe_write_fd = fds[1];
        // Parent's read end must never leak into exec'd children.
        (void)::fcntl(pipe_read_fd, F_SETFD, FD_CLOEXEC);
        // Ensure write end is above STDERR_FILENO so dup2(/dev/null, 0/1/2)
        // in the grandchild cannot clobber it.
        if (pipe_write_fd <= STDERR_FILENO) {
            const int moved = ::fcntl(pipe_write_fd, F_DUPFD, STDERR_FILENO + 1);
            if (moved < 0) {
                err = std::format("fcntl(F_DUPFD) failed: {}", std::strerror(errno));
                ::close(pipe_read_fd);
                ::close(pipe_write_fd);
                return false;
            }
            ::close(pipe_write_fd);
            pipe_write_fd = moved;
        }
    }

    // Pre-build all strings and argv BEFORE fork(): post-fork child/grandchild
    // may only invoke async-signal-safe syscalls in multi-threaded processes.
    std::string exe_str = exe->string();
    std::string flag = "--upix-internal-daemon";
    std::string sock_arg = sock;
    std::string dir_arg = models_dir;
    std::string model_arg = options.model_name;
    std::string dev_arg = device;
    std::string idle_arg = idle;
    std::string gpu_arg;
    std::string pipe_arg;
    std::vector<char*> child_argv = {
        exe_str.data(),
        flag.data(),
        sock_arg.data(),
        dir_arg.data(),
        model_arg.data(),
        dev_arg.data(),
        idle_arg.data(),
    };
    if (!options.force_cpu && options.gpu_id >= 0) {
        gpu_arg = "--gpu-id=" + std::to_string(options.gpu_id);
        child_argv.push_back(gpu_arg.data());
    }
    if (pipe_write_fd >= 0) {
        pipe_arg = "--startup-pipe=" + std::to_string(pipe_write_fd);
        child_argv.push_back(pipe_arg.data());
    }
    child_argv.push_back(nullptr);

    // Double-fork so the intermediate trampoline exits immediately and can be
    // reaped without leaving zombies in long-lived parents (Desktop GUI).
    const ::pid_t mid = ::fork();
    if (mid < 0) {
        err = std::format("fork failed: {}", std::strerror(errno));
        if (pipe_read_fd >= 0) ::close(pipe_read_fd);
        if (pipe_write_fd >= 0) ::close(pipe_write_fd);
        return false;
    }
    if (mid == 0) {
        if (pipe_read_fd >= 0) ::close(pipe_read_fd);
        (void)::setsid();
        const ::pid_t grand = ::fork();
        if (grand != 0) {
            if (pipe_write_fd >= 0) ::close(pipe_write_fd);
            ::_exit(grand < 0 ? 127 : 0);
        }
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::execv(exe_str.c_str(), child_argv.data());
        if (pipe_write_fd >= 0) ::close(pipe_write_fd);
        ::_exit(127);
    }
    if (pipe_write_fd >= 0) ::close(pipe_write_fd);
    int status = 0;
    while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        if (pipe_read_fd >= 0) ::close(pipe_read_fd);
        err = "daemon double-fork failed";
        return false;
    }
    if (out_read_handle) {
        *out_read_handle = static_cast<intptr_t>(pipe_read_fd);
    }
    return true;
#endif
}

}  // namespace

auto spawn_serve_daemon(const ServeDaemonOptions& options,
                        std::string& err) -> bool {
    return spawn_serve_daemon_impl(options, err, nullptr);
}

auto maybe_run_internal_serve_daemon(int argc, char* argv[])
    -> std::optional<int> {
    if (argc < 2 || std::string_view(argv[1]) != "--upix-internal-daemon") {
        return std::nullopt;
    }
    ServeDaemonOptions opts;
    opts.models_dir = default_models_dir();

    auto parse_idle = [](std::string_view sv, int& out_val) {
        int parsed = 0;
        const char* const begin = sv.data();
        const char* const end = begin + sv.size();
        auto [ptr, ec] = std::from_chars(begin, end, parsed);
        if (ec == std::errc{} && ptr == end && parsed >= 0) {
            out_val = parsed;
        }
    };

    // Positional contract:
    //   argv[2] = socket_path
    //   argv[3] = models_dir
    //   argv[4] = model_name (may be empty)
    //   argv[5] = "cpu" | "gpu"
    //   argv[6] = idle_timeout_s ("0" = never)
    // Also tolerate --idle-secs=N / --idle-seconds=N / --idle-timeout=N flags.
    int pos = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--idle-secs=")) {
            parse_idle(arg.substr(12), opts.idle_timeout_s);
            continue;
        }
        if (arg.starts_with("--idle-seconds=")) {
            parse_idle(arg.substr(15), opts.idle_timeout_s);
            continue;
        }
        if (arg.starts_with("--idle-timeout=")) {
            parse_idle(arg.substr(15), opts.idle_timeout_s);
            continue;
        }
        if (arg.starts_with("--gpu-id=")) {
            const std::string_view val = arg.substr(9);
            int parsed = -1;
            const char* const begin = val.data();
            const char* const end = begin + val.size();
            auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec == std::errc{} && ptr == end && parsed >= -1 && parsed <= kGpuIdMax) {
                opts.gpu_id = parsed;
            }
            continue;
        }
        if (arg.starts_with("--startup-pipe=")) {
            const std::string_view val = arg.substr(15);
            const char* const begin = val.data();
            const char* const end = begin + val.size();
#ifdef _WIN32
            uintptr_t parsed = 0;
            auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec == std::errc{} && ptr == end && parsed != 0) {
                opts.startup_pipe_fd = static_cast<intptr_t>(parsed);
            }
#else
            int parsed = -1;
            auto [ptr, ec] = std::from_chars(begin, end, parsed);
            if (ec == std::errc{} && ptr == end && parsed >= 0) {
                opts.startup_pipe_fd = static_cast<intptr_t>(parsed);
            }
#endif
            continue;
        }
        switch (pos++) {
            case 0:
                if (!arg.empty()) opts.socket_path = std::string(arg);
                break;
            case 1:
                if (!arg.empty()) opts.models_dir = std::string(arg);
                break;
            case 2:
                opts.model_name = std::string(arg);
                break;
            case 3:
                opts.force_cpu = (arg == "cpu" || arg == "CPU" || arg == "1");
                break;
            case 4:
                if (!arg.empty()) parse_idle(arg, opts.idle_timeout_s);
                break;
            default:
                break;
        }
    }
    return run_serve_daemon(opts);
}

auto ensure_serve_daemon_running(
    const std::string& models_dir,
    int idle_secs,
    std::string& err,
    const std::string& socket_path,
    const std::string& model_name,
    bool force_cpu,
    const std::atomic<bool>* cancel,
    int gpu_id) -> bool {
    err.clear();
    if (cancel && cancel->load(std::memory_order_acquire)) {
        err = "cancelled";
        return false;
    }
    const std::string sock = resolve_socket_or_default(socket_path);
    if (sock.empty()) {
        err = "no default daemon socket path available";
        return false;
    }
    if (probe_daemon_connect(sock)) {
        return true;
    }
    if (!serve_daemon_status(sock).running) {
        ServeDaemonOptions opts;
        opts.socket_path = sock;
        opts.models_dir = models_dir;
        opts.model_name = model_name;
        opts.force_cpu = force_cpu;
        opts.idle_timeout_s = idle_secs >= 0 ? idle_secs : 600;
        opts.gpu_id = force_cpu ? -1 : gpu_id;
        intptr_t read_handle = -1;
        if (!spawn_serve_daemon_impl(opts, err, &read_handle)) {
            return false;
        }
        StartupPipeReader reader(read_handle);
        std::string pipe_msg;
        const auto res = reader.wait(kStartupTimeoutMs, cancel, pipe_msg);
        switch (res) {
            case StartupPipeReader::Result::Ready:
                return true;
            case StartupPipeReader::Result::Cancelled:
                err = "cancelled";
                return false;
            case StartupPipeReader::Result::Error:
                // Concurrent startup race: if another daemon bound the socket
                // while ours lost the race, the endpoint is healthy.
                if (probe_daemon_connect(sock)) {
                    return true;
                }
                err = pipe_msg.empty()
                    ? "warm engine daemon failed to start"
                    : std::move(pipe_msg);
                return false;
            case StartupPipeReader::Result::Eof:
                if (probe_daemon_connect(sock)) {
                    return true;
                }
                err = "warm engine daemon exited unexpectedly during startup";
                return false;
            case StartupPipeReader::Result::Timeout:
                err = std::format("warm engine daemon did not become ready at {}", sock);
                return false;
        }
    }

    // Another daemon process is already starting up; wait for its endpoint
    // while checking cancellation and process liveness.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kStartupTimeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            err = "cancelled";
            return false;
        }
        if (probe_daemon_connect(sock)) {
            return true;
        }
        if (!serve_daemon_status(sock).running) {
            if (probe_daemon_connect(sock)) {
                return true;
            }
            err = "warm engine daemon exited before becoming ready";
            return false;
        }
        sleep_ms(kStartupPollSliceMs);
    }
    err = std::format("warm engine daemon did not become ready at {}", sock);
    return false;
}

auto serve_request(
    const ServeRequestArgs& args,
    const std::string& socket_path,
    const std::atomic<bool>* cancel,
    ServeProgressCallback on_progress,
    std::stop_token stop_token) -> ServeOutcome {
    ServeOutcome out;
    auto is_cancelled = [&]() -> bool {
        return (cancel && cancel->load(std::memory_order_acquire)) ||
               stop_token.stop_requested();
    };
    if (is_cancelled()) {
        out.cancelled = true;
        out.message = "Cancelled";
        return out;
    }

    const std::string sock_path = resolve_socket_or_default(socket_path);
    if (sock_path.empty()) {
        out.transport_fallback = true;
        out.message = "no default serve socket path available";
        return out;
    }

    if (args.input_path.empty()) {
        out.message = "empty input path";
        return out;
    }

    std::error_code ec;
    const fs::path in_abs_p = fs::absolute(args.input_path, ec).lexically_normal();
    const std::string in_abs = ec ? args.input_path : in_abs_p.string();
    ec.clear();
    std::string out_abs;
    if (!args.output_path.empty()) {
        const fs::path out_abs_p = fs::absolute(args.output_path, ec).lexically_normal();
        out_abs = ec ? args.output_path : out_abs_p.string();
    }

    if (in_abs.empty() ||
        in_abs.size() > MAX_SERVE_CLIENT_PATH_BYTES ||
        out_abs.size() > MAX_SERVE_CLIENT_PATH_BYTES) {
        out.message = "invalid request paths";
        return out;
    }

    LocalSocket sock;
    if (auto conn = sock.connect(sock_path); !conn) {
        out.transport_fallback = true;
        out.message = conn.error().message;
        return out;
    }
    sock.set_timeout(300000);  // 5 min per frame; cancel watcher wakes immediately

    ServeRequest req{};
    args.model_name.copy(req.model_name, sizeof(req.model_name) - 1);
    args.output_format.copy(req.output_format, sizeof(req.output_format) - 1);
    req.tile_size = static_cast<int32_t>(args.tile_size);
    req.tile_overlap = args.tile_overlap;
    req.output_quality = args.quality;

    EncoderOptions enc;
    enc.png_level = args.png_level;
    enc.jpeg_subsampling = args.chroma;
    enc.webp_method = args.webp_method;
    enc.webp_lossless = args.webp_lossless;
    enc.avif_speed = args.avif_speed;
    enc.avif_subsampling = (args.avif_subsampling == 420 || args.avif_subsampling == 444)
        ? args.avif_subsampling
        : (args.chroma == 444 ? 444 : 420);
    enc.avif_threads = args.avif_threads;
    enc.bit_depth = args.bit_depth;
    req.encoder = to_wire(enc);
    req.force = args.force ? 1 : 0;
    req.input_path_length = static_cast<uint32_t>(in_abs.size());
    req.output_path_length = static_cast<uint32_t>(out_abs.size());

    std::vector<uint8_t> payload(sizeof(req) + in_abs.size() + out_abs.size());
    std::memcpy(payload.data(), &req, sizeof(req));
    std::memcpy(payload.data() + sizeof(req), in_abs.data(), in_abs.size());
    if (!out_abs.empty()) {
        std::memcpy(payload.data() + sizeof(req) + in_abs.size(),
                    out_abs.data(), out_abs.size());
    }

    MessageHeader hdr{};
    hdr.magic = Protocol::MAGIC;
    hdr.type = MessageType::MSG_SERVE_REQUEST;
    hdr.payload_length = static_cast<uint32_t>(payload.size());
    hdr.checksum = 0;
    const auto frame = Protocol::serialize(hdr, payload.data());
    if (!sock.send_all(frame.data(), frame.size())) {
        out.transport_fallback = true;
        out.message = "failed to send request to daemon";
        return out;
    }

    // Optional cancellation watcher: calling shutdown_wake() wakes
    // receive_all() immediately without holding rx_mutex_. When stop_token is
    // stop-possible, use std::stop_callback (declared after `sock` so callback
    // deregistration completes before `sock` is destroyed) instead of spawning
    // a polling thread.
    struct SockWakeCallback {
        LocalSocket* sock;
        void operator()() const noexcept { sock->shutdown_wake(); }
    };
    const bool use_stop_token = stop_token.stop_possible();
    std::optional<std::stop_callback<SockWakeCallback>> stop_cb;
    if (use_stop_token) {
        stop_cb.emplace(stop_token, SockWakeCallback{&sock});
    }

    struct CancelWatch {
        std::atomic<bool> done{false};
        std::jthread thread;
        CancelWatch(const std::atomic<bool>* c, LocalSocket* s) {
            if (!c) return;
            thread = std::jthread([this, c, s]() {
                while (!done.load(std::memory_order_acquire)) {
                    if (c->load(std::memory_order_acquire)) {
                        s->shutdown_wake();
                        break;
                    }
                    sleep_ms(20);
                }
            });
        }
        ~CancelWatch() {
            done.store(true, std::memory_order_release);
        }
    } cancel_watch(use_stop_token ? nullptr : cancel, &sock);

    std::vector<uint8_t> rhdr(Protocol::HEADER_SIZE);
    while (true) {
        if (is_cancelled()) {
            out.cancelled = true;
            out.message = "Cancelled";
            return out;
        }
        if (!sock.receive_all(rhdr.data(), rhdr.size())) {
            if (is_cancelled()) {
                out.cancelled = true;
                out.message = "Cancelled";
            } else {
                out.message = "daemon connection lost mid-request";
            }
            return out;
        }
        auto parsed = Protocol::parse_header(rhdr);
        if (!parsed) {
            out.message = "malformed daemon response";
            return out;
        }
        if (parsed->payload_length > MAX_SERVE_CLIENT_RESPONSE_BYTES ||
            parsed->payload_length > MAX_NETWORK_PAYLOAD) {
            out.message = "oversized daemon frame";
            return out;
        }

        if (parsed->type == MessageType::MSG_SERVE_PROGRESS) {
            if (parsed->payload_length != sizeof(ServeProgress)) {
                out.message = "malformed daemon progress frame";
                return out;
            }
            std::vector<uint8_t> pbuf(parsed->payload_length);
            if (!sock.receive_all(pbuf.data(), pbuf.size())) {
                if (is_cancelled()) {
                    out.cancelled = true;
                    out.message = "Cancelled";
                } else {
                    out.message = "daemon connection lost mid-progress";
                }
                return out;
            }
            if (!Protocol::verify_frame(rhdr.data(), pbuf.data(), pbuf.size())) {
                out.message = "daemon progress frame failed checksum";
                return out;
            }
            ServeProgress sp{};
            std::memcpy(&sp, pbuf.data(), sizeof(sp));
            if (on_progress) {
                on_progress(sp.completed_tiles, sp.total_tiles, sp.stage);
            }
            continue;
        }

        if (parsed->type == MessageType::MSG_SERVE_DATA) {
            std::vector<uint8_t> dbuf(parsed->payload_length);
            if (!dbuf.empty() && !sock.receive_all(dbuf.data(), dbuf.size())) {
                if (is_cancelled()) {
                    out.cancelled = true;
                    out.message = "Cancelled";
                } else {
                    out.message = "daemon connection lost mid-data";
                }
                return out;
            }
            if (!Protocol::verify_frame(rhdr.data(), dbuf.data(), dbuf.size())) {
                out.message = "daemon data frame failed checksum";
                return out;
            }
            continue;
        }

        if (parsed->type != MessageType::MSG_SERVE_RESPONSE ||
            parsed->payload_length < sizeof(ServeResponse) - 8) {
            out.message = "malformed daemon response";
            return out;
        }

        std::vector<uint8_t> rhead(parsed->payload_length);
        if (!sock.receive_all(rhead.data(), rhead.size())) {
            if (is_cancelled()) {
                out.cancelled = true;
                out.message = "Cancelled";
            } else {
                out.message = "truncated daemon response";
            }
            return out;
        }
        if (!Protocol::verify_frame(rhdr.data(), rhead.data(), rhead.size())) {
            out.message = "daemon response failed checksum";
            return out;
        }

        ServeResponse resp{};
        constexpr size_t kLegacyRespSize = sizeof(ServeResponse) - 8;
        std::memcpy(&resp, rhead.data(), kLegacyRespSize);
        size_t resp_bytes = std::min(rhead.size(), sizeof(resp));
        if (rhead.size() == kLegacyRespSize + static_cast<size_t>(resp.out_path_length)) {
            resp_bytes = kLegacyRespSize;
        } else if (resp_bytes > kLegacyRespSize) {
            std::memcpy(reinterpret_cast<uint8_t*>(&resp) + kLegacyRespSize,
                        rhead.data() + kLegacyRespSize,
                        resp_bytes - kLegacyRespSize);
        }
        if (!resp.ok) {
            out.message = bounded_cstr(resp.error, sizeof(resp.error));
            if (out.message.empty()) out.message = "daemon processing failed";
            if (is_cancelled()) out.cancelled = true;
            return out;
        }
        const size_t avail_path = rhead.size() > resp_bytes ? rhead.size() - resp_bytes : 0;
        const size_t path_len = std::min<size_t>(resp.out_path_length, avail_path);
        out.exit_code = 0;
        out.ok = true;
        out.skipped = (resp.skipped != 0);
        out.width = resp.width;
        out.height = resp.height;
        out.channels = resp.channels;
        out.out_path.assign(
            reinterpret_cast<const char*>(rhead.data() + resp_bytes), path_len);
        out.model_name = bounded_cstr(resp.model_name, sizeof(resp.model_name));
        if (out.skipped) {
            out.message = "Skipped (already super-resolved)";
        }
        return out;
    }
}

}  // namespace upix
