#pragma once

#include <format>
#include <string>
#include <string_view>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <chrono>
#include <iostream>
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#endif

// <wingdi.h> defines `#define ERROR 0`, colliding with LogLevel::ERROR when
// windows.h is pulled in transitively (e.g. via Vulkan/ncnn headers).
#ifdef ERROR
#undef ERROR
#endif

namespace upix {

enum class LogLevel {
    DEBUG = 0,
    INFO = 1,
    WARNING = 2,
    ERROR = 3
};

// ANSI color codes for terminal output. Empty when color is disabled so the
// SGR escapes never leak into pipes, redirected files, or captured child
// output (see scripts/publish_models.py, which relies on NO_COLOR).
namespace console_colors {
    constexpr const char* RESET = "\033[0m";
    constexpr const char* RED = "\033[31m";       // ERROR
    constexpr const char* GREEN = "\033[32m";     // INFO
    constexpr const char* YELLOW = "\033[33m";    // WARNING
    constexpr const char* BLUE = "\033[34m";      // DEBUG
    constexpr const char* CYAN = "\033[36m";      // Tag
    constexpr const char* WHITE = "\033[37m";     // Message
}

// Should ANSI color codes be emitted on stdout? Honors the de-facto standard
// env vars (NO_COLOR, FORCE_COLOR, CLICOLOR_FORCE) plus a TTY check on stdout.
// Android has no interactive stdout, so it is always off there.
inline bool console_color_enabled() {
#ifdef __ANDROID__
    return false;
#else
    if (const char* no_color = std::getenv("NO_COLOR")) {
        if (no_color[0] != '\0') return false;  // any non-empty value disables
    }
    if (const char* force = std::getenv("FORCE_COLOR")) {
        if (force[0] != '\0') return true;
    }
    if (const char* clicolor_force = std::getenv("CLICOLOR_FORCE")) {
        if (clicolor_force[0] != '\0' && clicolor_force[0] != '0') return true;
    }
#ifdef _WIN32
    return ::_isatty(::_fileno(stdout)) == 1;
#else
    return ::isatty(STDOUT_FILENO) == 1;
#endif
#endif
}

class Logger {
public:
    static constexpr std::size_t kDefaultRingCapacity = 512;
    static constexpr std::size_t kDefaultMaxLogBytes = 2 * 1024 * 1024;

    static Logger& instance() {
        static Logger logger;
        return logger;
    }

    // Strips ANSI SGR escape sequences (\033[...m) from input.
    static std::string strip_sgr(std::string_view input) {
        std::string out;
        out.reserve(input.size());
        for (std::size_t i = 0; i < input.size(); ++i) {
            if (input[i] == '\033' && i + 1 < input.size() && input[i + 1] == '[') {
                std::size_t j = i + 2;
                while (j < input.size() && ((input[j] >= '0' && input[j] <= '9') || input[j] == ';')) {
                    ++j;
                }
                if (j < input.size() && input[j] == 'm') {
                    i = j;
                    continue;
                }
            }
            out.push_back(input[i]);
        }
        return out;
    }

    // Machine-output mode (CLI `--json` / `UPIX_PROGRESS=json`): stdout carries
    // parseable events, so logs move to stderr. Call once at entry-point start,
    // before any LOG_* runs.
    void set_output_stderr(bool v) {
        std::lock_guard<std::mutex> lock(mutex_);
        to_stderr_ = v;
    }

    // Configure an optional plain-text rotating file sink. Passing an empty
    // path disables file logging. Returns false if the file could not be opened
    // (ring-buffer logging continues unaffected).
    bool set_log_file(const std::filesystem::path& path,
                      std::size_t max_bytes = kDefaultMaxLogBytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (log_file_.is_open()) {
            log_file_.close();
        }
        log_file_.clear();
        log_file_path_.clear();
        log_file_bytes_ = 0;
        log_file_max_bytes_ = max_bytes;

        if (path.empty()) {
            return true;
        }

        std::error_code ec;
        if (path.has_parent_path() && !path.parent_path().empty()) {
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec) {
                return false;
            }
        }

        log_file_.open(path, std::ios::binary | std::ios::app);
        if (!log_file_.is_open()) {
            return false;
        }

        ec.clear();
        const auto existing_size = std::filesystem::file_size(path, ec);
        log_file_bytes_ = ec ? 0 : static_cast<std::size_t>(existing_size);
        log_file_path_ = path;
        return true;
    }

    // Returns a snapshot of recent plain-text log lines (oldest to newest).
    std::vector<std::string> recent_lines() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {ring_buffer_.begin(), ring_buffer_.end()};
    }

    // Monotonic counter incremented on every line pushed to the ring buffer.
    std::uint64_t recent_lines_seq() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ring_seq_;
    }

    void clear_recent_lines() {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_buffer_.clear();
        ++ring_seq_;
    }

    void set_ring_capacity(std::size_t cap) {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_capacity_ = cap;
        while (ring_buffer_.size() > ring_capacity_) {
            ring_buffer_.pop_front();
        }
        ++ring_seq_;
    }

    // Pre-formatted sink (also used by the templated overloads below).
    void log(LogLevel level, std::string_view tag, std::string_view message) {
        if (level < min_level_) {
            return;
        }

        std::lock_guard<std::mutex> lock(mutex_);

        // Format: [2024-01-15 10:30:45.123] [Tag] [LEVEL] Message
        const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now());
        const auto time = std::chrono::system_clock::to_time_t(now);
        struct tm tm_buf {};
#ifdef _WIN32
        localtime_s(&tm_buf, &time);
#else
        localtime_r(&time, &tm_buf);
#endif
        const int ms = static_cast<int>(now.time_since_epoch().count() % 1000);

        const auto timestamp = std::format(
            "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}",
            tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
            tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec, ms);

        // When color is disabled (pipe/file/NO_COLOR/Android), emit the plain
        // SGR-less line. Otherwise wrap each colored span with RESET so the
        // color never bleeds past the level label into the message or beyond
        // the newline.
        const char* tag_color   = use_color_ ? console_colors::CYAN  : "";
        const char* level_color = use_color_ ? level_to_color(level) : "";
        const char* reset_color = use_color_ ? console_colors::RESET : "";

        std::ostream& out = to_stderr_ ? std::cerr : std::cout;
        out << std::format("[{}] [{}{}{}] [{}{}{}] {}\n",
                           timestamp,
                           tag_color, tag, reset_color,
                           level_color, level_to_string(level), reset_color,
                           message) << std::flush;

        // Plain SGR-free line for the in-memory ring buffer and rotating file sink.
        const std::string clean_tag =
            (tag.find('\033') == std::string_view::npos) ? std::string(tag) : strip_sgr(tag);
        const std::string clean_msg =
            (message.find('\033') == std::string_view::npos) ? std::string(message) : strip_sgr(message);
        const std::string plain_line = std::format(
            "[{}] [{}] [{}] {}", timestamp, clean_tag, level_to_string(level), clean_msg);

        if (ring_capacity_ > 0) {
            while (ring_buffer_.size() >= ring_capacity_) {
                ring_buffer_.pop_front();
            }
            ring_buffer_.push_back(plain_line);
            ++ring_seq_;
        }

        write_log_file_locked(plain_line);

#ifdef __ANDROID__
        // Mirror to Android logcat so native engine logs are visible alongside
        // the Kotlin layer. stdout is not captured by logcat on release devices.
        int android_prio = ANDROID_LOG_UNKNOWN;
        switch (level) {
            case LogLevel::DEBUG:   android_prio = ANDROID_LOG_DEBUG; break;
            case LogLevel::INFO:    android_prio = ANDROID_LOG_INFO;  break;
            case LogLevel::WARNING: android_prio = ANDROID_LOG_WARN;  break;
            case LogLevel::ERROR:   android_prio = ANDROID_LOG_ERROR; break;
        }
        std::string tag_str(tag);
        std::string msg_str(message);
        __android_log_print(android_prio, tag_str.c_str(), "%s", msg_str.c_str());
#endif
    }

    // Pre-formatted messages: passed through verbatim, never re-formatted
    // (braces/% in dynamic strings stay literal).
    void debug(std::string_view tag, std::string_view message) { log(LogLevel::DEBUG, tag, message); }
    void info(std::string_view tag, std::string_view message) { log(LogLevel::INFO, tag, message); }
    void warning(std::string_view tag, std::string_view message) { log(LogLevel::WARNING, tag, message); }
    void error(std::string_view tag, std::string_view message) { log(LogLevel::ERROR, tag, message); }

    // Formatted overloads: info(tag, "loaded {} tiles", n), compile-time
    // checked via std::format_string.
    template <typename... Args>
    void debug(std::string_view tag, std::format_string<Args...> fmt, Args&&... args) {
        debug(tag, std::vformat(fmt.get(), std::make_format_args(args...)));
    }
    template <typename... Args>
    void info(std::string_view tag, std::format_string<Args...> fmt, Args&&... args) {
        info(tag, std::vformat(fmt.get(), std::make_format_args(args...)));
    }
    template <typename... Args>
    void warning(std::string_view tag, std::format_string<Args...> fmt, Args&&... args) {
        warning(tag, std::vformat(fmt.get(), std::make_format_args(args...)));
    }
    template <typename... Args>
    void error(std::string_view tag, std::format_string<Args...> fmt, Args&&... args) {
        error(tag, std::vformat(fmt.get(), std::make_format_args(args...)));
    }

private:
    Logger() = default;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    static constexpr std::string_view level_to_string(LogLevel level) {
        switch (level) {
            case LogLevel::DEBUG: return "DEBUG";
            case LogLevel::INFO: return "INFO";
            case LogLevel::WARNING: return "WARN";
            case LogLevel::ERROR: return "ERROR";
        }
        return "UNKNOWN";
    }

    static const char* level_to_color(LogLevel level) {
        switch (level) {
            case LogLevel::DEBUG: return console_colors::BLUE;
            case LogLevel::INFO: return console_colors::GREEN;
            case LogLevel::WARNING: return console_colors::YELLOW;
            case LogLevel::ERROR: return console_colors::RED;
        }
        return console_colors::WHITE;
    }

    static constexpr bool ascii_iequals(std::string_view a, std::string_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            auto ca = static_cast<unsigned char>(a[i]);
            auto cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    }

    void write_log_file_locked(const std::string& plain_line) {
        if (!log_file_.is_open()) {
            return;
        }
        const std::size_t line_bytes = plain_line.size() + 1;
        if (log_file_max_bytes_ > 0 && log_file_bytes_ > 0 &&
            log_file_bytes_ + line_bytes > log_file_max_bytes_) {
            log_file_.close();
            log_file_.clear();
            std::filesystem::path backup = log_file_path_;
            backup += ".1";
            std::error_code ec;
            std::filesystem::remove(backup, ec);
            ec.clear();
            std::filesystem::rename(log_file_path_, backup, ec);
            log_file_.open(log_file_path_, std::ios::binary | std::ios::trunc);
            log_file_bytes_ = 0;
            if (!log_file_.is_open()) {
                return;
            }
        }
        log_file_.write(plain_line.data(), static_cast<std::streamsize>(plain_line.size()));
        log_file_.put('\n');
        log_file_.flush();
        if (!log_file_.good()) {
            log_file_.close();
            log_file_.clear();
            return;
        }
        log_file_bytes_ += line_bytes;
    }

    LogLevel min_level_ = [] {
        // UPIX_LOG_LEVEL=debug|info|warn|warning|error (default INFO).
        if (const char* lvl = std::getenv("UPIX_LOG_LEVEL")) {
            const std::string_view s(lvl);
            if (ascii_iequals(s, "debug")) return LogLevel::DEBUG;
            if (ascii_iequals(s, "warn") || ascii_iequals(s, "warning")) return LogLevel::WARNING;
            if (ascii_iequals(s, "error") || ascii_iequals(s, "err")) return LogLevel::ERROR;
        }
        return LogLevel::INFO;
    }();
    const bool use_color_ = console_color_enabled();
    bool to_stderr_ = false;
    std::size_t ring_capacity_ = kDefaultRingCapacity;
    std::deque<std::string> ring_buffer_;
    std::uint64_t ring_seq_ = 0;
    std::filesystem::path log_file_path_;
    std::size_t log_file_max_bytes_ = kDefaultMaxLogBytes;
    std::size_t log_file_bytes_ = 0;
    std::ofstream log_file_;
    mutable std::mutex mutex_;
};

} // namespace upix

// Convenience macros. Single-string calls work unchanged; extra args are
// treated as std::format arguments:
//   LOG_INFO(tag, msg)                    -> literal/dynamic message
//   LOG_INFO(tag, "loaded {} tiles", n)   -> formatted at the call site
#define LOG_DEBUG(tag, ...) upix::Logger::instance().debug(tag __VA_OPT__(,) __VA_ARGS__)
#define LOG_INFO(tag, ...) upix::Logger::instance().info(tag __VA_OPT__(,) __VA_ARGS__)
#define LOG_WARNING(tag, ...) upix::Logger::instance().warning(tag __VA_OPT__(,) __VA_ARGS__)
#define LOG_ERROR(tag, ...) upix::Logger::instance().error(tag __VA_OPT__(,) __VA_ARGS__)
