// Cross-platform TCPSocket::wait_readable tests: blocking until data arrives,
// immediate wakeup via WakeSignal (eventfd on Linux, pipe on macOS/BSD,
// manual-reset WSAEVENT on Windows), finite timeout expiration, peer
// disconnect handling, concurrent full-duplex sends (including large buffers
// that fill the kernel send buffer), and POSIX raw wake_fd compatibility.
#include "utils/network.hpp"
#include "utils/wake_signal.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace upix;

namespace {

int g_failures = 0;

auto current_pid() -> uint32_t {
#ifdef _WIN32
    return static_cast<uint32_t>(::_getpid());
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

struct LoopbackPair {
    TCPSocket client;
    std::unique_ptr<TCPSocket> peer;
    bool ok = false;
};

auto make_loopback_pair(uint16_t seed_offset) -> LoopbackPair {
    LoopbackPair pair;
    TCPServer server;
    const uint16_t base = static_cast<uint16_t>(35000 + ((current_pid() * 37u + seed_offset) % 20000u));
    uint16_t bound_port = 0;
    for (uint16_t i = 0; i < 64; ++i) {
        const uint16_t candidate = static_cast<uint16_t>(base + i);
        if (server.listen(candidate).has_value()) {
            bound_port = candidate;
            break;
        }
    }
    if (bound_port == 0) {
        return pair;
    }

    std::atomic<bool> accepted{false};
    std::jthread accept_thread([&] {
        for (int attempt = 0; attempt < 20; ++attempt) {
            auto res = server.accept();
            if (res.has_value()) {
                pair.peer = std::move(*res);
                accepted.store(true);
                return;
            }
            if (res.error().code != EAGAIN) {
                return;
            }
        }
    });

    if (!pair.client.connect("127.0.0.1", bound_port).has_value()) {
        server.stop();
        accept_thread.join();
        return pair;
    }
    accept_thread.join();
    server.stop();
    pair.ok = accepted.load() && pair.peer != nullptr;
    return pair;
}

void check_keepalive_options(intptr_t handle, const char* label) {
    check(handle >= 0, (std::string(label) + ": valid socket handle").c_str());
    if (handle < 0) return;

#ifdef _WIN32
    const SOCKET fd = static_cast<SOCKET>(handle);
    BOOL keepalive = FALSE;
    int len = sizeof(keepalive);
    check(::getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<char*>(&keepalive), &len) == 0 &&
              keepalive != FALSE,
          (std::string(label) + ": SO_KEEPALIVE enabled").c_str());
#else
    const int fd = static_cast<int>(handle);
    int keepalive = 0;
    socklen_t len = sizeof(keepalive);
    check(::getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &len) == 0 && keepalive != 0,
          (std::string(label) + ": SO_KEEPALIVE enabled").c_str());

#ifdef TCP_KEEPIDLE
    int idle = 0;
    len = sizeof(idle);
    check(::getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, &len) == 0 && idle == 60,
          (std::string(label) + ": TCP_KEEPIDLE == 60").c_str());
#elif defined(TCP_KEEPALIVE)
    int idle = 0;
    len = sizeof(idle);
    check(::getsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, &len) == 0 && idle == 60,
          (std::string(label) + ": TCP_KEEPALIVE == 60").c_str());
#endif

#ifdef TCP_KEEPINTVL
    int interval = 0;
    len = sizeof(interval);
    check(::getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, &len) == 0 && interval == 10,
          (std::string(label) + ": TCP_KEEPINTVL == 10").c_str());
#endif

#ifdef TCP_KEEPCNT
    int count = 0;
    len = sizeof(count);
    check(::getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, &len) == 0 && count == 5,
          (std::string(label) + ": TCP_KEEPCNT == 5").c_str());
#endif
#endif
}

}  // namespace

int main() {
    // 1. Blocks until socket data arrives, then reads the payload cleanly.
    {
        auto pair = make_loopback_pair(0);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (data test)");
        if (pair.ok && wake.valid()) {
            const char msg[] = "ping";
            std::jthread sender([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(80));
                (void)pair.peer->send_all(msg, sizeof(msg) - 1);
            });

            const auto start = std::chrono::steady_clock::now();
            const auto wr = pair.client.wait_readable(wake, -1);
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();

            check(wr == TCPSocket::WaitResult::Readable,
                  "wait_readable returns Readable when data arrives");
            check(elapsed_ms >= 50 && elapsed_ms < 2000,
                  "wait_readable blocked until data arrived");

            char buf[4]{};
            const auto recv_res = pair.client.receive_all(buf, sizeof(buf));
            check(recv_res.has_value() && std::memcmp(buf, msg, sizeof(buf)) == 0,
                  "receive_all reads exact payload after wait_readable");
        }
    }

    // 2. Immediate wakeup via eventfd (or pipe on non-Linux POSIX) + drain behavior.
    {
        auto pair = make_loopback_pair(100);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (wakeup test)");
        if (pair.ok && wake.valid()) {
            std::atomic<bool> signaled{false};
            std::chrono::steady_clock::time_point signal_time{};
            std::jthread waker([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                signal_time = std::chrono::steady_clock::now();
                signaled.store(true, std::memory_order_release);
                wake.signal();
            });

            const auto wr = pair.client.wait_readable(wake, -1);
            const auto wake_done = std::chrono::steady_clock::now();
            waker.join();

            const auto wakeup_latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                wake_done - signal_time).count();
            check(wr == TCPSocket::WaitResult::Wakeup, "wait_readable returns Wakeup on WakeSignal");
            check(signaled.load(std::memory_order_acquire) && wakeup_latency_ms < 200,
                  "WakeSignal wakeup is immediate");

            wake.drain();
            const auto after_drain = pair.client.wait_readable(wake, 30);
            check(after_drain == TCPSocket::WaitResult::Timeout, "drained WakeSignal does not spin wait_readable");
        }
    }

    // 3. Finite drain timeout expiration (both with wake_fd and with wake_fd = -1).
    {
        auto pair = make_loopback_pair(200);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (timeout test)");
        if (pair.ok && wake.valid()) {
            const auto start1 = std::chrono::steady_clock::now();
            const auto wr1 = pair.client.wait_readable(wake, 80);
            const auto elapsed1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start1).count();
            check(wr1 == TCPSocket::WaitResult::Timeout,
                  "wait_readable returns Timeout when finite timeout expires (with wake)");
            check(elapsed1 >= 60 && elapsed1 < 1000,
                  "wait_readable elapsed time matches finite timeout");

            const auto start2 = std::chrono::steady_clock::now();
            const auto wr2 = pair.client.wait_readable(60);
            const auto elapsed2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start2).count();
            check(wr2 == TCPSocket::WaitResult::Timeout,
                  "wait_readable returns Timeout when finite timeout expires (without wake)");
            check(elapsed2 >= 40 && elapsed2 < 1000, "wait_readable elapsed time matches finite timeout without wake");
#ifndef _WIN32
            check(pair.client.wait_readable(wake.fd(), 20) == TCPSocket::WaitResult::Timeout,
                  "POSIX wait_readable(wake.fd(), timeout) returns Timeout");
            check(pair.client.wait_readable(-1, 20) == TCPSocket::WaitResult::Timeout,
                  "POSIX wait_readable(-1, timeout) returns Timeout");
#endif
        }
    }

    // 4. Peer disconnect wakes wait_readable with Readable and receive_all sees ECONNRESET.
    {
        auto pair = make_loopback_pair(300);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (disconnect test)");
        if (pair.ok && wake.valid()) {
            std::jthread closer([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                pair.peer->close();
            });

            const auto wr = pair.client.wait_readable(wake, 2000);
            closer.join();
            check(wr == TCPSocket::WaitResult::Readable,
                  "wait_readable returns Readable on peer disconnect");

            uint8_t byte = 0;
            const auto recv_res = pair.client.receive_all(&byte, 1);
            check(!recv_res.has_value() && recv_res.error().code == ECONNRESET,
                  "receive_all reports ECONNRESET after peer disconnect");
        }
    }

    // 5. Full-duplex contract: concurrent send_all (tx_mutex_) succeeds while
    //    wait_readable holds rx_mutex_.
    {
        auto pair = make_loopback_pair(400);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (full-duplex test)");
        if (pair.ok && wake.valid()) {
            const uint8_t req[4] = {1, 2, 3, 4};
            const uint8_t rsp[4] = {5, 6, 7, 8};

            std::jthread echo_peer([&] {
                uint8_t in[4]{};
                if (pair.peer->receive_all(in, sizeof(in)).has_value()) {
                    (void)pair.peer->send_all(rsp, sizeof(rsp));
                }
            });

            std::atomic<bool> send_ok{false};
            std::jthread concurrent_sender([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                send_ok.store(pair.client.send_all(req, sizeof(req)).has_value());
            });

            const auto wr = pair.client.wait_readable(wake, 2000);
            concurrent_sender.join();
            echo_peer.join();

            check(send_ok.load(),
                  "concurrent send_all is not blocked by wait_readable");
            check(wr == TCPSocket::WaitResult::Readable,
                  "wait_readable wakes when peer replies to concurrent send");
            uint8_t out[4]{};
            const auto recv_res = pair.client.receive_all(out, sizeof(out));
            check(recv_res.has_value() && std::memcmp(out, rsp, sizeof(rsp)) == 0,
                  "receive_all reads reply after concurrent send");
        }
    }

    // 6. Closed / unconnected socket returns Error immediately.
    {
        TCPSocket closed;
        check(closed.wait_readable(100) == TCPSocket::WaitResult::Error,
              "wait_readable returns Error on closed socket");
    }

    // 7. Relaxed TCP keepalive options on connected and accepted sockets.
    {
        auto pair = make_loopback_pair(500);
        check(pair.ok, "setup loopback pair (keepalive test)");
        if (pair.ok) {
            check_keepalive_options(pair.client.handle(), "TCPSocket::connect");
            check_keepalive_options(pair.peer->handle(), "TCPServer::accept");
        }
    }

    // 8. Relaxed TCP keepalive options on connect_with_timeout sockets.
    {
        TCPServer server;
        const uint16_t base = static_cast<uint16_t>(35000 + ((current_pid() * 37u + 600u) % 20000u));
        uint16_t bound_port = 0;
        for (uint16_t i = 0; i < 64; ++i) {
            const uint16_t candidate = static_cast<uint16_t>(base + i);
            if (server.listen(candidate).has_value()) {
                bound_port = candidate;
                break;
            }
        }
        check(bound_port != 0, "bind loopback server (connect_with_timeout keepalive test)");
        if (bound_port != 0) {
            std::unique_ptr<TCPSocket> peer;
            std::jthread accept_thread([&] {
                for (int attempt = 0; attempt < 20; ++attempt) {
                    auto res = server.accept();
                    if (res.has_value()) {
                        peer = std::move(*res);
                        return;
                    }
                    if (res.error().code != EAGAIN) {
                        return;
                    }
                }
            });
            TCPSocket client;
            const bool connected = client.connect_with_timeout("127.0.0.1", bound_port, 2000);
            if (!connected) {
                server.stop();
            }
            accept_thread.join();
            server.stop();
            check(connected && peer != nullptr, "connect_with_timeout establishes loopback pair");
            if (connected) {
                check_keepalive_options(client.handle(), "TCPSocket::connect_with_timeout");
            }
        }
    }

    // 9. Large concurrent send_all while wait_readable is parked (exercises
    //    WSAEWOULDBLOCK + WSAPoll send recovery on Windows non-blocking sockets).
    {
        auto pair = make_loopback_pair(700);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake (large concurrent send)");
        if (pair.ok && wake.valid()) {
            pair.client.set_timeout(5000);
            pair.peer->set_timeout(5000);
            constexpr size_t kPayloadBytes = 4 * 1024 * 1024;
            std::vector<uint8_t> payload(kPayloadBytes);
            for (size_t i = 0; i < kPayloadBytes; ++i) {
                payload[i] = static_cast<uint8_t>(i & 0xFF);
            }
            const uint8_t ack[4] = {'D', 'O', 'N', 'E'};

            std::atomic<bool> recv_ok{false};
            std::jthread receiver([&] {
                // Delay briefly so sender fills the send buffer first.
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                std::vector<uint8_t> got(kPayloadBytes);
                if (pair.peer->receive_all(got.data(), got.size()).has_value() && got == payload) {
                    recv_ok.store(true, std::memory_order_release);
                    (void)pair.peer->send_all(ack, sizeof(ack));
                }
            });

            std::atomic<bool> send_ok{false};
            std::jthread sender([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                send_ok.store(pair.client.send_all(payload.data(), payload.size()).has_value(),
                              std::memory_order_release);
            });

            const auto wr = pair.client.wait_readable(wake, 5000);
            sender.join();
            receiver.join();

            check(send_ok.load(std::memory_order_acquire),
                  "large concurrent send_all succeeds while wait_readable is active");
            check(recv_ok.load(std::memory_order_acquire), "peer received exact large payload");
            check(wr == TCPSocket::WaitResult::Readable, "wait_readable woke on peer ack after large concurrent send");
            uint8_t got_ack[4]{};
            const auto ack_res = pair.client.receive_all(got_ack, sizeof(got_ack));
            check(ack_res.has_value() && std::memcmp(got_ack, ack, sizeof(ack)) == 0,
                  "receive_all reads ack after large concurrent send");
        }
    }

    std::printf("RESULT: %s (%d failures)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
