// Tests for share/core/serve/daemon_control.{hpp,cpp} and ServeDaemon edge cases.
// Uses mock LocalServer instances so no GPU or model files are needed.

#include "core/distributed/protocol.hpp"
#include "core/engine.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/serve/daemon.hpp"
#include "core/serve/daemon_control.hpp"
#include "utils/image.hpp"
#include "utils/local_socket.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <expected>

using namespace upix;  // NOLINT

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond);    \
            std::abort();                                                         \
        }                                                                         \
    } while (0)

namespace {

auto make_frame(MessageType type, const void* payload, uint32_t len)
    -> std::vector<uint8_t> {
    MessageHeader h{};
    h.type = type;
    h.payload_length = len;
    return Protocol::serialize(h, payload);
}

auto recv_serve_request(LocalSocket& sock,
                        ServeRequest& out_req,
                        std::string& out_in_path,
                        std::string& out_out_path) -> bool {
    uint8_t hbuf[Protocol::HEADER_SIZE]{};
    auto hr = sock.receive_all(hbuf, sizeof(hbuf));
    if (!hr) return false;
    auto hdr = Protocol::parse_header(hbuf);
    if (!hdr || hdr->type != MessageType::MSG_SERVE_REQUEST) return false;
    if (hdr->payload_length < sizeof(ServeRequest)) return false;

    std::vector<uint8_t> body(hdr->payload_length);
    auto br = sock.receive_all(body.data(), body.size());
    if (!br) return false;
    if (!Protocol::verify_frame(hbuf, body.data(), body.size())) {
        return false;
    }

    std::memcpy(&out_req, body.data(), sizeof(ServeRequest));
    const size_t paths_off = sizeof(ServeRequest);
    if (paths_off + out_req.input_path_length + out_req.output_path_length != body.size()) {
        return false;
    }
    out_in_path.assign(reinterpret_cast<const char*>(body.data() + paths_off),
                       out_req.input_path_length);
    out_out_path.assign(
        reinterpret_cast<const char*>(body.data() + paths_off + out_req.input_path_length),
        out_req.output_path_length);
    return true;
}

auto make_endpoint(const std::filesystem::path& dir, std::string_view name)
    -> std::string {
#ifdef _WIN32
    // Windows LocalServer expects a named-pipe name (no drive/directory separators).
    (void)dir;
    return "upix-sdc-" + std::to_string(current_pid()) + "-" + std::string(name);
#else
    return (dir / (std::string(name) + ".sock")).string();
#endif
}

class FakeServeEngine final : public Engine {
public:
    auto initialize(DeviceType preferred, int = -1) -> std::expected<void, EngineError> override {
        device_ = preferred;
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float*, float* output, int width, int height, int channels,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        const size_t n = static_cast<size_t>(width) * 2 * static_cast<size_t>(height) * 2 *
                         static_cast<size_t>(channels);
        std::fill_n(output, n, 0.5f);
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return device_; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "fake-serve-x2"; }
    int get_scale_factor() const override { return 2; }

private:
    DeviceType device_ = DeviceType::CPU;
};

template <typename Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    return pred();
}

}  // namespace

int main(int argc, char* argv[]) {
    if (auto rc = maybe_run_internal_serve_daemon(argc, argv)) {
        return *rc;
    }
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
                     ("upix_sdc_" + std::to_string(current_pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CHECK(!ec);

    // 1. current_executable_path & endpoint / pid-file checks.
    {
        auto exe = current_executable_path();
        CHECK(exe.has_value());
        CHECK(fs::exists(*exe));
        CHECK(fs::is_regular_file(*exe));

        const std::string missing_sock = make_endpoint(dir, "missing");
        CHECK(!daemon_endpoint_present(missing_sock));
        auto st = serve_daemon_status(missing_sock);
        CHECK(!st.running);
        CHECK(!st.stale);

        const auto pid_path = serve_pid_file_path(missing_sock);
        fs::create_directories(fs::path(pid_path).parent_path(), ec);
        {
            std::ofstream pf(pid_path, std::ios::binary);
            pf << "garbage-pid\n";
        }
        auto stale_st = serve_daemon_status(missing_sock);
        CHECK(!stale_st.running);
        CHECK(stale_st.stale);
        CHECK(!serve_daemon_stop(missing_sock));
        fs::remove(pid_path, ec);
    }

    // 2. ServeDaemon start fails cleanly on empty models_dir, populates err_out,
    //    and accepts idle_timeout(0/1).
    {
        const auto empty_models = dir / "empty_models";
        fs::create_directories(empty_models, ec);
        const std::string sock = make_endpoint(dir, "daemon_fail");
        ServeDaemon d;
        d.set_idle_timeout(0);
        d.set_idle_timeout(1);
        std::string start_err;
        int rc = d.start(sock, empty_models.string(), "", ServeDevice::CPU, &start_err);
        CHECK(rc != 0);
        CHECK(!start_err.empty());
        CHECK(start_err.find("no models found") != std::string::npos);
        CHECK(!daemon_endpoint_present(sock));
    }

    // 2b. ensure_serve_daemon_running fails fast (< 1 s) via startup handshake pipe
    //     when spawned daemon encounters empty models_dir, surfacing the exact error.
    {
        const auto empty_models = dir / "empty_models_spawn";
        fs::create_directories(empty_models, ec);
        const std::string sock = make_endpoint(dir, "spawn_fail");
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = ensure_serve_daemon_running(
            empty_models.string(), 10, err, sock, "", /*force_cpu=*/true);
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        CHECK(!ok);
        CHECK(elapsed < std::chrono::seconds(2));
        CHECK(err.find("no models found") != std::string::npos);
        CHECK(!daemon_endpoint_present(sock));
    }

    // 2c. ensure_serve_daemon_running honors cancellation immediately (< 200 ms).
    {
        const std::string sock = make_endpoint(dir, "spawn_cancel");
        std::atomic<bool> cancel{true};
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = ensure_serve_daemon_running(
            dir.string(), 10, err, sock, "", /*force_cpu=*/true, &cancel);
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        CHECK(!ok);
        CHECK(err == "cancelled");
        CHECK(elapsed < std::chrono::milliseconds(200));
    }

    // 3. Mock LocalServer: progress frames, force flag propagation, skipped=1, out_path.
    {
        const std::string sock_path = make_endpoint(dir, "mock_ok");
        const std::string expected_in = (dir / "input.png").lexically_normal().string();
        const std::string expected_out = (dir / "output.png").lexically_normal().string();
        LocalServer server;
        auto lres = server.listen(sock_path);
        CHECK(lres.has_value());
        CHECK(daemon_endpoint_present(sock_path));

        std::jthread srv([&]() {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);

            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));
            CHECK(req.force == 1);
            CHECK(in_p == expected_in);
            CHECK(out_p == expected_out);
            CHECK(std::string(req.model_name) == "test-model");

            ServeProgress p1{1, 2, 0};
            auto f1 = make_frame(MessageType::MSG_SERVE_PROGRESS, &p1, sizeof(p1));
            CHECK(sock->send_all(f1.data(), f1.size()).has_value());

            ServeProgress p2{2, 2, 1};
            auto f2 = make_frame(MessageType::MSG_SERVE_PROGRESS, &p2, sizeof(p2));
            CHECK(sock->send_all(f2.data(), f2.size()).has_value());

            const std::string resp_path = "/tmp/output_final.png";
            ServeResponse resp{};
            resp.ok = 1;
            resp.width = 128;
            resp.height = 96;
            resp.channels = 3;
            resp.out_path_length = static_cast<uint32_t>(resp_path.size());
            resp.skipped = 1;
            std::snprintf(resp.model_name, sizeof(resp.model_name), "%s", "resolved-model");

            std::vector<uint8_t> payload(sizeof(ServeResponse) + resp_path.size());
            std::memcpy(payload.data(), &resp, sizeof(ServeResponse));
            std::memcpy(payload.data() + sizeof(ServeResponse),
                        resp_path.data(), resp_path.size());
            auto rf = make_frame(MessageType::MSG_SERVE_RESPONSE,
                                 payload.data(), static_cast<uint32_t>(payload.size()));
            CHECK(sock->send_all(rf.data(), rf.size()).has_value());
        });

        ServeRequestArgs args;
        args.input_path = expected_in;
        args.output_path = expected_out;
        args.model_name = "test-model";
        args.output_format = "png";
        args.force = true;

        std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> ticks;
        ServeOutcome out = serve_request(
            args, sock_path, nullptr,
            [&](uint32_t done, uint32_t total, uint32_t stage) {
                ticks.emplace_back(done, total, stage);
            });
        srv.join();
        server.stop();

        CHECK(out.ok);
        CHECK(out.exit_code == 0);
        CHECK(out.skipped);
        CHECK(!out.cancelled);
        CHECK(out.width == 128);
        CHECK(out.height == 96);
        CHECK(out.channels == 3);
        CHECK(out.out_path == "/tmp/output_final.png");
        CHECK(out.model_name == "resolved-model");
        CHECK(ticks.size() == 2);
        CHECK(std::get<2>(ticks[0]) == 0);
        CHECK(std::get<2>(ticks[1]) == 1);
    }

    // 4. Mid-request cancellation wakes blocked serve_request promptly via shutdown_wake.
    {
        const std::string sock_path = make_endpoint(dir, "mock_cancel");
        LocalServer server;
        CHECK(server.listen(sock_path).has_value());

        std::jthread srv([&](std::stop_token stop_server) {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);
            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));
            ServeProgress p1{1, 10, 0};
            auto f1 = make_frame(MessageType::MSG_SERVE_PROGRESS, &p1, sizeof(p1));
            CHECK(sock->send_all(f1.data(), f1.size()).has_value());
            // Park holding socket open until client cancels and exits serve_request.
            while (!stop_server.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });

        ServeRequestArgs args;
        args.input_path = "/tmp/in.png";
        std::atomic<bool> cancel{false};
        const auto t0 = std::chrono::steady_clock::now();
        ServeOutcome out = serve_request(
            args, sock_path, &cancel,
            [&](uint32_t, uint32_t, uint32_t) { cancel.store(true); });
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        srv.request_stop();
        srv.join();
        server.stop();

        CHECK(!out.ok);
        CHECK(out.cancelled);
        CHECK(elapsed < std::chrono::seconds(2));
    }

    // 4b. Mid-request cancellation via std::stop_token wakes blocked serve_request
    //     via std::stop_callback without spawning CancelWatch.
    {
        const std::string sock_path = make_endpoint(dir, "mock_cancel_stop_token");
        LocalServer server;
        CHECK(server.listen(sock_path).has_value());

        std::jthread srv([&](std::stop_token stop_server) {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);
            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));
            ServeProgress p1{1, 10, 0};
            auto f1 = make_frame(MessageType::MSG_SERVE_PROGRESS, &p1, sizeof(p1));
            CHECK(sock->send_all(f1.data(), f1.size()).has_value());
            while (!stop_server.stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });

        ServeRequestArgs args;
        args.input_path = "/tmp/in.png";
        std::stop_source stop_source;
        std::atomic<bool> saw_progress{false};
        std::jthread canceller([&]() {
            while (!saw_progress.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            // Allow serve_request to block in receive_all() before stopping.
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            stop_source.request_stop();
        });

        const auto t0 = std::chrono::steady_clock::now();
        ServeOutcome out = serve_request(
            args, sock_path, nullptr,
            [&](uint32_t, uint32_t, uint32_t) {
                saw_progress.store(true, std::memory_order_release);
            },
            stop_source.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        canceller.join();
        srv.request_stop();
        srv.join();
        server.stop();

        CHECK(!out.ok);
        CHECK(out.cancelled);
        CHECK(elapsed < std::chrono::seconds(2));
    }

    // 4c. Pre-stopped std::stop_token returns cancelled immediately without connecting.
    {
        ServeRequestArgs args;
        args.input_path = "/tmp/in.png";
        std::stop_source pre_stopped;
        pre_stopped.request_stop();

        const auto t0 = std::chrono::steady_clock::now();
        ServeOutcome out = serve_request(
            args, make_endpoint(dir, "never_listened"), nullptr, nullptr,
            pre_stopped.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - t0;

        CHECK(!out.ok);
        CHECK(out.cancelled);
        CHECK(!out.transport_fallback);
        CHECK(elapsed < std::chrono::milliseconds(200));
    }

    // 5. Hostile oversized payload_length and bad checksum are rejected cleanly.
    for (int mode = 0; mode < 2; ++mode) {
        const std::string sock_path =
            make_endpoint(dir, "mock_bad_" + std::to_string(mode));
        LocalServer server;
        CHECK(server.listen(sock_path).has_value());

        std::jthread srv([&]() {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);
            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));

            if (mode == 0) {
                // Header claiming 64 MiB payload -> must reject before allocating.
                uint8_t raw_hdr[Protocol::HEADER_SIZE]{};
                uint32_t magic = Protocol::MAGIC;
                uint16_t type = static_cast<uint16_t>(MessageType::MSG_SERVE_RESPONSE);
                uint32_t len = 64u * 1024u * 1024u;
                uint32_t crc = 0;
                std::memcpy(raw_hdr + 0, &magic, 4);
                std::memcpy(raw_hdr + 4, &type, 2);
                std::memcpy(raw_hdr + 6, &len, 4);
                std::memcpy(raw_hdr + 10, &crc, 4);
                (void)sock->send_all(raw_hdr, sizeof(raw_hdr));
            } else {
                // Valid size, corrupted payload byte so checksum fails.
                ServeResponse resp{};
                resp.ok = 1;
                auto frame = make_frame(MessageType::MSG_SERVE_RESPONSE,
                                        &resp, sizeof(resp));
                frame.back() ^= 0xFF;
                (void)sock->send_all(frame.data(), frame.size());
            }
        });

        ServeRequestArgs args;
        args.input_path = "/tmp/bad.png";
        ServeOutcome out = serve_request(args, sock_path);
        srv.join();
        server.stop();

        CHECK(!out.ok);
        CHECK(out.exit_code != 0);
    }

    // 6. Legacy ServeResponse (sizeof - 8, no skipped/reserved0 tail) compatibility.
    {
        const std::string sock_path = make_endpoint(dir, "mock_legacy");
        LocalServer server;
        CHECK(server.listen(sock_path).has_value());

        std::jthread srv([&]() {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);
            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));

            const std::string legacy_path = "/tmp/legacy.png";
            ServeResponse resp{};
            resp.ok = 1;
            resp.width = 64;
            resp.height = 64;
            resp.channels = 4;
            resp.out_path_length = static_cast<uint32_t>(legacy_path.size());
            constexpr size_t kLegacySize = sizeof(ServeResponse) - 8;
            std::vector<uint8_t> payload(kLegacySize + legacy_path.size());
            std::memcpy(payload.data(), &resp, kLegacySize);
            std::memcpy(payload.data() + kLegacySize,
                        legacy_path.data(), legacy_path.size());
            auto frame = make_frame(MessageType::MSG_SERVE_RESPONSE,
                                    payload.data(), static_cast<uint32_t>(payload.size()));
            CHECK(sock->send_all(frame.data(), frame.size()).has_value());
        });

        ServeRequestArgs args;
        args.input_path = "/tmp/legacy_in.png";
        ServeOutcome out = serve_request(args, sock_path);
        srv.join();
        server.stop();

        CHECK(out.ok);
        CHECK(!out.skipped);
        CHECK(out.out_path == "/tmp/legacy.png");
    }

    // 7. ServeDaemon idle engine unload (including --idle-secs=0),
    //    g_engines_alive -> 0, current_loaded_model_meta() preserved,
    //    GpuDeepIdleReaper handle lifecycle, and lazy recreation on next request.
    {
#ifndef _WIN32
        setenv("UPIX_GPU_DEEP_IDLE_SECS", "1", 1);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "120", 1);
        reload_gpu_deep_idle_policy_from_env();
#endif
        const auto fake_models = dir / "fake_models";
        fs::create_directories(fake_models, ec);
        {
            std::ofstream(fake_models / "fake-serve-x2.param") << "7767517\n0 0\n";
            std::ofstream(fake_models / "fake-serve-x2.bin") << "0";
        }
        const auto in_png = dir / "tiny_in.png";
        const auto out_png = dir / "tiny_out.png";
        {
            Image img(16, 16, 3);
            std::fill(img.data(), img.data() + img.size(), static_cast<uint8_t>(120));
            CHECK(img.save(in_png, 90).has_value());
        }

        const std::string sock_path = make_endpoint(dir, "idle_recreate");
        std::atomic<int> create_count{0};
        ServeDaemon daemon;
        daemon.set_idle_timeout(0);  // --idle-secs=0: never exit, still unload engine
        daemon.set_engine_idle_timeout(std::chrono::seconds{1});
        daemon.set_engine_factory([&]() -> std::expected<std::unique_ptr<Engine>, std::string> {
            create_count.fetch_add(1, std::memory_order_relaxed);
            return std::make_unique<FakeServeEngine>();
        });

        std::string start_err;
        CHECK(daemon.start(sock_path, fake_models.string(), "fake-serve-x2",
                           ServeDevice::CPU, &start_err) == 0);
        CHECK(daemon.has_engine());
        CHECK(create_count.load() == 1);
        CHECK(live_engine_count() == 1);
        CHECK(GpuDeepIdleReaper::active_handles() == 1);
        CHECK(GpuDeepIdleReaper::is_running());

        auto meta_before = daemon.current_loaded_model_meta();
        CHECK(meta_before.first == "fake-serve-x2");
        CHECK(meta_before.second == 2);

        std::jthread run_thread([&]() { daemon.run(); });

        // Quiet period with active_conns_ == 0 unloads the engine & clears
        // g_engines_alive to 0 while keeping the socket and model metadata intact.
        CHECK(wait_until(
            [&] { return !daemon.has_engine() && live_engine_count() == 0; },
            std::chrono::milliseconds{3500}));
        CHECK(daemon_endpoint_present(sock_path));
        auto meta_while_idle = daemon.current_loaded_model_meta();
        CHECK(meta_while_idle.first == "fake-serve-x2");
        CHECK(meta_while_idle.second == 2);

        // With no Vulkan stack created (CPU FakeServeEngine), GpuDeepIdleReaper
        // stays parked with zero wakeups even after g_engines_alive drops to 0.
        const uint64_t sweeps_before = GpuDeepIdleReaper::sweep_count();
        std::this_thread::sleep_for(std::chrono::milliseconds{1200});
        CHECK(GpuDeepIdleReaper::sweep_count() == sweeps_before);

        // Next request with empty model_name transparently recreates the engine,
        // reloads the cached model, and completes normally.
        const uint64_t trims_before_req = trim_process_memory_count();
        ServeRequestArgs args;
        args.input_path = in_png.string();
        args.output_path = out_png.string();
        args.model_name = "";
        args.output_format = "png";
        args.force = true;
        ServeOutcome out = serve_request(args, sock_path);
        CHECK(out.ok);
        CHECK(out.exit_code == 0);
        CHECK(out.width == 32);
        CHECK(out.height == 32);
        CHECK(out.model_name == "fake-serve-x2");
        CHECK(fs::exists(out_png));
        CHECK(daemon.has_engine());
        CHECK(create_count.load() == 2);
        CHECK(live_engine_count() == 1);
        CHECK(wait_until([&] { return trim_process_memory_count() > trims_before_req; }, std::chrono::seconds{2}));

        daemon.stop();
        run_thread.join();
        CHECK(GpuDeepIdleReaper::active_handles() == 0);
        CHECK(!GpuDeepIdleReaper::is_running());

#ifndef _WIN32
        // UPIX_GPU_DEEP_IDLE_SECS=0 disables the deep-idle reaper for ServeDaemon too.
        setenv("UPIX_GPU_DEEP_IDLE_SECS", "0", 1);
        reload_gpu_deep_idle_policy_from_env();
        {
            const std::string sock_off = make_endpoint(dir, "idle_reaper_off");
            ServeDaemon daemon_off;
            daemon_off.set_idle_timeout(0);
            daemon_off.set_engine_idle_timeout(std::chrono::seconds{1});
            daemon_off.set_engine_factory([]() -> std::expected<std::unique_ptr<Engine>, std::string> {
                return std::make_unique<FakeServeEngine>();
            });
            CHECK(daemon_off.start(sock_off, fake_models.string(), "fake-serve-x2",
                                   ServeDevice::CPU, &start_err) == 0);
            CHECK(GpuDeepIdleReaper::active_handles() == 1);
            CHECK(!GpuDeepIdleReaper::is_running());
            daemon_off.stop();
        }
        CHECK(GpuDeepIdleReaper::active_handles() == 0);

        unsetenv("UPIX_GPU_DEEP_IDLE_SECS");
        unsetenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
        reload_gpu_deep_idle_policy_from_env();
#endif
    }

    // 9. serve_daemon_supports_config gating for bit_depth, multi-GPU, and pinned gpu_id.
    {
        ProcessingConfig cfg{};
        // Default Auto config is supported by running daemon.
        CHECK(serve_daemon_supports_config(cfg, false, false, true, -1));
        // Non-Auto bit depth is now supported over the daemon wire protocol.
        cfg.bit_depth = BitDepth::Bit16;
        CHECK(serve_daemon_supports_config(cfg, false, false, true, -1));
        cfg.bit_depth = BitDepth::Bit8;
        CHECK(serve_daemon_supports_config(cfg, false, false, true, -1));
        // Multi-GPU modes still fall back to inline batch execution.
        cfg.auto_multi_gpu = true;
        CHECK(!serve_daemon_supports_config(cfg, false, false, true, -1));
        cfg.auto_multi_gpu = false;
        cfg.gpu_ids = {0, 1};
        CHECK(!serve_daemon_supports_config(cfg, false, false, true, -1));
        cfg.gpu_ids.clear();
        // Single pinned GPU matches only when daemon is running on that exact GPU.
        cfg.gpu_id = 1;
        CHECK(serve_daemon_supports_config(cfg, false, false, true, 1));
        CHECK(!serve_daemon_supports_config(cfg, false, false, true, -1));
        CHECK(!serve_daemon_supports_config(cfg, false, false, false, 1));
        cfg.gpu_id = 0;
        CHECK(!serve_daemon_supports_config(cfg, false, false, true, 1));
    }

    // 10. Pid-file gpu_id metadata parsing (legacy 1-line and new 2-line format).
    {
        const std::string meta_sock = make_endpoint(dir, "pid_meta");
        LocalServer meta_srv;
        CHECK(meta_srv.listen(meta_sock).has_value());
        const auto pid_path = serve_pid_file_path(meta_sock);
        fs::create_directories(fs::path(pid_path).parent_path(), ec);
        {
            std::ofstream pf(pid_path, std::ios::binary | std::ios::trunc);
            pf << current_pid() << "\n";
        }
        const auto stLegacy = serve_daemon_status(meta_sock);
        CHECK(stLegacy.running);
        CHECK(stLegacy.gpu_id == -1);
        {
            std::ofstream pf(pid_path, std::ios::binary | std::ios::trunc);
            pf << current_pid() << "\ngpu_id=2\n";
        }
        const auto stPinned = serve_daemon_status(meta_sock);
        CHECK(stPinned.running);
        CHECK(stPinned.gpu_id == 2);
        fs::remove(pid_path, ec);
    }

    // 11. ServeRequestArgs::bit_depth wire forwarding over LocalSocket.
    {
        const std::string bd_sock = make_endpoint(dir, "mock_bit_depth");
        LocalServer server;
        CHECK(server.listen(bd_sock).has_value());

        std::jthread srv([&]() {
            auto acc = server.accept();
            CHECK(acc.has_value());
            auto sock = std::move(*acc);
            ServeRequest req{};
            std::string in_p, out_p;
            CHECK(recv_serve_request(*sock, req, in_p, out_p));
            CHECK(from_wire(req.encoder).bit_depth == BitDepth::Bit16);

            ServeResponse resp{};
            resp.ok = 1;
            resp.width = 64;
            resp.height = 64;
            resp.channels = 3;
            auto f = make_frame(MessageType::MSG_SERVE_RESPONSE, &resp, sizeof(resp));
            CHECK(sock->send_all(f.data(), f.size()).has_value());
        });

        ServeRequestArgs req_args{};
        req_args.input_path = (dir / "in16.png").string();
        req_args.output_path = (dir / "out16.png").string();
        req_args.model_name = "test-model";
        req_args.output_format = "png";
        req_args.bit_depth = BitDepth::Bit16;
        const ServeOutcome out = serve_request(req_args, bd_sock);
        CHECK(out.ok);
    }

    fs::remove_all(dir, ec);
    std::println("ALL SERVE DAEMON CONTROL TESTS PASSED");
    return 0;
}
