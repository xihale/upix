#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <memory>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <expected>
#include "network_error.hpp"  // NetworkError
#include "stream_socket.hpp"

namespace upix {

class WakeSignal;

// Maximum payload size for network messages (100 MB).
inline constexpr uint32_t MAX_NETWORK_PAYLOAD = 100 * 1024 * 1024;

// Basic TCP socket wrapper. Framing I/O (send/receive and their _all
// variants) plus the handle and I/O lock live in StreamSocket.
class TCPSocket : public StreamSocket {
public:
    TCPSocket();
    ~TCPSocket();

    friend class TCPServer;

    // No copy
    TCPSocket(const TCPSocket&) = delete;
    TCPSocket& operator=(const TCPSocket&) = delete;

    // Move
    TCPSocket(TCPSocket&& other) noexcept;
    TCPSocket& operator=(TCPSocket&& other) noexcept;

    // Connect to a server
    auto connect(const std::string& host, uint16_t port) -> std::expected<void, NetworkError>;

    // Connect with a bounded timeout: non-blocking connect + poll, then
    // restore blocking mode on success. Host resolution goes through
    // getaddrinfo (AF_UNSPEC + AI_ADDRCONFIG), so IPv6 literals and
    // hostnames work, unlike the IPv4-only connect() above; every candidate
    // address is tried until the shared deadline. Returns false on
    // timeout/failure (no error detail — callers log host:port).
    bool connect_with_timeout(const std::string& host, uint16_t port, int timeout_ms);

    // Set timeout (milliseconds)
    void set_timeout(int timeout_ms);

    // Set ONLY the receive (SO_RCVTIMEO) timeout, leaving the send timeout
    // untouched. Used by the receive-poll loops that multiplex one connection
    // between a reader thread and a sender thread: the reader polls with a
    // short timeout so it can re-check its wake flags between frames, while
    // concurrent response sends keep the generous full timeout for large
    // transfers (shrinking SO_SNDTIMEO would abort big sends on a peer that
    // merely stalled for a moment).
    void set_recv_timeout(int timeout_ms);

    enum class WaitResult {
        Readable, // Socket has data, EOF, or an error condition
        Wakeup,   // Wake handle became signaled (eventfd/pipe/WSAEVENT)
        Timeout,  // timeout_ms elapsed with no event
        Error,    // Socket is closed or wait failed
    };

    // Block until this socket is readable (data, EOF, or error), the wake
    // signal fires, or `timeout_ms` expires (< 0 waits indefinitely, 0 polls
    // without blocking). Acquires rx_mutex_ only, leaving tx_mutex_ free for
    // concurrent sends.
    auto wait_readable(const WakeSignal& wake, int timeout_ms) -> WaitResult;
    auto wait_readable(int timeout_ms) -> WaitResult;

#ifdef _WIN32
    // Windows low-level wait_readable using WSAEventSelect + WSAWaitForMultipleEvents.
    // `wake_event` is an optional manual-reset WSAEVENT (nullptr = socket only).
    auto wait_readable(void* wake_event, int timeout_ms) -> WaitResult;
#else
    // POSIX low-level wait_readable using poll() (kept for Android JNI callers
    // passing a raw eventfd). Retries EINTR while adjusting remaining timeout.
    auto wait_readable(int wake_fd, int timeout_ms) -> WaitResult;
#endif

    // Close connection
    void close();

    [[nodiscard]] auto handle() const -> intptr_t { return sock_; }

    // Announce shutdown in both directions of a live connection WITHOUT
    // releasing the descriptor: a thread parked in recv()/receive_all() sees
    // EOF and a thread parked in send()/send_all() fails, instead of waiting
    // out its SO_RCVTIMEO/SO_SNDTIMEO. This is what lets a shutdown path wake
    // a session handler whose peer went silent (the handler then unwinds and
    // the socket is closed by its owner as usual).
    //
    // Lifetime contract: no I/O lock is taken here — the very calls that must
    // be interrupted are the ones holding them — so the descriptor is only
    // touched while the caller has established that the socket object is
    // alive. Callers therefore hand out the pointer under a lock that the
    // owner also takes before it destroys the socket (Coordinator's session
    // wake handles do this), which is also what keeps this from ever acting
    // on a descriptor number that has been closed and recycled.
    void shutdown();

private:
    // StreamSocket raw primitives (see stream_socket.hpp).
    auto raw_send_some(const uint8_t* data, size_t size, size_t& sent)
        -> std::optional<NetworkError> override;
    auto raw_receive_some(uint8_t* buffer, size_t max_size, size_t& received)
        -> std::optional<NetworkError> override;
    void raw_wake() override;
    void raw_close() override;

    std::string peer_address_;
    uint16_t peer_port_ = 0;
#ifdef _WIN32
    // Lazily bound via WSAEventSelect(FD_READ | FD_CLOSE) on first
    // wait_readable(); owned by this socket and closed in raw_close().
    // Written under wake_mutex_ so shutdown()/raw_wake() can safely signal it.
    void* read_event_ = nullptr;
    std::atomic<bool> shutdown_requested_{false};
    // Mirror of SO_RCVTIMEO / SO_SNDTIMEO (-1 = infinite) so raw_send_some /
    // raw_receive_some can honor timeouts via WSAPoll once WSAEventSelect puts
    // the socket into non-blocking mode.
    std::atomic<int> recv_timeout_ms_{-1};
    std::atomic<int> send_timeout_ms_{-1};
#endif
};

// TCP Server
class TCPServer {
public:
    TCPServer();
    ~TCPServer();

    // No copy
    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    // Start listening on port
    auto listen(uint16_t port, int backlog = 10) -> std::expected<void, NetworkError>;

    auto accept() -> std::expected<std::unique_ptr<TCPSocket>, NetworkError>;

    // Wake a thread blocked in accept() without closing the listener socket.
    // Safe to call concurrently with accept().
    void wake();

    // Stop server
    void stop();

private:
    // SOCKET on Windows (HANDLE-width), fd on POSIX — -1 = closed.
    intptr_t server_socket_ = -1;
    uint16_t port_ = 0;
#ifdef _WIN32
    void* accept_event_ = nullptr;
    void* wake_event_ = nullptr;
#else
    int wake_pipe_[2] = {-1, -1};
#endif
    // Guards server_socket_ across listen()/accept()/stop(). It exists so a
    // stop()/destructor close can never land between accept()'s wait and its
    // ::accept(), where the descriptor would be closed — and its number reused
    // by an unrelated open() — mid-call. accept() holds it while waiting on
    // the listener and wake primitive; wake() uses wake_mutex_ instead so it
    // can unblock accept() immediately without contending on fd_mutex_.
    mutable std::mutex fd_mutex_;
    // Guards the wake write-end / event across wake(), listen(), and stop().
    // Lock order when both are needed (listen/stop): fd_mutex_ -> wake_mutex_.
    mutable std::mutex wake_mutex_;
};

// Network utilities
namespace network_utils {
    // Get local IP addresses
    std::vector<std::string> get_local_addresses();

    // CRC32 (zlib-backed)
    uint32_t crc32(const void* data, size_t size);
}

} // namespace upix
