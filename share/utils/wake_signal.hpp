#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>

namespace upix {

// Cross-platform wakeup handle for TCPSocket::wait_readable(): uses a
// manual-reset WSAEVENT on Windows, eventfd on Linux, and a non-blocking pipe
// on macOS/BSD. Non-blocking so worker/UI threads can signal a parked wait
// without blocking or losing wakes.
class WakeSignal {
public:
    WakeSignal() : event_(::WSACreateEvent()) {}

    ~WakeSignal() {
        if (event_ != WSA_INVALID_EVENT) {
            ::WSACloseEvent(event_);
        }
    }

    WakeSignal(const WakeSignal&) = delete;
    WakeSignal& operator=(const WakeSignal&) = delete;
    WakeSignal(WakeSignal&&) = delete;
    WakeSignal& operator=(WakeSignal&&) = delete;

    auto handle() const -> void* { return event_; }
    auto valid() const -> bool { return event_ != WSA_INVALID_EVENT; }

    void signal() const {
        if (event_ != WSA_INVALID_EVENT) {
            (void)::WSASetEvent(event_);
        }
    }

    void drain() const {
        if (event_ != WSA_INVALID_EVENT) {
            (void)::WSAResetEvent(event_);
        }
    }

private:
    WSAEVENT event_ = WSA_INVALID_EVENT;
};

} // namespace upix

#else // !_WIN32

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif

namespace upix {

// Cross-platform wakeup handle for TCPSocket::wait_readable(): uses a
// manual-reset WSAEVENT on Windows, eventfd on Linux, and a non-blocking pipe
// on macOS/BSD. Non-blocking and EINTR-safe so worker/UI threads can signal a
// parked wait without blocking or losing wakes.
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
    WakeSignal(WakeSignal&&) = delete;
    WakeSignal& operator=(WakeSignal&&) = delete;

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

} // namespace upix

#endif // _WIN32
