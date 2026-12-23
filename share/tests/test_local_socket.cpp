// Local-endpoint transport tests: AF_UNIX on POSIX, named pipe on Windows
// (share/utils/local_socket.hpp). These are the transport contract the serve
// daemon/client rely on — runnable headlessly, and buildable as a WIN32
// binary (mingw/wine) to pin the Windows backend without a GUI.
#include "utils/local_socket.hpp"
#include "utils/network.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <print>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
static int current_pid() { return _getpid(); }
#else
#include <unistd.h>
static int current_pid() { return static_cast<int>(::getpid()); }
#endif

using namespace upix;

namespace {
int g_failures = 0;

void check(bool ok, const char* what) {
    std::println("{} {}", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

auto endpoint_for(const char* stem) -> std::string {
    // Unique per process: pipes share a machine-global namespace, and POSIX
    // tests may run in parallel from different worktrees.
    return std::string("upix-test-") + stem + "-" + std::to_string(current_pid());
}
}  // namespace

int main() {
    // 1. Echo roundtrip: 256 KB through the framing layer both ways.
    {
        const std::string ep = endpoint_for("echo");
        LocalServer server;
        auto listen_res = server.listen(ep);
        check(listen_res.has_value(), "listen on a fresh endpoint");
        if (!listen_res) return 1;

        std::jthread srv([&] {
            auto client = server.accept();
            if (!client) return;
            std::vector<uint8_t> buf(256 * 1024);
            if (auto r = (*client)->receive_all(buf.data(), buf.size()); !r) return;
            (void)(*client)->send_all(buf.data(), buf.size());
            // Second request: shutdown_wake contract check happens in test 4.
        });

        LocalSocket sock;
        auto conn = sock.connect(ep);
        check(conn.has_value(), "connect to the listening endpoint");

        std::vector<uint8_t> payload(256 * 1024);
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>(i * 31 + 7);
        }
        check(sock.send_all(payload.data(), payload.size()).has_value(),
              "send 256 KB");
        std::vector<uint8_t> echo(payload.size());
        const bool echoed = sock.receive_all(echo.data(), echo.size()).has_value();
        check(echoed && std::memcmp(echo.data(), payload.data(), payload.size()) == 0,
              "echo roundtrip is byte-identical");
        sock.close();

        // 2. Live-server guard: a second listen on the same name must fail
        //    (POSIX bind-probe, Windows FILE_FLAG_FIRST_PIPE_INSTANCE).
        LocalServer second;
        check(!second.listen(ep).has_value(), "second listen on the same endpoint fails");

        srv.join();
        server.stop();

        // 3. After stop(), connecting reports "no daemon".
        LocalSocket late;
        check(!late.connect(ep).has_value(), "connect after stop fails (no daemon)");

        // 3b. Connecting to a never-created endpoint fails too.
        LocalSocket never;
        check(!never.connect(endpoint_for("never")).has_value(),
              "connect to a missing endpoint fails");
    }

    // 4. shutdown_wake must interrupt BOTH:
    //    (a) peer's blocked receive_all via EOF when client wakes its socket
    //    (b) the blocked receiver socket itself when shutdown_wake() is called
    //        directly from another thread (must not deadlock on rx_mutex_)
    //    (c) truncated-frame EOF in receive_all() (must fail with ECONNRESET,
    //        never spin at 100% CPU).
    {
        const std::string ep = endpoint_for("wake");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for the wake test");
        std::atomic<bool> interrupted{false};
        std::atomic<LocalSocket*> conn_ptr{nullptr};

        std::jthread srv([&] {
            auto client = server.accept();
            if (!client) return;
            conn_ptr.store(client->get());
            uint8_t one = 0;
            auto r = (*client)->receive_all(&one, 1);  // blocks: nothing sent
            interrupted = !r.has_value();
        });

        LocalSocket sock;
        check(sock.connect(ep).has_value(), "client connects for the wake test");
        // Wait for the server-side accept to land.
        for (int i = 0; i < 200 && conn_ptr.load() == nullptr; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
#ifdef _WIN32
        // Named pipes have no half-close; closing the client handle sends EOF
        // to the peer's blocked ReadFile.
        sock.close();
#else
        sock.shutdown_wake();  // peer's blocked receive must fail now
#endif
        srv.join();
        check(interrupted.load(), "peer shutdown_wake interrupts a blocked receive");
        server.stop();
    }
    {
        const std::string ep = endpoint_for("wake-self");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for self shutdown_wake test");
        std::atomic<bool> interrupted{false};
        std::atomic<LocalSocket*> conn_ptr{nullptr};

        std::jthread srv([&] {
            auto client = server.accept();
            if (!client) return;
            conn_ptr.store(client->get());
            uint8_t one = 0;
            auto r = (*client)->receive_all(&one, 1);  // blocks holding rx_mutex_
            interrupted = !r.has_value();
        });

        LocalSocket sock;
        check(sock.connect(ep).has_value(), "client connects for self wake test");
        for (int i = 0; i < 200 && conn_ptr.load() == nullptr; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // Call shutdown_wake() directly on the blocked receiver socket itself!
        conn_ptr.load()->shutdown_wake();
        srv.join();
        check(interrupted.load(), "direct shutdown_wake on blocked receiver does not deadlock");
        server.stop();
    }
    {
        const std::string ep = endpoint_for("trunc-eof");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for truncated-frame EOF test");
        std::atomic<bool> eof_failed{false};

        std::jthread srv([&] {
            auto client = server.accept();
            if (!client) return;
            uint8_t buf[64]{};
            auto r = (*client)->receive_all(buf, sizeof(buf));
            eof_failed = !r.has_value() && r.error().code == ECONNRESET;
        });

        LocalSocket sock;
        check(sock.connect(ep).has_value(), "client connects for truncated-frame test");
        const uint8_t partial[4] = {1, 2, 3, 4};
        check(sock.send_all(partial, sizeof(partial)).has_value(), "send 4 partial bytes");
        sock.close();
        srv.join();
        check(eof_failed.load(), "receive_all returns ECONNRESET on truncated-frame EOF");
        server.stop();
    }

    // 5. accept(timeout_ms): finite deadline expires promptly with EAGAIN,
    //    then a client connects and is accepted.
    {
        const std::string ep = endpoint_for("tick");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for the timeout test");
        int ticks = 0;
        std::unique_ptr<LocalSocket> accepted;
        std::jthread client_thread;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 200 && !accepted; ++i) {
            auto c = server.accept(50);
            if (!c) {
                check(c.error().code == EAGAIN, "timeout accept returns EAGAIN");
                ++ticks;
                if (ticks == 2 && !client_thread.joinable()) {
                    // Second timeout: dial from a client thread.
                    client_thread = std::jthread([&] {
                        LocalSocket s;
                        (void)s.connect(ep);
                        std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    });
                }
                continue;
            }
            accepted = std::move(*c);
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        check(accepted != nullptr, "accept yields a client after timeouts");
        check(ticks >= 2, "accept times out (EAGAIN) on finite deadline");
        check(elapsed_ms < 1000, "finite 50 ms timeouts expire promptly");
        if (client_thread.joinable()) client_thread.join();
        server.stop();
    }

    // 5b. LocalServer::wake() immediately cancels an infinite accept(-1) and
    //     drains the wake primitive so a subsequent accept(60) does not spin.
    {
        const std::string ep = endpoint_for("wake-accept");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for LocalServer::wake test");
        std::atomic<int> wake_err{0};
        std::atomic<int64_t> wake_elapsed_ms{-1};
        std::jthread srv([&] {
            const auto t0 = std::chrono::steady_clock::now();
            auto c = server.accept(-1);
            wake_elapsed_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count());
            wake_err.store(c ? 0 : c.error().code);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        server.wake();
        srv.join();
        check(wake_err.load() == ECANCELED, "LocalServer::wake() cancels blocking accept with ECANCELED");
        check(wake_elapsed_ms.load() < 300, "LocalServer::wake() interrupts accept immediately");

        // Drain check: a subsequent timed accept must sleep for its full timeout
        // instead of returning immediately on stale wake bytes.
        const auto t1 = std::chrono::steady_clock::now();
        auto again = server.accept(60);
        const auto drain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t1).count();
        check(!again.has_value() && again.error().code == EAGAIN,
              "LocalServer::accept after wake drains pipe and times out cleanly");
        check(drain_ms >= 40, "LocalServer::accept after wake does not spin");
        server.stop();
    }

    // 5c. TCPServer::wake() immediately cancels a blocking accept() and drains
    //     the wake primitive so a second accept() stays parked until woken again.
    {
        TCPServer tcp;
        uint16_t bound_port = 0;
        for (uint16_t port = 39700; port < 39750; ++port) {
            if (tcp.listen(port).has_value()) {
                bound_port = port;
                break;
            }
        }
        check(bound_port != 0, "TCPServer listens on a test port");
        if (bound_port != 0) {
            std::atomic<int> err1{0};
            std::atomic<int> err2{0};
            std::atomic<int64_t> first_ms{-1};
            std::atomic<int64_t> second_ms{-1};
            std::jthread srv([&] {
                auto t0 = std::chrono::steady_clock::now();
                auto r1 = tcp.accept();
                first_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count());
                err1.store(r1 ? 0 : r1.error().code);

                auto t1 = std::chrono::steady_clock::now();
                auto r2 = tcp.accept();
                second_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t1).count());
                err2.store(r2 ? 0 : r2.error().code);
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            tcp.wake();
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            tcp.wake();
            srv.join();
            check(err1.load() == EAGAIN && first_ms.load() < 300,
                  "TCPServer::wake() cancels blocking accept promptly");
            check(err2.load() == EAGAIN && second_ms.load() >= 40,
                  "TCPServer::accept() after wake drains pipe and does not spin");
            tcp.stop();
        }
    }

    // 6. watch_dup/watch_kill interrupts a serving thread's blocked read —
    //    the daemon teardown helper.
    {
        const std::string ep = endpoint_for("watch");
        LocalServer server;
        check(server.listen(ep).has_value(), "listen for the watch test");
        std::atomic<bool> done{false};
        std::atomic<intptr_t> watch{-1};
        std::jthread srv([&] {
            auto client = server.accept();
            if (!client) return;
            // The daemon's pattern: dup the connection handle into the thread
            // record so teardown can interrupt the blocked read.
            watch.store(watch_dup((*client)->handle()));
            uint8_t one = 0;
            auto r = (*client)->receive_all(&one, 1);
            done = !r.has_value();
        });
        LocalSocket sock;
        check(sock.connect(ep).has_value(), "client connects for the watch test");
        for (int i = 0; i < 200 && watch.load() < 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        watch_kill(watch.load());  // teardown: interrupt the blocked read
        srv.join();
        check(done.load(), "watch_kill interrupts the serving read");
        server.stop();
    }

    std::println("RESULT: {} ({} failures)", g_failures ? "FAIL" : "PASS",
                 g_failures);
    return g_failures ? 1 : 0;
}
