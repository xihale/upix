// `upix host {start, info}` — the coordinator phones pair with.
//
// start: launch a Coordinator on `port`, print the connection card (IP/QR/key),
//        and poll until Ctrl+C. Each submitted image is upscaled on the PC's own
//        engine (GPU, CPU fallback). Auto-generates an identity key if none.
// info:  just print the connection card for the given port/key (no server).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <print>
#include <stop_token>
#include <string>
#include <thread>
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
#include <unistd.h>
#endif

#include "args.hpp"
#include "cli_app.hpp"
#include "common.hpp"
#include "utils/logger.hpp"
#include "core/distributed/coordinator.hpp"
#include "core/distributed/identity.hpp"

namespace {

#ifdef _WIN32
std::atomic<void*> g_host_signal_event{nullptr};

void host_signal_handler(int) {
    g_running = false;
    g_cancel_requested = true;
    HANDLE ev = g_host_signal_event.load(std::memory_order_acquire);
    if (ev != nullptr) {
        (void)::SetEvent(ev);
    }
}

class HostSignalBridge {
public:
    HostSignalBridge() {
        event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event_ != nullptr) {
            g_host_signal_event.store(event_, std::memory_order_release);
            watcher_ = std::jthread([this]() {
                (void)::WaitForSingleObject(event_, INFINITE);
                stop_src_.request_stop();
            });
        }
    }

    ~HostSignalBridge() {
        g_host_signal_event.store(nullptr, std::memory_order_release);
        if (event_ != nullptr) {
            (void)::SetEvent(event_);
        }
        if (watcher_.joinable()) {
            watcher_.join();
        }
        if (event_ != nullptr) {
            ::CloseHandle(event_);
            event_ = nullptr;
        }
    }

    HostSignalBridge(const HostSignalBridge&) = delete;
    HostSignalBridge& operator=(const HostSignalBridge&) = delete;

    auto stop_token() const -> std::stop_token { return stop_src_.get_token(); }

private:
    HANDLE event_ = nullptr;
    std::stop_source stop_src_;
    std::jthread watcher_;
};
#else
std::atomic<int> g_host_signal_fd{-1};

void host_signal_handler(int) {
    // Async-signal-safe: atomic stores + non-blocking write(2) to self-pipe.
    g_running = false;
    g_cancel_requested = true;
    const int fd = g_host_signal_fd.load(std::memory_order_acquire);
    if (fd >= 0) {
        const uint8_t b = 1;
        const ssize_t n = ::write(fd, &b, 1);
        (void)n;
    }
}

class HostSignalBridge {
public:
    HostSignalBridge() {
        if (::pipe(pipe_) == 0) {
            for (int fd : pipe_) {
                const int fd_flags = ::fcntl(fd, F_GETFD);
                if (fd_flags >= 0) {
                    (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
                }
                const int fl_flags = ::fcntl(fd, F_GETFL);
                if (fl_flags >= 0) {
                    (void)::fcntl(fd, F_SETFL, fl_flags | O_NONBLOCK);
                }
            }
            g_host_signal_fd.store(pipe_[1], std::memory_order_release);
            watcher_ = std::jthread([this]() {
                pollfd pfd{};
                pfd.fd = pipe_[0];
                pfd.events = POLLIN;
                for (;;) {
                    const int pr = ::poll(&pfd, 1, -1);
                    if (pr < 0 && errno == EINTR) continue;
                    break;
                }
                uint8_t drain[64];
                while (::read(pipe_[0], drain, sizeof(drain)) > 0) {}
                stop_src_.request_stop();
            });
        }
    }

    ~HostSignalBridge() {
        g_host_signal_fd.store(-1, std::memory_order_release);
        if (pipe_[1] >= 0) {
            const uint8_t b = 1;
            const ssize_t n = ::write(pipe_[1], &b, 1);
            (void)n;
        }
        if (watcher_.joinable()) {
            watcher_.join();
        }
        if (pipe_[0] >= 0) {
            ::close(pipe_[0]);
            pipe_[0] = -1;
        }
        if (pipe_[1] >= 0) {
            ::close(pipe_[1]);
            pipe_[1] = -1;
        }
    }

    HostSignalBridge(const HostSignalBridge&) = delete;
    HostSignalBridge& operator=(const HostSignalBridge&) = delete;

    auto stop_token() const -> std::stop_token { return stop_src_.get_token(); }

private:
    int pipe_[2] = {-1, -1};
    std::stop_source stop_src_;
    std::jthread watcher_;
};
#endif

}  // namespace

int cmd_host(const args::Host& a) {
    // Machine event mode before the first LOG_* so stdout stays parseable.
    if (a.json) enable_machine_output();

    // Card document: one-shot for `info --json`, "t":"card" event for start.
    auto emit_card = [](const ConnectionCard& card, bool event) {
        std::string ips;
        for (size_t i = 0; i < card.addresses.size(); ++i) {
            if (i > 0) ips += ",";
            ips += std::format(R"("{}")", json_escape(card.addresses[i]));
        }
        const std::string head = event ? R"({"t":"card",)" : "{";
        emit_json_line(std::format(
            R"({}"ips":[{}],"port":{},"fingerprint":"{}","qr":"{}"}})",
            head, ips, card.port, json_escape(card.fingerprint),
            json_escape(card.qr_payload)));
    };

    if (a.subcommand == "info") {
        auto identity = upix::IdentityKey::load_or_create(
            upix::default_identity_path());
        if (a.json) {
            emit_card(build_connection_card(a.port, identity.public_key()),
                      false);
        } else {
            print_connection_card(a.port, identity.public_key());
        }
        return 0;
    }

    // ── start ───────────────────────────────────────────────────────────────
    auto identity = upix::IdentityKey::load_or_create(
        upix::default_identity_path());
    LOG_INFO("Host", "PC identity fingerprint: {}",
             upix::fingerprint(identity.public_key()));

    HostSignalBridge signal_bridge;
    std::signal(SIGINT, host_signal_handler);
    std::signal(SIGTERM, host_signal_handler);

    auto coordinator = std::make_unique<upix::Coordinator>();
    coordinator->set_models_directory(a.models_dir);
    coordinator->set_trust_store_path(upix::default_trust_path());
    const bool machine = a.json;
    coordinator->on_task_progress() = [machine](float progress) {
        static std::atomic<int> last_pct{-1};
        const auto pct = static_cast<int>(std::clamp(progress, 0.0f, 1.0f) * 100.0f);
        const int previous = last_pct.exchange(pct);
        if (previous == pct) {
            return;
        }
        if (machine) {
            emit_json_line(
                std::format(R"({{"t":"task","pct":{}}})", pct));
        } else {
            LOG_INFO("Host", "Task progress: {}%", pct);
        }
    };

    auto start_result = coordinator->start(a.port, identity);
    if (!start_result.has_value()) {
        LOG_ERROR("Host", "Failed to start coordinator: {}", start_result.error().message);
        return 1;
    }

    LOG_INFO("Host", "Coordinator running. Press Ctrl+C to stop.");

    const auto card = build_connection_card(a.port, identity.public_key());
    if (machine) {
        emit_card(card, true);
    } else {
        print_connection_card(a.port, identity.public_key());
    }

    while (g_running && coordinator->is_running()) {
        // 服务待批准的配对请求(仅首次连接的手机;已信任的自动通过)。
        // 阻塞等待直至有新配对请求、协调器停止或收到 SIGINT/SIGTERM 信号。
        // --auto-approve 跳过 stdin [y/n] 提示,直接批准 — 供自动化测试/CI。
        // 否则通过 read_line_interruptible 阻塞复用 stdin 与 stop_token:
        // Ctrl+C/SIGTERM 会直接唤醒并结束等待。--json 下 GUI 消费 pairing 事件,
        // 并向 stdin 写入同一条 "y\n"/"n\n" wire。
        auto req = coordinator->wait_pending_approval(signal_bridge.stop_token());
        if (!req) {
            break;
        }
        bool approved = false;
        if (machine) {
            emit_json_line(std::format(
                R"({{"t":"pairing","device":"{}","fingerprint":"{}"}})",
                json_escape(req->device_name),
                json_escape(req->fingerprint)));
        }
        // The prompt must stay interruptible: std::signal() arms its handler
        // with SA_RESTART, so a blocked std::getline() is restarted instead
        // of returning — Ctrl+C at the prompt looked like a hang until the
        // user pressed Enter. read_line_interruptible() multiplexes stdin with
        // signal_bridge.stop_token() (zero-polling wait) and checks g_running /
        // the coordinator's state, so a signal immediately denies the pending
        // request and lets the loop exit. The --json wire (GUI writes
        // "y\n"/"n\n") and the y/n semantics are unchanged.
        const auto still_waiting = [&] {
            return g_running.load() && coordinator->is_running();
        };
        const auto is_yes = [](const std::string& line) {
            return line == "y" || line == "Y" || line == "yes" || line == "YES";
        };
        if (a.auto_approve) {
            approved = true;
            LOG_INFO("Host", "自动批准配对(--auto-approve): {} ({})",
                     req->device_name, req->fingerprint);
        } else if (machine) {
            std::string line;
            if (read_line_interruptible(line, still_waiting, signal_bridge.stop_token())) {
                approved = is_yes(line);
            }
            // stdin EOF(例如后台运行)或停机 — 默认拒绝,避免无限等待。
        } else {
            std::print("\n┌─ 配对请求 ───────────────────────────────────────\n"
                       "│ 设备: {}\n"
                       "│ 指纹: {}\n"
                       "\n└──────────────────────────────────────────────────┘\n"
                       "允许此设备连接? [y/n]: ",
                       req->device_name, req->fingerprint);
            std::fflush(stdout);
            std::string line;
            if (read_line_interruptible(line, still_waiting, signal_bridge.stop_token())) {
                approved = is_yes(line);
            } else {
                // stdin EOF(例如后台运行)或收到停机信号 — 默认拒绝。
                std::println("(stdin 不可读或已中断,默认拒绝)");
            }
        }
        coordinator->resolve_approval(req->id, approved);
        if (approved) {
            LOG_INFO("Host", "已批准配对: {} ({}) — 已加入 TrustStore",
                     req->device_name, req->fingerprint);
        } else {
            LOG_WARNING("Host", "已拒绝配对: {}", req->device_name);
        }
    }

    LOG_INFO("Host", "Shutting down coordinator...");
    coordinator->stop();
    return 0;
}
