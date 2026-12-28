// Loopback regression test and benchmark for Coordinator::pump_session_submits.
//
// Exercises the real Coordinator over loopback TCP (ECDH+Ed25519 handshake,
// EncryptedSession, pump_session_submits, ClientTaskRun, DoneGuard,
// progress_sink, ordered_send, grant_front_send, and POSIX WakeSignal) using
// Coordinator::set_local_task_handler so no GPU or model weights are required.
//
// Checks:
//   1. Pipelined batch of 20 tasks: FIFO response order and median handoff
//      latency < 20 ms on POSIX (proving workers wake the pump immediately
//      instead of waiting for a 200 ms poll boundary).
//   2. Live MSG_TASK_PROGRESS delivery latency: whole-percent updates wake the
//      pump immediately (< 20 ms on POSIX) and duplicate sub-percent updates
//      are throttled.
//   3. Mid-batch MSG_TASK_CANCEL: immediately cancels running workers and keeps
//      the session usable for subsequent submits.
//   4. Coordinator::stop() during active work: wakes the blocked session via
//      session_socket->shutdown() and joins all workers cleanly without hanging.
//
// Pass --benchmark to print detailed latency numbers without enforcing the
// POSIX latency threshold (useful for capturing before/after baselines).
#include "core/distributed/coordinator.hpp"
#include "core/distributed/coordinator_internal.hpp"
#include "core/distributed/crypto_session.hpp"
#include "core/distributed/identity.hpp"
#include "core/distributed/protocol.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/codec_threads.hpp"
#include "utils/crypto_sodium.hpp"
#include "utils/image.hpp"
#include "utils/network.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <expected>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace upix;  // NOLINT

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

auto current_pid() -> int {
#ifdef _WIN32
    return ::_getpid();
#else
    return ::getpid();
#endif
}

auto client_handshake(TCPSocket& sock, const IdentityKey& server_identity,
                      const IdentityKey& client_identity)
    -> std::optional<EncryptedSession> {
    auto eph = sodium::x25519_keygen();
    KeyHelloMessage c_hello{};
    std::memcpy(c_hello.eph_pub, eph.public_key.data(), 32);
    std::memcpy(c_hello.id_pub, client_identity.public_key().data(), 32);
    {
        MessageHeader hh{};
        hh.type = MessageType::MSG_KEY_HELLO;
        hh.payload_length = sizeof(c_hello);
        auto wire = Protocol::serialize(hh, &c_hello);
        if (!sock.send_all(wire.data(), wire.size()).has_value()) return std::nullopt;
    }

    KeyHelloMessage s_hello{};
    {
        std::array<uint8_t, Protocol::HEADER_SIZE> hdr{};
        if (!sock.receive_all(hdr.data(), hdr.size()).has_value()) return std::nullopt;
        auto parsed = Protocol::parse_header(hdr);
        if (!parsed || parsed->type != MessageType::MSG_KEY_HELLO ||
            parsed->payload_length != sizeof(s_hello)) {
            return std::nullopt;
        }
        std::vector<uint8_t> payload(parsed->payload_length);
        if (!sock.receive_all(payload.data(), payload.size()).has_value()) return std::nullopt;
        std::memcpy(&s_hello, payload.data(), sizeof(s_hello));
    }

    std::array<uint8_t, 128> transcript{};
    std::memcpy(transcript.data() + 0, c_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 32, c_hello.id_pub, 32);
    std::memcpy(transcript.data() + 64, s_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 96, s_hello.id_pub, 32);
    std::array<uint8_t, 32> s_id_pub{};
    std::memcpy(s_id_pub.data(), s_hello.id_pub, 32);
    if (s_id_pub != server_identity.public_key()) return std::nullopt;
    std::array<uint8_t, 64> s_sig{};
    std::memcpy(s_sig.data(), s_hello.sig, 64);
    if (!sodium::ed25519_verify(s_id_pub, s_sig, transcript.data(), transcript.size())) {
        return std::nullopt;
    }

    EncryptedSession session;
    {
        std::array<uint8_t, 32> s_eph_pub{};
        std::memcpy(s_eph_pub.data(), s_hello.eph_pub, 32);
        session.activate(sodium::x25519_shared(eph.private_key, s_eph_pub));
    }
    {
        auto c_sig = client_identity.sign(transcript.data(), transcript.size());
        AuthProofMessage proof{};
        std::memcpy(proof.sig, c_sig.data(), 64);
        MessageHeader ph{};
        ph.type = MessageType::MSG_AUTH_PROOF;
        ph.payload_length = sizeof(proof);
        auto wire = session.seal(ph, &proof);
        if (!sock.send_all(wire.data(), wire.size()).has_value()) return std::nullopt;
    }

    {
        std::array<uint8_t, Protocol::HEADER_SIZE> hdr{};
        if (!sock.receive_all(hdr.data(), hdr.size()).has_value()) return std::nullopt;
        auto parsed = Protocol::parse_header(hdr);
        if (!parsed || parsed->payload_length > MAX_NETWORK_PAYLOAD) return std::nullopt;
        std::vector<uint8_t> wire(Protocol::HEADER_SIZE + parsed->payload_length);
        std::memcpy(wire.data(), hdr.data(), Protocol::HEADER_SIZE);
        if (parsed->payload_length > 0 &&
            !sock.receive_all(wire.data() + Protocol::HEADER_SIZE,
                              parsed->payload_length).has_value()) {
            return std::nullopt;
        }
        auto opened = session.open(wire.data(), wire.size());
        if (!opened || opened->first.type != MessageType::MSG_AUTH_RESPONSE ||
            opened->second.size() < sizeof(AuthResponse)) {
            return std::nullopt;
        }
        const auto* resp = reinterpret_cast<const AuthResponse*>(opened->second.data());
        if (resp->authenticated == 0) return std::nullopt;
    }
    return session;
}

auto send_sealed(TCPSocket& sock, EncryptedSession& session, MessageType type,
                 const void* payload, size_t len) -> bool {
    MessageHeader h{};
    h.type = type;
    h.payload_length = static_cast<uint32_t>(len);
    auto wire = session.seal(h, payload);
    return sock.send_all(wire.data(), wire.size()).has_value();
}

auto recv_sealed(TCPSocket& sock, EncryptedSession& session)
    -> std::optional<std::pair<MessageHeader, std::vector<uint8_t>>> {
    std::array<uint8_t, Protocol::HEADER_SIZE> hdr{};
    if (!sock.receive_all(hdr.data(), hdr.size()).has_value()) return std::nullopt;
    auto parsed = Protocol::parse_header(hdr);
    if (!parsed || parsed->payload_length > MAX_NETWORK_PAYLOAD) return std::nullopt;
    std::vector<uint8_t> wire(Protocol::HEADER_SIZE + parsed->payload_length);
    std::memcpy(wire.data(), hdr.data(), Protocol::HEADER_SIZE);
    if (parsed->payload_length > 0 &&
        !sock.receive_all(wire.data() + Protocol::HEADER_SIZE,
                          parsed->payload_length).has_value()) {
        return std::nullopt;
    }
    return session.open(wire.data(), wire.size());
}

auto make_tiny_png() -> std::vector<uint8_t> {
    Image img(8, 8, 3);
    std::memset(img.data(), 0x7F, img.size());
    auto saved = img.save_to_memory("png", 90);
    CHECK(saved.has_value());
    return std::move(*saved);
}

auto send_submit(TCPSocket& sock, EncryptedSession& session, const std::vector<uint8_t>& input_bytes,
                 const std::string& tag, const char* input_format = "png") -> bool {
    ClientTaskSubmit task{};
    std::strncpy(task.model_name, tag.c_str(), sizeof(task.model_name) - 1);
    std::strncpy(task.input_format, input_format, sizeof(task.input_format) - 1);
    std::strncpy(task.output_format, "jpg", sizeof(task.output_format) - 1);
    task.tile_size = 64;
    task.tile_overlap = 8;
    task.output_quality = 90;
    task.input_data_length = static_cast<uint32_t>(input_bytes.size());

    std::vector<uint8_t> payload(sizeof(task) + input_bytes.size());
    std::memcpy(payload.data(), &task, sizeof(task));
    std::memcpy(payload.data() + sizeof(task), input_bytes.data(), input_bytes.size());
    return send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                       payload.data(), payload.size());
}

struct TestCoordinatorEnv {
    std::filesystem::path dir;
    std::optional<IdentityKey> server_id;
    std::optional<IdentityKey> client_id;
    Coordinator coordinator;
    uint16_t port = 0;

    explicit TestCoordinatorEnv(uint16_t seed_offset) {
        dir = std::filesystem::temp_directory_path() /
              ("upix_pump_test_" + std::to_string(current_pid()) + "_" +
               std::to_string(seed_offset));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);

        server_id = IdentityKey::load_or_create(dir / "server.key");
        client_id = IdentityKey::load_or_create(dir / "client.key");

        auto ts = TrustStore::load(dir / "trust_store.json");
        ts.add(client_id->public_key(), "TestPhone", "2026-01-01T00:00:00Z");
        std::error_code ec;
        CHECK(ts.save(ec));

        coordinator.set_engine_idle_timeout(std::chrono::seconds(0));
        coordinator.set_trust_store_path(dir / "trust_store.json");
    }

    ~TestCoordinatorEnv() {
        coordinator.stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    void start(uint16_t seed_offset) {
        const uint16_t base = static_cast<uint16_t>(
            41000 + ((static_cast<uint32_t>(current_pid()) * 41u + seed_offset) % 18000u));
        for (uint16_t i = 0; i < 64; ++i) {
            const uint16_t candidate = static_cast<uint16_t>(base + i);
            if (coordinator.start(candidate, *server_id).has_value()) {
                port = candidate;
                return;
            }
        }
        CHECK(port != 0);
    }

    auto connect_authenticated() -> std::pair<TCPSocket, EncryptedSession> {
        TCPSocket sock;
        CHECK(sock.connect("127.0.0.1", port).has_value());
        sock.set_timeout(10000);
        auto session = client_handshake(sock, *server_id, *client_id);
        CHECK(session.has_value());

        ClientConnectRequest creq{};
        std::strncpy(creq.device_name, "TestPhone", sizeof(creq.device_name) - 1);
        const auto fp = fingerprint(client_id->public_key());
        std::strncpy(creq.fingerprint, fp.c_str(), sizeof(creq.fingerprint) - 1);
        CHECK(send_sealed(sock, *session, MessageType::MSG_CLIENT_CONNECT_REQUEST,
                          &creq, sizeof(creq)));

        auto cresp_frame = recv_sealed(sock, *session);
        CHECK(cresp_frame.has_value());
        CHECK(cresp_frame->first.type == MessageType::MSG_CLIENT_CONNECT_RESPONSE);
        CHECK(cresp_frame->second.size() >= sizeof(ClientConnectResponse));
        const auto* cresp = reinterpret_cast<const ClientConnectResponse*>(
            cresp_frame->second.data());
        CHECK(cresp->approved == 1);
        return {std::move(sock), std::move(*session)};
    }
};

auto median_ms(std::vector<double> values) -> double {
    CHECK(!values.empty());
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];
    return 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

}  // namespace

int main(int argc, char** argv) {
    bool benchmark_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--benchmark") {
            benchmark_only = true;
        }
    }

    sodium::init();
    const auto png_bytes = make_tiny_png();

    // ── 1. Pipelined 20-image batch handoff latency + FIFO order ────────────
    // Drives 10 pipelined pairs (20 images total): each pair submits two tasks
    // back-to-back and waits for both responses before sending the next pair.
    // Within each pair, task B finishes its work while task A is still running
    // and parks in ordered_send() waiting for grant_front_send(). When task A
    // finishes, the socket is quiet: only a worker wake signal can wake the
    // pump immediately instead of stalling on a 200 ms poll timeout.
    {
        constexpr int kBatchSize = 20;
        constexpr auto kLeadWork = std::chrono::milliseconds(25);
        constexpr auto kFollowWork = std::chrono::milliseconds(5);

        TestCoordinatorEnv env(10);
        std::mutex ts_mtx;
        std::vector<std::chrono::steady_clock::time_point> lead_done_at(kBatchSize);

        env.coordinator.set_local_task_handler(
            [&](const std::string& model_name, int, int, int, std::function<void(float)>,
                const std::atomic<bool>*) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                const int idx = std::stoi(model_name);
                if (idx % 2 == 0) {
                    std::this_thread::sleep_for(kLeadWork);
                    std::lock_guard<std::mutex> lk(ts_mtx);
                    lead_done_at[static_cast<size_t>(idx)] = std::chrono::steady_clock::now();
                } else {
                    std::this_thread::sleep_for(kFollowWork);
                }
                std::vector<uint8_t> out(model_name.begin(), model_name.end());
                return out;
            });
        env.start(10);

        auto [sock, session] = env.connect_authenticated();

        std::vector<double> handoff_latencies_ms;
        handoff_latencies_ms.reserve(kBatchSize / 2);
        const auto batch_t0 = std::chrono::steady_clock::now();

        for (int pair = 0; pair < kBatchSize / 2; ++pair) {
            const int idx_a = pair * 2;
            const int idx_b = pair * 2 + 1;
            CHECK(send_submit(sock, session, png_bytes, std::to_string(idx_a)));
            CHECK(send_submit(sock, session, png_bytes, std::to_string(idx_b)));

            for (int expected_idx : {idx_a, idx_b}) {
                std::optional<std::pair<MessageHeader, std::vector<uint8_t>>> frame;
                for (;;) {
                    frame = recv_sealed(sock, session);
                    CHECK(frame.has_value());
                    if (frame->first.type == MessageType::MSG_TASK_PROGRESS) {
                        continue;
                    }
                    break;
                }
                const auto recv_t = std::chrono::steady_clock::now();
                CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
                CHECK(frame->second.size() >= sizeof(ClientTaskResponse));
                ClientTaskResponse resp{};
                std::memcpy(&resp, frame->second.data(), sizeof(resp));
                CHECK(resp.success == 1);

                const std::string body(
                    reinterpret_cast<const char*>(frame->second.data() + sizeof(ClientTaskResponse)),
                    frame->second.size() - sizeof(ClientTaskResponse));
                CHECK(body == std::to_string(expected_idx));

                if (expected_idx == idx_b) {
                    std::chrono::steady_clock::time_point done_t;
                    {
                        std::lock_guard<std::mutex> lk(ts_mtx);
                        done_t = lead_done_at[static_cast<size_t>(idx_a)];
                    }
                    const double latency_ms =
                        std::chrono::duration<double, std::milli>(recv_t - done_t).count();
                    handoff_latencies_ms.push_back(latency_ms);
                }
            }
        }

        const double total_batch_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - batch_t0).count();
        const double total_handoff_ms = std::accumulate(
            handoff_latencies_ms.begin(), handoff_latencies_ms.end(), 0.0);
        const double med_handoff_ms = median_ms(handoff_latencies_ms);
        const double max_handoff_ms = *std::max_element(
            handoff_latencies_ms.begin(), handoff_latencies_ms.end());

        std::println("BENCH pipelined_20_batch: total_batch={:.2f}ms "
                     "total_handoff={:.2f}ms median_handoff={:.2f}ms max_handoff={:.2f}ms",
                     total_batch_ms, total_handoff_ms, med_handoff_ms, max_handoff_ms);

        if (!benchmark_only) {
            CHECK(med_handoff_ms < 20.0);
        }
        sock.close();
        env.coordinator.stop();
    }

    // ── 2. Live MSG_TASK_PROGRESS delivery latency + whole-percent throttling
    {
        TestCoordinatorEnv env(100);
        std::mutex ts_mtx;
        std::vector<std::pair<int, std::chrono::steady_clock::time_point>> emitted;

        env.coordinator.set_local_task_handler(
            [&](const std::string&, int, int, int, std::function<void(float)> progress_sink,
                const std::atomic<bool>*) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                // Sleep briefly so the pump is already parked in wait_readable.
                std::this_thread::sleep_for(std::chrono::milliseconds(30));

                const float steps[] = {0.251f, 0.259f, 0.50f, 0.75f};
                for (float frac : steps) {
                    const int pct = static_cast<int>(frac * 100.0f);
                    if (pct != 25 || emitted.empty()) {
                        std::lock_guard<std::mutex> lk(ts_mtx);
                        emitted.emplace_back(pct, std::chrono::steady_clock::now());
                    }
                    progress_sink(frac);
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                }
                return std::vector<uint8_t>{'o', 'k'};
            });
        env.start(100);

        auto [sock, session] = env.connect_authenticated();
        CHECK(send_submit(sock, session, png_bytes, "progress_test"));

        std::vector<std::pair<uint32_t, std::chrono::steady_clock::time_point>> received;
        for (;;) {
            auto frame = recv_sealed(sock, session);
            CHECK(frame.has_value());
            if (frame->first.type == MessageType::MSG_TASK_PROGRESS) {
                CHECK(frame->second.size() >= sizeof(TaskProgress));
                TaskProgress tp{};
                std::memcpy(&tp, frame->second.data(), sizeof(tp));
                if (tp.stage == 0) {
                    received.emplace_back(tp.percent, std::chrono::steady_clock::now());
                }
                continue;
            }
            CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
            break;
        }

        if (!benchmark_only) {
            // Duplicate 25% (0.251 and 0.259) must be throttled to a single frame.
            CHECK(received.size() == 3);
            CHECK(received[0].first == 25);
            CHECK(received[1].first == 50);
            CHECK(received[2].first == 75);
        }

        std::vector<double> progress_latencies_ms;
        {
            std::lock_guard<std::mutex> lk(ts_mtx);
            for (const auto& [pct, recv_t] : received) {
                for (const auto& [epct, emit_t] : emitted) {
                    if (epct == static_cast<int>(pct)) {
                        progress_latencies_ms.push_back(
                            std::chrono::duration<double, std::milli>(recv_t - emit_t).count());
                        break;
                    }
                }
            }
        }
        if (!progress_latencies_ms.empty()) {
            const double med_prog_ms = median_ms(progress_latencies_ms);
            const double max_prog_ms = *std::max_element(
                progress_latencies_ms.begin(), progress_latencies_ms.end());
            std::println("BENCH progress_delivery: received={}/3 median={:.2f}ms max={:.2f}ms", received.size(),
                         med_prog_ms, max_prog_ms);
            if (!benchmark_only) {
                CHECK(med_prog_ms < 20.0);
            }
        } else {
            std::println("BENCH progress_delivery: received=0/3");
        }
        sock.close();
        env.coordinator.stop();
    }

    // ── 3. MSG_TASK_CANCEL during active work ───────────────────────────────
    {
        TestCoordinatorEnv env(200);
        std::atomic<bool> task_started{false};

        env.coordinator.set_local_task_handler(
            [&](const std::string& model_name, int, int, int, std::function<void(float)>,
                const std::atomic<bool>* cancel_flag) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                if (model_name == "cancel_me") {
                    task_started.store(true, std::memory_order_release);
                    for (int i = 0; i < 400; ++i) {
                        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                            return std::unexpected(CoordinatorError{7, "canceled"});
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    return std::vector<uint8_t>{'l', 'a', 't', 'e'};
                }
                return std::vector<uint8_t>{'a', 'l', 'i', 'v', 'e'};
            });
        env.start(200);

        auto [sock, session] = env.connect_authenticated();
        CHECK(send_submit(sock, session, png_bytes, "cancel_me"));
        while (!task_started.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const uint64_t trim_before_cancel = trim_process_memory_count();
        const auto cancel_t0 = std::chrono::steady_clock::now();
        CHECK(send_sealed(sock, session, MessageType::MSG_TASK_CANCEL, nullptr, 0));

        auto frame = recv_sealed(sock, session);
        const double cancel_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - cancel_t0).count();
        CHECK(frame.has_value());
        CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
        ClientTaskResponse resp{};
        std::memcpy(&resp, frame->second.data(), sizeof(resp));
        CHECK(resp.success == 0);
        CHECK(std::string_view(resp.error_message).find("canceled") != std::string_view::npos);
        for (int i = 0; i < 100 && trim_process_memory_count() <= trim_before_cancel; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(trim_process_memory_count() > trim_before_cancel);
        std::println("OK cancel_during_active_work: {:.2f}ms", cancel_ms);

        // Session must remain usable after cancel.
        CHECK(send_submit(sock, session, png_bytes, "after_cancel"));
        for (;;) {
            auto next = recv_sealed(sock, session);
            CHECK(next.has_value());
            if (next->first.type == MessageType::MSG_TASK_PROGRESS) continue;
            CHECK(next->first.type == MessageType::MSG_CLIENT_RESPONSE);
            ClientTaskResponse r2{};
            std::memcpy(&r2, next->second.data(), sizeof(r2));
            CHECK(r2.success == 1);
            break;
        }
        sock.close();
        env.coordinator.stop();
    }

    // ── 4. Coordinator::stop() during active work ───────────────────────────
    {
        TestCoordinatorEnv env(300);
        std::atomic<bool> task_started{false};
        std::atomic<bool> saw_cancel{false};

        env.coordinator.set_local_task_handler(
            [&](const std::string&, int, int, int, std::function<void(float)>,
                const std::atomic<bool>* cancel_flag) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                task_started.store(true, std::memory_order_release);
                for (int i = 0; i < 400; ++i) {
                    if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                        saw_cancel.store(true, std::memory_order_release);
                        return std::unexpected(CoordinatorError{7, "canceled"});
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return std::vector<uint8_t>{'x'};
            });
        env.start(300);

        auto [sock, session] = env.connect_authenticated();
        CHECK(send_submit(sock, session, png_bytes, "stop_me"));
        while (!task_started.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const auto stop_t0 = std::chrono::steady_clock::now();
        env.coordinator.stop();
        const double stop_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - stop_t0).count();
        CHECK(saw_cancel.load(std::memory_order_acquire));
        CHECK(stop_ms < 2000.0);
        std::println("OK stop_during_active_work: {:.2f}ms", stop_ms);
        sock.close();
    }

    // ── 5. ScopedCodecThreadBudget propagation on worker & prefetch threads ──
    {
        TestCoordinatorEnv env(400);
        const int expected_budget =
            detail::plan_coordinator_codec_thread_budgets(std::thread::hardware_concurrency()).worker_codec_threads;
        CHECK(expected_budget >= 1);
        CHECK(current_codec_thread_budget() == 0);

        // Encode a tiny WebP payload so both inline decode and ahead-decode
        // exercise WebP decoding under the active worker budget.
        Image tiny_img(16, 16, 3);
        std::fill(tiny_img.data(), tiny_img.data() + tiny_img.size(), uint8_t{120});
        auto webp_res = tiny_img.save_to_memory("webp", 85);
        CHECK(webp_res.has_value());
        const auto& webp_bytes = *webp_res;

        constexpr int kNumSubmits = 5;
        std::mutex obs_mtx;
        std::vector<int> observed_budgets;
        std::atomic<int> inflight_count{0};
        std::atomic<bool> release_gate{false};

        env.coordinator.set_local_task_handler(
            [&](const std::string& model_name, int w, int h, int c, std::function<void(float)>,
                const std::atomic<bool>*) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                CHECK(w == 16 && h == 16 && c == 3);
                const int active_budget = current_codec_thread_budget();
                {
                    std::lock_guard<std::mutex> lk(obs_mtx);
                    observed_budgets.push_back(active_budget);
                }
                const int idx = std::stoi(model_name);
                if (idx < static_cast<int>(detail::kCoordinatorMaxInflightTasks)) {
                    inflight_count.fetch_add(1, std::memory_order_release);
                    while (!release_gate.load(std::memory_order_acquire)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                }
                std::vector<uint8_t> out(model_name.begin(), model_name.end());
                return out;
            });
        env.start(400);

        auto [sock, session] = env.connect_authenticated();

        // Submit 5 tasks back-to-back: tasks 0..2 fill kMaxInflightTasks (3)
        // while held at the gate, so task 3 triggers start_ahead_decode() on
        // the queued head entry before slots open up.
        for (int i = 0; i < kNumSubmits; ++i) {
            CHECK(send_submit(sock, session, webp_bytes, std::to_string(i), "webp"));
        }
        for (int wait_i = 0; wait_i < 200; ++wait_i) {
            if (inflight_count.load(std::memory_order_acquire) >=
                static_cast<int>(detail::kCoordinatorMaxInflightTasks)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Brief pause so pump_session_submits stages task 3 and launches ahead-decode.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        release_gate.store(true, std::memory_order_release);

        for (int i = 0; i < kNumSubmits; ++i) {
            for (;;) {
                auto frame = recv_sealed(sock, session);
                CHECK(frame.has_value());
                if (frame->first.type == MessageType::MSG_TASK_PROGRESS) continue;
                CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
                CHECK(frame->second.size() >= sizeof(ClientTaskResponse));
                ClientTaskResponse resp{};
                std::memcpy(&resp, frame->second.data(), sizeof(resp));
                CHECK(resp.success == 1);
                std::string payload(reinterpret_cast<const char*>(frame->second.data() + sizeof(ClientTaskResponse)),
                                    resp.result_data_length);
                CHECK(payload == std::to_string(i));
                break;
            }
        }

        sock.close();
        env.coordinator.stop();

        CHECK(current_codec_thread_budget() == 0);
        CHECK(observed_budgets.size() == static_cast<size_t>(kNumSubmits));
        for (int budget : observed_budgets) {
            CHECK(budget == expected_budget);
            CHECK(budget >= 1);
        }
        std::println("OK coordinator_codec_thread_budgets: {} workers observed budget={}", observed_budgets.size(),
                     expected_budget);
    }

    // ── 6. MSG_TASK_CANCEL while a second pipelined worker is parked in ordered_send
    {
        TestCoordinatorEnv env(400);
        std::atomic<bool> first_started{false};
        std::atomic<bool> second_finished_work{false};

        env.coordinator.set_local_task_handler(
            [&](const std::string& model_name, int, int, int, std::function<void(float)>,
                const std::atomic<bool>* cancel_flag) -> std::expected<std::vector<uint8_t>, CoordinatorError> {
                if (model_name == "slow_first") {
                    first_started.store(true, std::memory_order_release);
                    for (int i = 0; i < 400; ++i) {
                        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                            return std::unexpected(CoordinatorError{7, "canceled"});
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    return std::vector<uint8_t>{'1'};
                }
                if (model_name == "fast_second") {
                    second_finished_work.store(true, std::memory_order_release);
                    return std::vector<uint8_t>{'2'};
                }
                return std::vector<uint8_t>{'o', 'k'};
            });
        env.start(400);

        auto [sock, session] = env.connect_authenticated();
        CHECK(send_submit(sock, session, png_bytes, "slow_first"));
        CHECK(send_submit(sock, session, png_bytes, "fast_second"));
        while (!first_started.load(std::memory_order_acquire) ||
               !second_finished_work.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        // Give fast_second time to park unconditionally on send_order_cv.wait().
        std::this_thread::sleep_for(std::chrono::milliseconds(25));

        const auto cancel_t0 = std::chrono::steady_clock::now();
        CHECK(send_sealed(sock, session, MessageType::MSG_TASK_CANCEL, nullptr, 0));

        // Both tasks must emit terminal responses without hanging on send_order_cv.
        int responses_seen = 0;
        while (responses_seen < 2) {
            auto frame = recv_sealed(sock, session);
            CHECK(frame.has_value());
            if (frame->first.type == MessageType::MSG_TASK_PROGRESS) continue;
            CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
            ++responses_seen;
        }
        const double cancel_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cancel_t0).count();
        CHECK(cancel_ms < 1000.0);
        std::println("OK pipelined_ordered_send_cancel: {:.2f}ms", cancel_ms);

        // Session remains usable after canceling a pipelined batch.
        CHECK(send_submit(sock, session, png_bytes, "after_pipelined_cancel"));
        for (;;) {
            auto next = recv_sealed(sock, session);
            CHECK(next.has_value());
            if (next->first.type == MessageType::MSG_TASK_PROGRESS) continue;
            CHECK(next->first.type == MessageType::MSG_CLIENT_RESPONSE);
            ClientTaskResponse r2{};
            std::memcpy(&r2, next->second.data(), sizeof(r2));
            CHECK(r2.success == 1);
            break;
        }
        sock.close();
        env.coordinator.stop();
    }

    std::println("ALL COORDINATOR PUMP TESTS PASSED");
    return 0;
}
