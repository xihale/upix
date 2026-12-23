// POSIX TCPSocket::wait_readable tests: blocking until data arrives, immediate
// wakeup via eventfd (Linux) / pipe (other POSIX), finite timeout expiration,
// peer disconnect handling, and concurrent full-duplex sends.
#include "utils/network.hpp"

#include <cstdio>

#ifdef _WIN32

int main() {
    std::printf("SKIP test_tcp_socket_wait (POSIX only)\n");
    return 0;
}

#else

#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>

using namespace upix;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

// Cross-POSIX wakeup handle: uses eventfd on Linux (matching Android JNI) and
// a non-blocking pipe on macOS/BSD so host CI runs the same test suite.
class WakeSignal {
public:
    WakeSignal() {
#ifdef __linux__
        read_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        write_fd_ = read_fd_;
#else
        int fds[2]{-1, -1};
        if (::pipe(fds) == 0) {
            for (int fd : fds) {
                const int flags = ::fcntl(fd, F_GETFL, 0);
                if (flags >= 0) {
                    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
                }
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            }
            read_fd_ = fds[0];
            write_fd_ = fds[1];
        }
#endif
    }

    ~WakeSignal() {
        if (read_fd_ >= 0) {
            ::close(read_fd_);
        }
        if (write_fd_ >= 0 && write_fd_ != read_fd_) {
            ::close(write_fd_);
        }
    }

    WakeSignal(const WakeSignal&) = delete;
    WakeSignal& operator=(const WakeSignal&) = delete;

    auto fd() const -> int { return read_fd_; }
    auto valid() const -> bool { return read_fd_ >= 0 && write_fd_ >= 0; }

    void signal() const {
        if (write_fd_ < 0) return;
#ifdef __linux__
        const uint64_t one = 1;
        ssize_t n;
        do {
            n = ::write(write_fd_, &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
#else
        const uint8_t byte = 1;
        ssize_t n;
        do {
            n = ::write(write_fd_, &byte, sizeof(byte));
        } while (n < 0 && errno == EINTR);
#endif
    }

    void drain() const {
        if (read_fd_ < 0) return;
#ifdef __linux__
        uint64_t val = 0;
        for (;;) {
            const ssize_t n = ::read(read_fd_, &val, sizeof(val));
            if (n < 0 && errno == EINTR) continue;
            break;
        }
#else
        uint8_t buf[64]{};
        for (;;) {
            const ssize_t n = ::read(read_fd_, buf, sizeof(buf));
            if (n > 0) continue;
            if (n < 0 && errno == EINTR) continue;
            break;
        }
#endif
    }

private:
    int read_fd_ = -1;
    int write_fd_ = -1;
};

struct LoopbackPair {
    TCPSocket client;
    std::unique_ptr<TCPSocket> peer;
    bool ok = false;
};

auto make_loopback_pair(uint16_t seed_offset) -> LoopbackPair {
    LoopbackPair pair;
    TCPServer server;
    const uint16_t base = static_cast<uint16_t>(
        35000 + ((static_cast<uint32_t>(::getpid()) * 37u + seed_offset) % 20000u));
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
            const auto wr = pair.client.wait_readable(wake.fd(), -1);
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

            const auto wr = pair.client.wait_readable(wake.fd(), -1);
            const auto wake_done = std::chrono::steady_clock::now();
            waker.join();

            const auto wakeup_latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                wake_done - signal_time).count();
            check(wr == TCPSocket::WaitResult::Wakeup,
                  "wait_readable returns Wakeup on eventfd signal");
            check(signaled.load(std::memory_order_acquire) && wakeup_latency_ms < 200,
                  "eventfd wakeup is immediate");

            wake.drain();
            const auto after_drain = pair.client.wait_readable(wake.fd(), 30);
            check(after_drain == TCPSocket::WaitResult::Timeout,
                  "drained wake fd does not spin wait_readable");
        }
    }

    // 3. Finite drain timeout expiration (both with wake_fd and with wake_fd = -1).
    {
        auto pair = make_loopback_pair(200);
        WakeSignal wake;
        check(pair.ok && wake.valid(), "setup loopback pair and wake fd (timeout test)");
        if (pair.ok && wake.valid()) {
            const auto start1 = std::chrono::steady_clock::now();
            const auto wr1 = pair.client.wait_readable(wake.fd(), 80);
            const auto elapsed1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start1).count();
            check(wr1 == TCPSocket::WaitResult::Timeout,
                  "wait_readable returns Timeout when finite timeout expires (with wake_fd)");
            check(elapsed1 >= 60 && elapsed1 < 1000,
                  "wait_readable elapsed time matches finite timeout");

            const auto start2 = std::chrono::steady_clock::now();
            const auto wr2 = pair.client.wait_readable(-1, 60);
            const auto elapsed2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start2).count();
            check(wr2 == TCPSocket::WaitResult::Timeout,
                  "wait_readable returns Timeout when finite timeout expires (wake_fd = -1)");
            check(elapsed2 >= 40 && elapsed2 < 1000,
                  "wait_readable elapsed time matches finite timeout without wake_fd");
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

            const auto wr = pair.client.wait_readable(wake.fd(), 2000);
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

            const auto wr = pair.client.wait_readable(wake.fd(), 2000);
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
        check(closed.wait_readable(-1, 100) == TCPSocket::WaitResult::Error,
              "wait_readable returns Error on closed socket");
    }

    std::printf("RESULT: %s (%d failures)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}

#endif
