#include "network.hpp"
#include "logger.hpp"
#include "wake_signal.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <poll.h>
#endif
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <limits>
#include <mutex>
#include <zlib.h>

namespace upix {

namespace {

constexpr int kTcpKeepaliveIdleSec = 60;
constexpr int kTcpKeepaliveIntervalSec = 10;
[[maybe_unused]] constexpr int kTcpKeepaliveProbeCount = 5;

#ifdef _WIN32

// WinSock lifecycle: one WSAStartup per process, refcount-safe to call from
// any connect/listen path. Windows sockets need it; POSIX is a no-op call.
std::once_flag g_wsa_once;
void ensure_winsock() {
    std::call_once(g_wsa_once, [] {
        WSADATA data{};
        (void)::WSAStartup(MAKEWORD(2, 2), &data);
    });
}

using sock_t = SOCKET;
constexpr sock_t kInvalidSock = INVALID_SOCKET;

auto sock_close(sock_t s) { ::closesocket(s); }

// Map a WSA error to the errno-flavored code NetworkError carries (callers
// branch on EAGAIN / ECONNRESET / EADDRINUSE / ECONNREFUSED / ETIMEDOUT).
auto map_wsa_err(int w) -> int {
    switch (w) {
        case WSAEWOULDBLOCK: return EAGAIN;
        case WSAEINPROGRESS: return EINPROGRESS;
        case WSAEINTR: return EINTR;
        case WSAEBADF: case WSAENOTSOCK: return EBADF;
        case WSAECONNRESET: case WSAECONNABORTED: return ECONNRESET;
        case WSAECONNREFUSED: return ECONNREFUSED;
        case WSAEADDRINUSE: return EADDRINUSE;
        case WSAEACCES: return EACCES;
        case WSAETIMEDOUT: return ETIMEDOUT;
        case WSAENETUNREACH: case WSAENETDOWN: return ENETUNREACH;
        case WSAEINVAL: return EINVAL;
        case WSAEMSGSIZE: return EMSGSIZE;
        case WSAENOTCONN: case WSAESHUTDOWN: return ENOTCONN;
        default: return EIO;
    }
}

auto sock_err() -> int { return map_wsa_err(::WSAGetLastError()); }

// poll() parity (Vista+). WSAPOLLFD mirrors pollfd closely enough for the
// accept loops and the connect deadline.
auto sock_poll(pollfd* fds, int n, int timeout_ms) -> int {
    return ::WSAPoll(fds, static_cast<ULONG>(n), timeout_ms);
}

// Relaxed keepalive parity with the POSIX TCP_KEEPIDLE/INTVL/CNT tuning:
// SIO_KEEPALIVE_VALS carries only (onoff, time_ms, interval_ms) — no probe
// count, Vista+ default count applies. idle=60s, interval=10s.
void apply_tcp_keepalive(sock_t s) {
    BOOL enabled = TRUE;
    (void)::setsockopt(s, SOL_SOCKET, SO_KEEPALIVE,
                       reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    tcp_keepalive ka{};
    ka.onoff = 1;
    ka.keepalivetime = static_cast<u_long>(kTcpKeepaliveIdleSec * 1000);
    ka.keepaliveinterval = static_cast<u_long>(kTcpKeepaliveIntervalSec * 1000);
    DWORD ret = 0;
    (void)::WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0,
                     &ret, nullptr, nullptr);
}

#else  // POSIX

using sock_t = int;
constexpr sock_t kInvalidSock = -1;

auto sock_close(sock_t s) { ::close(s); }
auto sock_err() -> int { return errno; }
auto sock_poll(pollfd* fds, int n, int timeout_ms) -> int {
    return ::poll(fds, static_cast<nfds_t>(n), timeout_ms);
}

void apply_tcp_keepalive(sock_t s) {
    int enabled = 1;
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
#ifdef TCP_KEEPIDLE
    int idle = kTcpKeepaliveIdleSec;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
    int idle = kTcpKeepaliveIdleSec;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    int interval = kTcpKeepaliveIntervalSec;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
#endif
#ifdef TCP_KEEPCNT
    int count = kTcpKeepaliveProbeCount;
    setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
}

#endif  // platform split (WinSock vs POSIX)

// ── Shared socket-option setup (TCP_NODELAY + 1 MB buffers + keepalive) ────
void tune_connected_sock(sock_t s) {
    int flag = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&flag), sizeof(flag));
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &flag, sizeof(flag));
#endif
    int buf_size = 1 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<const char*>(&buf_size), sizeof(buf_size));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&buf_size), sizeof(buf_size));
    apply_tcp_keepalive(s);
}

}  // namespace

// ── Raw primitives (StreamSocket contract) ─────────────────────────────────

#ifdef _WIN32

auto TCPSocket::raw_send_some(const uint8_t* data, size_t size, size_t& sent)
    -> std::optional<NetworkError> {
    const SOCKET s = static_cast<SOCKET>(sock_);
    const int chunk = static_cast<int>(std::min<size_t>(size, static_cast<size_t>(std::numeric_limits<int>::max())));
    const int timeout_ms = send_timeout_ms_.load(std::memory_order_relaxed);
    const bool has_deadline = timeout_ms > 0;
    const auto deadline = has_deadline ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                       : std::chrono::steady_clock::time_point{};

    for (;;) {
        const int n = ::send(s, reinterpret_cast<const char*>(data), chunk, 0);
        if (n != SOCKET_ERROR) {
            sent = static_cast<size_t>(n);
            return std::nullopt;
        }
        const int wsa_err = ::WSAGetLastError();
        if (wsa_err == WSAEINTR) {
            continue;
        }
        if (wsa_err != WSAEWOULDBLOCK) {
            return NetworkError{map_wsa_err(wsa_err), "Send failed"};
        }
        int poll_ms = -1;
        if (has_deadline) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (remaining <= 0) {
                return NetworkError{ETIMEDOUT, "Send timed out"};
            }
            poll_ms = static_cast<int>(std::min<int64_t>(remaining, std::numeric_limits<int>::max()));
        }
        pollfd pfd{};
        pfd.fd = s;
        pfd.events = POLLOUT;
        const int pr = ::WSAPoll(&pfd, 1, poll_ms);
        if (pr == 0) {
            return NetworkError{ETIMEDOUT, "Send timed out"};
        }
        if (pr < 0) {
            const int pe = ::WSAGetLastError();
            if (pe == WSAEINTR) continue;
            return NetworkError{map_wsa_err(pe), "Send poll failed"};
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return NetworkError{EBADF, "Send socket closed"};
        }
    }
}

auto TCPSocket::raw_receive_some(uint8_t* buffer, size_t max_size,
                                 size_t& received)
    -> std::optional<NetworkError> {
    const SOCKET s = static_cast<SOCKET>(sock_);
    const int chunk =
        static_cast<int>(std::min<size_t>(max_size, static_cast<size_t>(std::numeric_limits<int>::max())));
    const int timeout_ms = recv_timeout_ms_.load(std::memory_order_relaxed);
    const bool has_deadline = timeout_ms > 0;
    const auto deadline = has_deadline ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                       : std::chrono::steady_clock::time_point{};

    for (;;) {
        const int n = ::recv(s, reinterpret_cast<char*>(buffer), chunk, 0);
        if (n != SOCKET_ERROR) {
            received = static_cast<size_t>(n);
            return std::nullopt;
        }
        const int wsa_err = ::WSAGetLastError();
        if (wsa_err == WSAEINTR) {
            continue;
        }
        if (wsa_err != WSAEWOULDBLOCK) {
            return NetworkError{map_wsa_err(wsa_err), "Receive failed"};
        }
        int poll_ms = -1;
        if (has_deadline) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (remaining <= 0) {
                return NetworkError{ETIMEDOUT, "Receive timed out"};
            }
            poll_ms = static_cast<int>(std::min<int64_t>(remaining, std::numeric_limits<int>::max()));
        }
        pollfd pfd{};
        pfd.fd = s;
        pfd.events = POLLIN;
        const int pr = ::WSAPoll(&pfd, 1, poll_ms);
        if (pr == 0) {
            return NetworkError{ETIMEDOUT, "Receive timed out"};
        }
        if (pr < 0) {
            const int pe = ::WSAGetLastError();
            if (pe == WSAEINTR) continue;
            return NetworkError{map_wsa_err(pe), "Receive poll failed"};
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return NetworkError{EBADF, "Receive socket closed"};
        }
    }
}

void TCPSocket::raw_wake() {
    shutdown_requested_.store(true, std::memory_order_release);
    (void)::shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
    if (read_event_ != nullptr) {
        (void)::WSASetEvent(reinterpret_cast<WSAEVENT>(read_event_));
    }
}

void TCPSocket::raw_close() {
    if (read_event_ != nullptr) {
        (void)::WSAEventSelect(static_cast<SOCKET>(sock_), nullptr, 0);
        ::WSACloseEvent(reinterpret_cast<WSAEVENT>(read_event_));
        read_event_ = nullptr;
    }
    shutdown_requested_.store(false, std::memory_order_release);
    recv_timeout_ms_.store(-1, std::memory_order_relaxed);
    send_timeout_ms_.store(-1, std::memory_order_relaxed);
    sock_close(static_cast<SOCKET>(sock_));
}

#else

auto TCPSocket::raw_send_some(const uint8_t* data, size_t size, size_t& sent)
    -> std::optional<NetworkError> {
    return fd_send_some(static_cast<int>(sock_), data, size, sent);
}

auto TCPSocket::raw_receive_some(uint8_t* buffer, size_t max_size,
                                 size_t& received)
    -> std::optional<NetworkError> {
    return fd_receive_some(static_cast<int>(sock_), buffer, max_size, received);
}

void TCPSocket::raw_wake() {
    ::shutdown(static_cast<int>(sock_), SHUT_RDWR);
}

void TCPSocket::raw_close() {
    ::close(static_cast<int>(sock_));
}

#endif

TCPSocket::TCPSocket() = default;

TCPSocket::~TCPSocket() {
    close();
}

TCPSocket::TCPSocket(TCPSocket&& other) noexcept
    : StreamSocket(std::move(other)), peer_address_(std::move(other.peer_address_)), peer_port_(other.peer_port_)
#ifdef _WIN32
      ,
      read_event_(other.read_event_), shutdown_requested_(other.shutdown_requested_.load(std::memory_order_relaxed)),
      recv_timeout_ms_(other.recv_timeout_ms_.load(std::memory_order_relaxed)),
      send_timeout_ms_(other.send_timeout_ms_.load(std::memory_order_relaxed))
#endif
{
    // Note: tx_mutex_/rx_mutex_ are default-constructed (mutexes are non-movable).
    // The moved-from socket is left in a closed state.
    other.peer_port_ = 0;
#ifdef _WIN32
    other.read_event_ = nullptr;
    other.shutdown_requested_.store(false, std::memory_order_relaxed);
    other.recv_timeout_ms_.store(-1, std::memory_order_relaxed);
    other.send_timeout_ms_.store(-1, std::memory_order_relaxed);
#endif
}

TCPSocket& TCPSocket::operator=(TCPSocket&& other) noexcept {
    if (this != &other) {
        close();
        // Direction locks intentionally not moved; lock other's mutexes to read its state.
        std::lock_guard<std::recursive_mutex> other_tx(other.tx_mutex_);
        std::lock_guard<std::recursive_mutex> other_rx(other.rx_mutex_);
        take_handle_from(other);
        peer_address_ = std::move(other.peer_address_);
        peer_port_ = other.peer_port_;
        other.peer_port_ = 0;
#ifdef _WIN32
        read_event_ = other.read_event_;
        other.read_event_ = nullptr;
        shutdown_requested_.store(other.shutdown_requested_.exchange(false, std::memory_order_relaxed),
                                  std::memory_order_relaxed);
        recv_timeout_ms_.store(other.recv_timeout_ms_.exchange(-1, std::memory_order_relaxed),
                               std::memory_order_relaxed);
        send_timeout_ms_.store(other.send_timeout_ms_.exchange(-1, std::memory_order_relaxed),
                               std::memory_order_relaxed);
#endif
    }
    return *this;
}

auto TCPSocket::connect(const std::string& host, uint16_t port) -> std::expected<void, NetworkError> {
    close();
#ifdef _WIN32
    ensure_winsock();
#endif

    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSock) {
        return std::unexpected(NetworkError{sock_err(), "Failed to create socket"});
    }

    tune_connected_sock(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) <= 0) {
        sock_close(s);
        return std::unexpected(NetworkError{sock_err(), "Invalid address"});
    }

    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int e = sock_err();
        sock_close(s);
        return std::unexpected(NetworkError{e, "Connection failed"});
    }

    sock_ = static_cast<intptr_t>(s);
    peer_address_ = host;
    peer_port_ = port;
    return {};
}

bool TCPSocket::connect_with_timeout(const std::string& host, uint16_t port, int timeout_ms) {
    close();
#ifdef _WIN32
    ensure_winsock();
#endif

    // AF_UNSPEC + AI_ADDRCONFIG: resolve to every family configured on this
    // host, so IPv6 literals and DNS names work, unlike the inet_pton(AF_INET)
    // path in connect(). Numeric literals are unaffected by AI_ADDRCONFIG.
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
#ifdef AI_ADDRCONFIG
    hints.ai_flags = AI_ADDRCONFIG;
#endif

    addrinfo* candidates = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &candidates) != 0 || candidates == nullptr) {
        return false;
    }

    // One deadline shared by all candidate addresses so a host with many
    // A/AAAA records cannot multiply the timeout.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);

    for (addrinfo* ai = candidates; ai != nullptr; ai = ai->ai_next) {
        const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining_ms <= 0) {
            break;
        }

        sockaddr_storage addr{};
        if (ai->ai_addrlen > sizeof(addr)) {
            continue;
        }
        std::memcpy(&addr, ai->ai_addr, ai->ai_addrlen);
        if (ai->ai_family == AF_INET) {
            reinterpret_cast<sockaddr_in*>(&addr)->sin_port = htons(port);
        } else if (ai->ai_family == AF_INET6) {
            reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port = htons(port);
        } else {
            continue;
        }

        sock_t fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == kInvalidSock) {
            continue;
        }

        // Non-blocking for the connect phase only, so the poll can bound it.
#ifdef _WIN32
            u_long nonblocking = 1;
            const bool flags_saved = ::ioctlsocket(fd, FIONBIO, &nonblocking) == 0;
#else
        const int saved_flags = ::fcntl(fd, F_GETFL, 0);
        const bool flags_saved = saved_flags >= 0;
        if (flags_saved) {
            ::fcntl(fd, F_SETFL, saved_flags | O_NONBLOCK);
        }
#endif

        const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr),
                                 static_cast<socklen_t>(ai->ai_addrlen));
        bool connected = rc == 0;
        if (!connected) {
            const int e = sock_err();
#ifdef _WIN32
            if (e == EINPROGRESS || e == EAGAIN) {
#else
            if (e == EINPROGRESS) {
#endif
                pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                for (;;) {
                    const int pr = sock_poll(&pfd, 1, static_cast<int>(remaining_ms));
                    if (pr < 0) {
                        if (sock_err() == EINTR) continue;
                        break;
                    }
                    if (pr == 0) {
                        break;  // timed out
                    }
                    int so_error = 0;
                    socklen_t optlen = sizeof(so_error);
                    connected = ::getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                             reinterpret_cast<char*>(&so_error),
                                             &optlen) == 0 && so_error == 0;
                    break;
                }
            }
        }

        if (connected) {
#ifdef _WIN32
            u_long blocking = 0;
            if (flags_saved) ::ioctlsocket(fd, FIONBIO, &blocking);
#else
            if (flags_saved) {
                ::fcntl(fd, F_SETFL, saved_flags);  // restore blocking mode
            }
#endif
            ::freeaddrinfo(candidates);

            sock_ = static_cast<intptr_t>(fd);
            tune_connected_sock(fd);
            peer_address_ = host;
            peer_port_ = port;
            return true;
        }
        sock_close(fd);
    }

    ::freeaddrinfo(candidates);
    return false;
}

void TCPSocket::set_timeout(int timeout_ms) {
    if (sock_ < 0) return;
#ifdef _WIN32
    const int normalized = timeout_ms <= 0 ? -1 : timeout_ms;
    recv_timeout_ms_.store(normalized, std::memory_order_relaxed);
    send_timeout_ms_.store(normalized, std::memory_order_relaxed);
    const DWORD ms = timeout_ms <= 0 ? 0 : static_cast<DWORD>(timeout_ms);
    setsockopt(static_cast<SOCKET>(sock_), SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&ms), sizeof(ms));
    setsockopt(static_cast<SOCKET>(sock_), SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    setsockopt(static_cast<int>(sock_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(static_cast<int>(sock_), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

void TCPSocket::set_recv_timeout(int timeout_ms) {
    if (sock_ < 0) return;
#ifdef _WIN32
    const int normalized = timeout_ms <= 0 ? -1 : timeout_ms;
    recv_timeout_ms_.store(normalized, std::memory_order_relaxed);
    const DWORD ms = timeout_ms <= 0 ? 0 : static_cast<DWORD>(timeout_ms);
    setsockopt(static_cast<SOCKET>(sock_), SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    setsockopt(static_cast<int>(sock_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

auto TCPSocket::wait_readable(const WakeSignal& wake, int timeout_ms) -> WaitResult {
#ifdef _WIN32
    return wait_readable(wake.valid() ? wake.handle() : nullptr, timeout_ms);
#else
    return wait_readable(wake.valid() ? wake.fd() : -1, timeout_ms);
#endif
}

auto TCPSocket::wait_readable(int timeout_ms) -> WaitResult {
#ifdef _WIN32
    return wait_readable(static_cast<void*>(nullptr), timeout_ms);
#else
    return wait_readable(-1, timeout_ms);
#endif
}

#ifdef _WIN32
auto TCPSocket::wait_readable(void* wake_event, int timeout_ms) -> WaitResult {
    std::lock_guard<std::recursive_mutex> lock(rx_mutex_);
    if (sock_ < 0) {
        return WaitResult::Error;
    }
    const SOCKET s = static_cast<SOCKET>(sock_);

    if (read_event_ == nullptr) {
        WSAEVENT ev = ::WSACreateEvent();
        if (ev == WSA_INVALID_EVENT) {
            return WaitResult::Error;
        }
        if (::WSAEventSelect(s, ev, FD_READ | FD_CLOSE) == SOCKET_ERROR) {
            ::WSACloseEvent(ev);
            return WaitResult::Error;
        }
        std::lock_guard<std::mutex> wake_lk(wake_mutex_);
        read_event_ = ev;
    }

    WSAEVENT events[2]{};
    DWORD count = 0;
    if (wake_event != nullptr) {
        events[count++] = reinterpret_cast<WSAEVENT>(wake_event);
    }
    const DWORD read_idx = count;
    events[count++] = reinterpret_cast<WSAEVENT>(read_event_);

    const bool has_deadline = timeout_ms > 0;
    const auto deadline = has_deadline ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                       : std::chrono::steady_clock::time_point{};

    for (;;) {
        // Check wake handle first (matches POSIX priority over socket events).
        if (wake_event != nullptr) {
            const DWORD wr = ::WSAWaitForMultipleEvents(1, &events[0], FALSE, 0, FALSE);
            if (wr == WSA_WAIT_EVENT_0) {
                return WaitResult::Wakeup;
            }
            if (wr == WSA_WAIT_FAILED) {
                return WaitResult::Error;
            }
        }
        if (shutdown_requested_.load(std::memory_order_acquire)) {
            return WaitResult::Readable;
        }

        // Non-blocking readability probe catches data/EOF already sitting in
        // the kernel buffer and filters stale FD_READ notifications.
        pollfd pfd{};
        pfd.fd = s;
        pfd.events = POLLIN;
        const int pr = ::WSAPoll(&pfd, 1, 0);
        if (pr < 0) {
            return WaitResult::Error;
        }
        if (pr > 0) {
            if ((pfd.revents & POLLNVAL) != 0) {
                return WaitResult::Error;
            }
            if ((pfd.revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
                return WaitResult::Readable;
            }
        }

        DWORD wait_ms = WSA_INFINITE;
        if (timeout_ms == 0) {
            return WaitResult::Timeout;
        }
        if (has_deadline) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (remaining <= 0) {
                return WaitResult::Timeout;
            }
            wait_ms = static_cast<DWORD>(std::min<int64_t>(remaining, static_cast<int64_t>(WSA_INFINITE - 1)));
        }

        const DWORD w = ::WSAWaitForMultipleEvents(count, events, FALSE, wait_ms, FALSE);
        if (w == WSA_WAIT_TIMEOUT) {
            return WaitResult::Timeout;
        }
        if (w == WSA_WAIT_FAILED) {
            return WaitResult::Error;
        }
        if (wake_event != nullptr && w == WSA_WAIT_EVENT_0) {
            return WaitResult::Wakeup;
        }
        if (w != WSA_WAIT_EVENT_0 + read_idx) {
            return WaitResult::Error;
        }

        WSANETWORKEVENTS ne{};
        if (::WSAEnumNetworkEvents(s, reinterpret_cast<WSAEVENT>(read_event_), &ne) == SOCKET_ERROR) {
            return WaitResult::Error;
        }
        if (shutdown_requested_.load(std::memory_order_acquire)) {
            return WaitResult::Readable;
        }
        if ((ne.lNetworkEvents & FD_CLOSE) != 0) {
            return WaitResult::Readable;
        }
        if ((ne.lNetworkEvents & FD_READ) != 0 && ne.iErrorCode[FD_READ_BIT] != 0) {
            return WaitResult::Readable;
        }
        // Loop back to verify readability with WSAPoll(0) (ignores stale
        // FD_READ edges whose bytes were already drained by recv()).
    }
}
#else
auto TCPSocket::wait_readable(int wake_fd, int timeout_ms) -> WaitResult {
    std::lock_guard<std::recursive_mutex> lock(rx_mutex_);
    if (sock_ < 0) {
        return WaitResult::Error;
    }

    pollfd fds[2]{};
    fds[0].fd = static_cast<int>(sock_);
    fds[0].events = POLLIN;
    nfds_t nfds = 1;
    if (wake_fd >= 0) {
        fds[1].fd = wake_fd;
        fds[1].events = POLLIN;
        nfds = 2;
    }

    const bool has_deadline = timeout_ms > 0;
    const auto deadline = has_deadline
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
        : std::chrono::steady_clock::time_point{};
    int poll_timeout = timeout_ms < 0 ? -1 : timeout_ms;

    for (;;) {
        fds[0].revents = 0;
        fds[1].revents = 0;
        const int pr = ::poll(fds, nfds, poll_timeout);
        if (pr < 0) {
            if (errno == EINTR) {
                if (has_deadline) {
                    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now()).count();
                    if (remaining <= 0) {
                        return WaitResult::Timeout;
                    }
                    poll_timeout = static_cast<int>(
                        std::min<int64_t>(remaining, std::numeric_limits<int>::max()));
                }
                continue;
            }
            return WaitResult::Error;
        }
        if (pr == 0) {
            return WaitResult::Timeout;
        }
        if (nfds == 2 && (fds[1].revents & POLLNVAL) != 0) {
            return WaitResult::Error;
        }
        if (nfds == 2 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
            return WaitResult::Wakeup;
        }
        if ((fds[0].revents & POLLNVAL) != 0) {
            return WaitResult::Error;
        }
        if ((fds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
            return WaitResult::Readable;
        }
        return WaitResult::Error;
    }
}
#endif

void TCPSocket::close() {
    close_fd();
}

void TCPSocket::shutdown() {
    // SHUT_RDWR parity, never close(): the handle stays owned by this object
    // (a recycled number must never be reachable through a live TCPSocket),
    // while every blocking recv/send/wait_readable on it returns immediately.
    // Deliberately lock-free w.r.t. tx_mutex_/rx_mutex_ — shutdown_wake()
    // serializes only on wake_mutex_ (which never spans blocking I/O).
    shutdown_wake();
}

TCPServer::TCPServer() = default;

TCPServer::~TCPServer() {
    stop();
}

auto TCPServer::listen(uint16_t port, int backlog) -> std::expected<void, NetworkError> {
    stop();
#ifdef _WIN32
    ensure_winsock();
#endif

    sock_t fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kInvalidSock) {
        return std::unexpected(NetworkError{sock_err(), "Failed to create socket"});
    }

#ifdef _WIN32
    // SO_REUSEADDR on Windows allows hijacking a port another socket is
    // BOUND to (not merely TIME_WAIT); skip it — fresh listeners rarely
    // race TIME_WAIT for an ephemeral coordinator port, and refusal is the
    // safer failure.
#else
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int e = sock_err();
        sock_close(fd);
        return std::unexpected(NetworkError{e, "Bind failed"});
    }

    if (::listen(fd, backlog) < 0) {
        const int e = sock_err();
        sock_close(fd);
        return std::unexpected(NetworkError{e, "Listen failed"});
    }

#ifdef _WIN32
    WSAEVENT accept_ev = ::WSACreateEvent();
    WSAEVENT wake_ev = ::WSACreateEvent();
    if (accept_ev == WSA_INVALID_EVENT || wake_ev == WSA_INVALID_EVENT ||
        ::WSAEventSelect(fd, accept_ev, FD_ACCEPT | FD_CLOSE) == SOCKET_ERROR) {
        const int e = sock_err();
        if (accept_ev != WSA_INVALID_EVENT) ::WSACloseEvent(accept_ev);
        if (wake_ev != WSA_INVALID_EVENT) ::WSACloseEvent(wake_ev);
        sock_close(fd);
        return std::unexpected(NetworkError{e, "Failed to initialize server wake events"});
    }
    {
        std::lock_guard<std::mutex> fd_lk(fd_mutex_);
        std::lock_guard<std::mutex> wake_lk(wake_mutex_);
        server_socket_ = static_cast<intptr_t>(fd);
        port_ = port;
        accept_event_ = accept_ev;
        wake_event_ = wake_ev;
    }
#else
    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
        const int e = errno;
        sock_close(fd);
        return std::unexpected(NetworkError{e, "Failed to create wake pipe"});
    }
    for (int pfd : pipe_fds) {
        const int fd_flags = ::fcntl(pfd, F_GETFD);
        if (fd_flags >= 0) {
            (void)::fcntl(pfd, F_SETFD, fd_flags | FD_CLOEXEC);
        }
        const int fl_flags = ::fcntl(pfd, F_GETFL);
        if (fl_flags >= 0) {
            (void)::fcntl(pfd, F_SETFL, fl_flags | O_NONBLOCK);
        }
    }
    {
        std::lock_guard<std::mutex> fd_lk(fd_mutex_);
        std::lock_guard<std::mutex> wake_lk(wake_mutex_);
        server_socket_ = static_cast<intptr_t>(fd);
        port_ = port;
        wake_pipe_[0] = pipe_fds[0];
        wake_pipe_[1] = pipe_fds[1];
    }
#endif
    return {};
}

auto TCPServer::accept() -> std::expected<std::unique_ptr<TCPSocket>, NetworkError> {
    // Held across wait+accept: a concurrent stop() from another thread must
    // not close the descriptor while it is in (or about to enter) a syscall —
    // the fd number could then be reused by an unrelated open() and accepted
    // as if it were this listener. wake() does not acquire fd_mutex_, so a
    // shutdown caller can interrupt this wait immediately.
    std::lock_guard<std::mutex> fd_lock(fd_mutex_);
    if (server_socket_ < 0) {
        return std::unexpected(NetworkError{EBADF, "Server not listening"});
    }
    const sock_t listener = static_cast<sock_t>(server_socket_);

    sockaddr_in client_addr{};
    socklen_t addr_len = sizeof(client_addr);
    sock_t client_socket = kInvalidSock;

#ifdef _WIN32
    WSAEVENT events[2] = {
        reinterpret_cast<WSAEVENT>(accept_event_),
        reinterpret_cast<WSAEVENT>(wake_event_),
    };
    for (;;) {
        const DWORD w = ::WSAWaitForMultipleEvents(2, events, FALSE, WSA_INFINITE, FALSE);
        if (w == WSA_WAIT_FAILED) {
            return std::unexpected(NetworkError{sock_err(), "WSAWaitForMultipleEvents failed"});
        }
        if (w == WSA_WAIT_EVENT_0 + 1) {
            (void)::WSAResetEvent(events[1]);
            return std::unexpected(NetworkError{EAGAIN, "Accept woken"});
        }
        if (w != WSA_WAIT_EVENT_0) {
            return std::unexpected(NetworkError{EIO, "Unexpected wait result"});
        }
        WSANETWORKEVENTS ne{};
        if (::WSAEnumNetworkEvents(listener, events[0], &ne) == SOCKET_ERROR) {
            return std::unexpected(NetworkError{sock_err(), "WSAEnumNetworkEvents failed"});
        }
        if ((ne.lNetworkEvents & FD_CLOSE) != 0 && (ne.lNetworkEvents & FD_ACCEPT) == 0) {
            return std::unexpected(NetworkError{ECONNABORTED, "Listen socket no longer usable"});
        }
        addr_len = sizeof(client_addr);
        client_socket = ::accept(listener,
                                 reinterpret_cast<sockaddr*>(&client_addr),
                                 &addr_len);
        if (client_socket == kInvalidSock) {
            if (::WSAGetLastError() == WSAEWOULDBLOCK) {
                continue;
            }
            return std::unexpected(NetworkError{sock_err(), "Accept failed"});
        }
        // WSAEventSelect puts the listener in non-blocking mode, which
        // accepted sockets inherit on Windows; restore blocking mode.
        u_long blocking = 0;
        (void)::ioctlsocket(client_socket, FIONBIO, &blocking);
        break;
    }
#else
    pollfd pfds[2]{};
    pfds[0].fd = listener;
    pfds[0].events = POLLIN;
    pfds[1].fd = wake_pipe_[0];
    pfds[1].events = POLLIN;
    const nfds_t nfds = wake_pipe_[0] >= 0 ? 2 : 1;
    for (;;) {
        const int pr = sock_poll(pfds, static_cast<int>(nfds), -1);
        if (pr < 0) {
            if (sock_err() == EINTR) continue;
            return std::unexpected(NetworkError{sock_err(), "Poll failed"});
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            // Drain all buffered wake bytes so the pipe never stays readable
            // and spins on a subsequent accept().
            uint8_t drain[64];
            while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
            return std::unexpected(NetworkError{EAGAIN, "Accept woken"});
        }
        // The listener is only readable when a connection is pending; anything
        // else (POLLNVAL after an external close, POLLERR/POLLHUP) means the
        // descriptor is gone and accept must not be called on it.
        if ((pfds[0].revents & POLLIN) == 0) {
            return std::unexpected(
                NetworkError{ECONNABORTED, "Listen socket no longer usable"});
        }
        break;
    }

    client_socket = ::accept(listener,
                             reinterpret_cast<sockaddr*>(&client_addr),
                             &addr_len);
    if (client_socket == kInvalidSock) {
        return std::unexpected(NetworkError{sock_err(), "Accept failed"});
    }
#endif

    auto socket = std::make_unique<TCPSocket>();
    socket->sock_ = static_cast<intptr_t>(client_socket);
    socket->peer_address_ = std::string(INET_ADDRSTRLEN, '\0');
    inet_ntop(AF_INET, &client_addr.sin_addr,
              socket->peer_address_.data(), INET_ADDRSTRLEN);
    socket->peer_address_.resize(std::strlen(socket->peer_address_.c_str()));
    socket->peer_port_ = ntohs(client_addr.sin_port);

    tune_connected_sock(client_socket);

    return socket;
}

void TCPServer::wake() {
    std::lock_guard<std::mutex> wake_lk(wake_mutex_);
#ifdef _WIN32
    if (wake_event_ != nullptr) {
        (void)::WSASetEvent(reinterpret_cast<WSAEVENT>(wake_event_));
    }
#else
    if (wake_pipe_[1] >= 0) {
        const uint8_t b = 1;
        const ssize_t n = ::write(wake_pipe_[1], &b, 1);
        (void)n;
    }
#endif
}

void TCPServer::stop() {
    // Wake any thread currently parked in accept() before taking fd_mutex_.
    wake();
    std::lock_guard<std::mutex> fd_lk(fd_mutex_);
    std::lock_guard<std::mutex> wake_lk(wake_mutex_);
    if (server_socket_ >= 0) {
        sock_close(static_cast<sock_t>(server_socket_));
        server_socket_ = -1;
    }
#ifdef _WIN32
    if (accept_event_ != nullptr) {
        ::WSACloseEvent(reinterpret_cast<WSAEVENT>(accept_event_));
        accept_event_ = nullptr;
    }
    if (wake_event_ != nullptr) {
        ::WSACloseEvent(reinterpret_cast<WSAEVENT>(wake_event_));
        wake_event_ = nullptr;
    }
#else
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
#endif
    port_ = 0;
}

namespace network_utils {

std::vector<std::string> get_local_addresses() {
    std::vector<std::string> addresses;
#ifdef _WIN32
    ensure_winsock();
    // GetAdaptersAddresses parity of the POSIX getifaddrs walk: collect the
    // unicast IPv4 of every non-loopback Up interface.
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST |
                                           GAA_FLAG_SKIP_MULTICAST |
                                           GAA_FLAG_SKIP_DNS_SERVER,
                               nullptr, adapters, &size) == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    }
    if (::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST |
                                           GAA_FLAG_SKIP_MULTICAST |
                                           GAA_FLAG_SKIP_DNS_SERVER,
                               nullptr, adapters, &size) != NO_ERROR) {
        return addresses;
    }
    for (auto* a = adapters; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        for (auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN] = {};
            ::inet_ntop(AF_INET,
                        &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr,
                        ip, sizeof(ip));
            addresses.push_back(ip);
        }
    }
#else
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == 0) {
        for (ifaddrs* p = ifa; p != nullptr; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) {
                continue;
            }
            // Use interface flags rather than "lo" name so macOS/BSD loopback ("lo0")
            // and inactive interfaces are excluded too.
            if ((p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_UP)) {
                continue;
            }
            char buf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET,
                     &reinterpret_cast<sockaddr_in*>(p->ifa_addr)->sin_addr,
                     buf, sizeof(buf));
            std::string name = p->ifa_name ? p->ifa_name : "";
            if (name.find("docker") == std::string::npos) {
                addresses.push_back(buf);
            }
        }
        freeifaddrs(ifa);
    }
#endif
    return addresses;
}

// Standard CRC-32 (IEEE 802.3) — identical to the former hand-rolled table.
// zlib ships this exact algorithm and is already linked (transitively via libpng).
uint32_t crc32(const void* data, size_t size) {
    return static_cast<uint32_t>(
        ::crc32(0L, static_cast<const Bytef*>(data), static_cast<uInt>(size)));
}

} // namespace network_utils

} // namespace upix
