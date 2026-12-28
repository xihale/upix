// Machine-output helpers conformance. These are the primitives the desktop
// GUI parses: json_escape feeds every event/document we emit, and the v2
// connection-card payload is the string the Android JoinInviteParser and the
// desktop image://qr provider both consume. A regression here corrupts every
// consumer at once, so the shapes are pinned exactly.

#include "common.hpp"
#include "core/distributed/identity.hpp"  // upix::fingerprint

#include <atomic>
#include <chrono>
#include <iostream>
#include <stop_token>
#include <string>
#include <string_view>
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
#include <cerrno>
#include <unistd.h>
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed at " << __LINE__ << ": " #cond "\n";  \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

void test_json_escape() {
    CHECK(json_escape("") == "");
    CHECK(json_escape("plain") == "plain");
    // UTF-8 bytes >= 0x20 pass through untouched (scene tags stay readable).
    CHECK(json_escape("动漫照片") == "动漫照片");
    CHECK(json_escape("a\"b") == "a\\\"b");
    CHECK(json_escape("a\\b") == "a\\\\b");
    CHECK(json_escape("a\nb") == "a\\nb");
    CHECK(json_escape("a\tb") == "a\\tb");
    CHECK(json_escape("a\rb") == "a\\rb");
    CHECK(json_escape(std::string("a\x01" "b")) == "a\\u0001b");
    // Unix paths (the bulk of what we escape) survive verbatim.
    const std::string path = "/home/u/.local/share/upix/models/Real-CUGAN-x2.bin";
    CHECK(json_escape(path) == path);
}

void test_connection_card_payload() {
    // Arbitrary 32-byte identity; only the shape matters here.
    std::array<uint8_t, 32> pubkey{};
    for (size_t i = 0; i < pubkey.size(); ++i) pubkey[i] = static_cast<uint8_t>(i);

    const ConnectionCard card = build_connection_card(9527, pubkey);
    CHECK(card.port == 9527);
    CHECK(!card.addresses.empty());
    CHECK(card.fingerprint == upix::fingerprint(pubkey));
    CHECK(card.fingerprint.size() == 16);  // sha256[:8] uppercase hex

    // v2 invite contract: the fields Android's JoinInviteParser reads, no
    // extras (every field costs QR modules).
    const std::string& p = card.qr_payload;
    CHECK(p.find(R"("v":2)") != std::string::npos);
    CHECK(p.find(R"("ip":")" + card.addresses[0] + R"(")") != std::string::npos);
    CHECK(p.find(R"("port":9527)") != std::string::npos);
    CHECK(p.find(R"("fp":")" + card.fingerprint + R"(")") != std::string::npos);
    CHECK(p.find(R"("pk":")" + card.pubkey_b64 + R"(")") != std::string::npos);
    CHECK(p.front() == '{' && p.back() == '}');
}

class ScopedStdinPipe {
public:
    ScopedStdinPipe() {
#ifdef _WIN32
        saved_stdin_ = ::GetStdHandle(STD_INPUT_HANDLE);
        if (::CreatePipe(&read_handle_, &write_handle_, nullptr, 0) != 0) {
            if (::SetStdHandle(STD_INPUT_HANDLE, read_handle_) != 0) {
                active_ = true;
            }
        }
#else
        saved_stdin_ = ::dup(STDIN_FILENO);
        int fds[2]{-1, -1};
        if (saved_stdin_ >= 0 && ::pipe(fds) == 0) {
            if (::dup2(fds[0], STDIN_FILENO) >= 0) {
                active_ = true;
                write_fd_ = fds[1];
                ::close(fds[0]);
            } else {
                ::close(fds[0]);
                ::close(fds[1]);
            }
        }
#endif
    }

    ~ScopedStdinPipe() {
        close_writer();
#ifdef _WIN32
        if (active_) {
            (void)::SetStdHandle(STD_INPUT_HANDLE, saved_stdin_);
        }
        if (read_handle_ != nullptr) {
            ::CloseHandle(read_handle_);
        }
#else
        if (active_) {
            (void)::dup2(saved_stdin_, STDIN_FILENO);
        }
        if (saved_stdin_ >= 0) {
            ::close(saved_stdin_);
        }
#endif
    }

    ScopedStdinPipe(const ScopedStdinPipe&) = delete;
    ScopedStdinPipe& operator=(const ScopedStdinPipe&) = delete;

    auto ok() const -> bool { return active_; }

    auto write_all(std::string_view data) -> bool {
#ifdef _WIN32
        if (write_handle_ == nullptr) return false;
        size_t offset = 0;
        while (offset < data.size()) {
            const DWORD chunk = static_cast<DWORD>(data.size() - offset);
            DWORD written = 0;
            if (::WriteFile(write_handle_, data.data() + offset, chunk, &written, nullptr) == 0) {
                return false;
            }
            offset += written;
        }
        return true;
#else
        if (write_fd_ < 0) return false;
        size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t n = ::write(write_fd_, data.data() + offset, data.size() - offset);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            offset += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    void close_writer() {
#ifdef _WIN32
        if (write_handle_ != nullptr) {
            ::CloseHandle(write_handle_);
            write_handle_ = nullptr;
        }
#else
        if (write_fd_ >= 0) {
            ::close(write_fd_);
            write_fd_ = -1;
        }
#endif
    }

private:
    bool active_ = false;
#ifdef _WIN32
    HANDLE saved_stdin_ = nullptr;
    HANDLE read_handle_ = nullptr;
    HANDLE write_handle_ = nullptr;
#else
    int saved_stdin_ = -1;
    int write_fd_ = -1;
#endif
};

void test_read_line_interruptible() {
    const auto always_wait = [] { return true; };

    // 1. Prompt cancellation via std::stop_source::request_stop() while blocked.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        std::stop_source stop_src;
        std::jthread canceller([&stop_src] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            stop_src.request_stop();
        });
        std::string line = "stale";
        const auto start = std::chrono::steady_clock::now();
        const bool got = read_line_interruptible(line, always_wait, stop_src.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(!got);
        CHECK(line.empty());
        CHECK(elapsed < std::chrono::milliseconds(1500));
    }

    // 2. Already-stopped token returns immediately without blocking.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        std::stop_source stop_src;
        stop_src.request_stop();
        std::string line = "stale";
        const bool got = read_line_interruptible(line, always_wait, stop_src.get_token());
        CHECK(!got);
        CHECK(line.empty());
    }

    // 3. Normal line delivery (immediate and chunked across writes).
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        CHECK(pipe.write_all("yes\n"));
        std::stop_source stop_src;
        std::string line;
        CHECK(read_line_interruptible(line, always_wait, stop_src.get_token()));
        CHECK(line == "yes");
    }
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        std::stop_source stop_src;
        std::jthread writer([&pipe] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            (void)pipe.write_all("y");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            (void)pipe.write_all("es\n");
        });
        std::string line;
        CHECK(read_line_interruptible(line, always_wait, stop_src.get_token()));
        CHECK(line == "yes");
    }

    // 4. EOF with empty input returns false.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        pipe.close_writer();
        std::stop_source stop_src;
        std::string line = "stale";
        CHECK(!read_line_interruptible(line, always_wait, stop_src.get_token()));
        CHECK(line.empty());
    }

    // 5. EOF with partial input (no trailing newline) returns true with data.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        CHECK(pipe.write_all("partial"));
        pipe.close_writer();
        std::stop_source stop_src;
        std::string line;
        CHECK(read_line_interruptible(line, always_wait, stop_src.get_token()));
        CHECK(line == "partial");
    }

    // 6. kMaxPromptLineBytes truncation bounds oversized input without '\n'.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        const std::string oversized(kMaxPromptLineBytes + 128, 'a');
        std::jthread writer([&pipe, &oversized] {
            (void)pipe.write_all(oversized);
            pipe.close_writer();
        });
        std::stop_source stop_src;
        std::string line;
        CHECK(read_line_interruptible(line, always_wait, stop_src.get_token()));
        CHECK(line.size() == kMaxPromptLineBytes);
        CHECK(line == std::string(kMaxPromptLineBytes, 'a'));
    }

    // 7. Fallback path when stop_token is non-stoppable: still_waiting ends wait.
    {
        ScopedStdinPipe pipe;
        CHECK(pipe.ok());
        std::atomic<bool> waiting{true};
        std::jthread stopper([&waiting] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            waiting.store(false, std::memory_order_release);
        });
        std::string line;
        const auto start = std::chrono::steady_clock::now();
        const bool got = read_line_interruptible(line, [&waiting] { return waiting.load(std::memory_order_acquire); });
        const auto elapsed = std::chrono::steady_clock::now() - start;
        CHECK(!got);
        CHECK(elapsed < std::chrono::milliseconds(1500));
    }
}

}  // namespace

int main() {
    test_json_escape();
    test_connection_card_payload();
    test_read_line_interruptible();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "test_machine_events: all checks passed\n";
    return 0;
}
