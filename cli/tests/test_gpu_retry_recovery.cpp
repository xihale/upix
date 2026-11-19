// Device-loss recovery end-to-end: real GPU + real model + the real CLI.
//
// Drives the two recovery paths through an actual `upix-cli` process, using
// the test-only injections (both env-gated, default off, clearly marked in
// the production sources):
//
//   Part 1 — phenotype A (in-process retry):
//     UPIX_TEST_INJECT_VK_LOST=1 makes the first process_image_u8 call
//     process-wide fail once with a device-lost (transient) signature.
//     A 3-file directory batch must then lose exactly one file in round 1,
//     rebuild the whole Vulkan stack, re-run the failed file and finish
//     3/3 with an "attempt 1/2" recovery line in the log.
//
//   Part 2 — phenotype B (submit watchdog):
//     UPIX_TEST_INJECT_SUBMIT_STALL=1 fails the banded queue tier once
//     (forcing the legacy whole-image tier, where the async submit thread
//     lives) and then never completes the first submit. With a 1s watchdog
//     the CLI must report the stall error, NOT retry, and exit cleanly
//     within a bounded time instead of wedging on a dead fence.
//
// Protocol matches the other device tests: without a GPU, models or the CLI
// binary it SKIPS loudly (exit 0); a real regression FAILs (exit 1).
//
// Environment:
//   UPIX_TEST_MODELS_DIR  models directory (default ./models)
//   UPIX_TEST_MODEL       model name inside it (default: first available)
//   UPIX_TEST_CLI_BIN     upix-cli binary (default build/linux/x86_64/release/upix-cli)
//
// Built as `test_gpu_retry_recovery`.
#include "core/engine_setup.hpp"
#include "utils/image.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <unistd.h>
#include <sys/wait.h>
#include <vector>

namespace fs = std::filesystem;

using namespace upix;

namespace {

int g_failures = 0;

int check(bool cond, const std::string& what) {
    if (!cond) {
        std::println(stderr, "FAIL: {}", what);
        ++g_failures;
    }
    return cond ? 0 : 1;
}

int skip(const std::string& reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

std::string env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return (v != nullptr && v[0] != '\0') ? v : fallback;
}

struct ChildResult {
    int exit_code = -1;
    bool timed_out = false;
    std::string output;
};

// Run a child with the given extra environment, capturing stdout+stderr.
// SIGTERMs (never SIGKILLs) after `timeout` seconds — a hang is a FAIL, not
// something to paper over.
ChildResult run_child(const std::string& bin, const std::vector<std::string>& args,
                      const std::vector<std::pair<std::string, std::string>>& extra_env,
                      int timeout_secs) {
    ChildResult res;
    int out_pipe[2];
    if (pipe(out_pipe) != 0) {
        res.exit_code = -2;
        return res;
    }
    const auto start = std::chrono::steady_clock::now();
    const pid_t pid = fork();
    if (pid < 0) {
        res.exit_code = -2;
        return res;
    }
    if (pid == 0) {
        // Child: merge stderr into stdout, wire the pipe, apply env, exec.
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[0]);
        close(out_pipe[1]);
        for (const auto& [k, v] : extra_env) {
            setenv(k.c_str(), v.c_str(), 1);
        }
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(bin.c_str()));
        for (const auto& a : args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);
        execv(bin.c_str(), argv.data());
        _exit(127);
    }
    close(out_pipe[1]);
    char buf[4096];
    ssize_t n = 0;
    while ((n = read(out_pipe[0], buf, sizeof buf)) > 0) {
        res.output.append(buf, static_cast<size_t>(n));
    }
    close(out_pipe[0]);
    // Bounded wait: SIGTERM then SIGKILL as the last resort (a hung process
    // is exactly the failure this test exists to catch).
    for (;;) {
        int status = 0;
        const auto waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed > timeout_secs) {
            kill(pid, SIGTERM);
            sleep(5);
            int kill_status = 0;
            if (waitpid(pid, &kill_status, WNOHANG) == pid) {
                res.timed_out = true;
                res.exit_code = -1;
                break;
            }
            kill(pid, SIGKILL);
            waitpid(pid, &kill_status, 0);
            res.timed_out = true;
            res.exit_code = -1;
            break;
        }
        usleep(50 * 1000);
    }
    return res;
}

bool contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

int count_files(const fs::path& dir, const std::string& ext) {
    int n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() == ext) ++n;
    }
    return n;
}

// Deterministic 96x64 gradient PNG (small: a handful of tiles per image).
fs::path write_png(const fs::path& dir, const std::string& name) {
    const int w = 96, h = 64, c = 3;
    upix::Image img(w, h, c);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(w) +
                           static_cast<size_t>(x)) *
                              static_cast<size_t>(c);
            px[0] = static_cast<uint8_t>(x * 255 / (w - 1));
            px[1] = static_cast<uint8_t>(y * 255 / (h - 1));
            px[2] = ((y / 8) % 2 == 0) ? 32 : 224;
        }
    }
    const fs::path path = dir / name;
    auto saved = img.save(path, 90);
    if (!saved.has_value()) return {};
    return path;
}

} // namespace

int main() {
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string model_name = env_or("UPIX_TEST_MODEL", "");
    if (!fs::exists(models_dir) || fs::is_empty(models_dir)) {
        return skip("no models found in: " + models_dir);
    }
    auto probe = setup_engine(SetupDevice::GPU, models_dir, model_name);
    if (!probe.has_value()) {
        return skip("GPU engine + model setup failed: " + probe.error());
    }
    if (probe->engine->current_device() != DeviceType::GPU_VULKAN) {
        return skip("engine initialized on CPU, not Vulkan");
    }
    probe->engine.reset();

    fs::path cli_bin(env_or("UPIX_TEST_CLI_BIN", "build/linux/x86_64/release/upix-cli"));
    if (!fs::exists(cli_bin)) {
        return skip("upix-cli binary not found at: " + cli_bin.string() +
                    " (build it first: xmake build -y)");
    }

    const fs::path work = fs::temp_directory_path() /
                          ("upix_retry_recovery_" + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / "in");
    fs::create_directories(work / "out");

    for (const char* name : {"a.png", "b.png", "c.png"}) {
        if (write_png(work / "in", name).empty()) {
            fs::remove_all(work, ec);
            return skip("could not write test PNG inputs");
        }
    }

    // -m only when a model was named (empty -m would be a CLI11 error); the
    // CLI falls back to the first available model otherwise, same as setup.
    auto cli_args = [&](const std::string& in, const std::string& out) {
        std::vector<std::string> a{"--no-daemon", "--gpu", "--force",
                                   "-i", in, "-o", out,
                                   "--models", models_dir};
        if (!model_name.empty()) a.push_back("-m"), a.push_back(model_name);
        return a;
    };

    // ── Part 1: phenotype A — injected device loss recovers in-process ──────
    {
        fs::create_directories(work / "out_retry");
        ChildResult r = run_child(cli_bin.string(),
                                  cli_args((work / "in").string(),
                                           (work / "out_retry").string()),
                                  {{"UPIX_TEST_INJECT_VK_LOST", "1"}}, 300);
        if (check(!r.timed_out, "retry batch: CLI process hung (SIGTERM'd)")) {
            check(r.exit_code == 0,
                  "retry batch: CLI exited " + std::to_string(r.exit_code) +
                  " (want 0); output tail:\n" + r.output.substr(r.output.size() > 4000 ? r.output.size() - 4000 : 0));
            check(count_files(work / "out_retry", ".png") == 3,
                  "retry batch: expected 3 outputs, got " +
                  std::to_string(count_files(work / "out_retry", ".png")));
            check(contains(r.output, "attempt 1/"),
                  "retry batch: log missing the \"attempt 1/\" recovery line");
            check(contains(r.output, "3/3 succeeded"),
                  "retry batch: summary should say 3/3 succeeded");
        }
    }

    // ── Part 2: phenotype B — stalled submit becomes a clean error ──────────
    {
        fs::path single(work / "in" / "a.png");
        fs::path stall_out(work / "stall.webp");
        ChildResult r = run_child(cli_bin.string(),
                                  cli_args(single.string(), stall_out.string()),
                                  {{"UPIX_TEST_INJECT_SUBMIT_STALL", "1"},
                                   {"UPIX_GPU_SUBMIT_WATCHDOG_SECS", "1"}}, 120);
        if (check(!r.timed_out, "stall: CLI process hung (SIGTERM'd) — watchdog did not fire")) {
            check(r.exit_code != 0,
                  "stall: CLI exited 0 but the image must fail");
            check(contains(r.output, "stalled"),
                  "stall: log missing the stall error");
            check(!contains(r.output, "attempt 1/"),
                  "stall: retry must NOT trigger on a stalled submit thread");
            check(!fs::exists(stall_out),
                  "stall: no output should be published for a failed image");
        }
    }

    fs::remove_all(work, ec);

    if (g_failures == 0) {
        std::println("test_gpu_retry_recovery: all OK");
        return 0;
    }
    std::println(stderr, "FAIL: {} check(s) failed", g_failures);
    return 1;
}
