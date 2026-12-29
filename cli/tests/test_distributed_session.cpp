// Loopback test for the persistent phone↔PC session loop in Coordinator.
//
// One TCP connection runs: ECDH+Ed25519 handshake → CONNECT_REQUEST/RESPONSE
// (auto-approved via a pre-seeded TrustStore) → CLIENT_SUBMIT → response →
// CLIENT_SUBMIT → response. Receiving the SECOND response on the same
// connection is the regression guard: the old one-shot server closed after
// the first CLIENT_RESPONSE, so submit #2 would hit a dead socket.
//
// The submit uses a deliberately missing model name, so both tasks fail
// fast inside process_locally (engine/model not ready) with success=0 —
// exactly the per-task-failure path that must keep the session usable.
// No GPU/model files are required for this test.
//
// Built via the xmake `test_distributed_session` target; aborts on failure.
#include "core/distributed/coordinator.hpp"
#include "core/distributed/protocol.hpp"
#include "core/distributed/crypto_session.hpp"
#include "core/distributed/identity.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/animated_image.hpp"
#include "utils/crypto_sodium.hpp"
#include "utils/image.hpp"
#include "utils/network.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <print>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif
#include <vector>
#include <expected>
using namespace upix;  // NOLINT

namespace upix {

struct CoordinatorTestAccess {
    using CapturedSubmit = Coordinator::CapturedSubmit;

    static void stage_chunk_data(CapturedSubmit& cap,
                                 std::vector<uint8_t>&& chunk,
                                 uint32_t want) {
        Coordinator::stage_chunk_data(cap, std::move(chunk), want);
    }

    static void start_ahead_decode(Coordinator& coord, CapturedSubmit& cap) {
        coord.start_ahead_decode(cap);
    }

    static bool capture_input_complete(Coordinator& coord,
                                       const CapturedSubmit& cap) {
        return coord.capture_input_complete(cap);
    }

    static bool assemble_capture(Coordinator& coord,
                                 CapturedSubmit& cap,
                                 ClientTaskSubmit& task_out,
                                 std::vector<uint8_t>& input_out,
                                 std::string& err) {
        return coord.assemble_capture(cap, task_out, input_out, err);
    }

    static auto prepare_task_input(Coordinator& coord, const ClientTaskSubmit& task,
                                   const std::vector<uint8_t>& compressed, std::vector<uint8_t>& pixels_out,
                                   int& width_out, int& height_out, int& channels_out,
                                   ImageMetadata& metadata_out) -> std::optional<std::string> {
        bool is_animated = false;
        int frame_count = 1;
        std::string animated_input_format;
        return coord.prepare_task_input(task, compressed, pixels_out, width_out, height_out, channels_out, metadata_out,
                                        is_animated, frame_count, animated_input_format);
    }

    static bool release_engine_if_idle(Coordinator& coord) { return coord.release_engine_if_idle(); }
};

}  // namespace upix

namespace {

class FakePayloadTestEngine final : public Engine {
public:
    explicit FakePayloadTestEngine(int delay_ms = 0) : delay_ms_(delay_ms) {}

    auto initialize(DeviceType preferred, int = -1) -> std::expected<void, EngineError> override {
        device_ = preferred;
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        if (delay_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height) *
                         static_cast<size_t>(channels);
        std::memcpy(output, input, n * sizeof(float));
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    DeviceType current_device() const override { return device_; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "fake-payload-x1"; }
    int get_scale_factor() const override { return 1; }

private:
    DeviceType device_ = DeviceType::CPU;
    int delay_ms_ = 0;
};

auto current_pid() -> int {
#ifdef _WIN32
    return ::_getpid();
#else
    return ::getpid();
#endif
}

auto dup_stdout_fd() -> int {
#ifdef _WIN32
    return ::_dup(::_fileno(stdout));
#else
    return ::dup(STDOUT_FILENO);
#endif
}

void restore_stdout_fd(int saved_fd) {
#ifdef _WIN32
    ::_dup2(saved_fd, ::_fileno(stdout));
    ::_close(saved_fd);
#else
    ::dup2(saved_fd, STDOUT_FILENO);
    ::close(saved_fd);
#endif
}
}  // namespace

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

// Client side of the ECDH+signature handshake, strict-MITM against the
// server's known identity key (mirrors jni_bridge.cpp run_client_handshake).
auto client_handshake(TCPSocket& sock, const IdentityKey& server_identity,
                      const IdentityKey& client_identity)
    -> std::optional<EncryptedSession> {
    // (1) Send client KEY_HELLO (plaintext, no signature).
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

    // (2) Receive server KEY_HELLO (eph + id + transcript signature).
    KeyHelloMessage s_hello{};
    {
        std::vector<uint8_t> hdr(Protocol::HEADER_SIZE);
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

    // (3) Transcript c_eph||c_id||s_eph||s_id, verify server signature.
    std::array<uint8_t, 128> transcript{};
    std::memcpy(transcript.data() + 0,  c_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 32, c_hello.id_pub,  32);
    std::memcpy(transcript.data() + 64, s_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 96, s_hello.id_pub,  32);
    std::array<uint8_t, 32> s_id_pub{};
    std::memcpy(s_id_pub.data(), s_hello.id_pub, 32);
    if (s_id_pub != server_identity.public_key()) {
        std::println(stderr, "server identity mismatch (MITM check failed)");
        return std::nullopt;
    }
    std::array<uint8_t, 64> s_sig{};
    std::memcpy(s_sig.data(), s_hello.sig, 64);
    if (!sodium::ed25519_verify(s_id_pub, s_sig, transcript.data(), transcript.size())) {
        return std::nullopt;
    }

    // (4) Derive session key, send AUTH_PROOF with our transcript signature.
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

    // (5) Receive encrypted AUTH_RESPONSE.
    {
        std::vector<uint8_t> hdr(Protocol::HEADER_SIZE);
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

auto make_task(const std::vector<uint8_t>& image_bytes, const char* model_name,
               const char* input_format, uint32_t tile_size) -> ClientTaskSubmit {
    ClientTaskSubmit task{};
    std::strncpy(task.model_name, model_name, sizeof(task.model_name) - 1);
    std::strncpy(task.input_format, input_format, sizeof(task.input_format) - 1);
    std::strncpy(task.output_format, "jpg", sizeof(task.output_format) - 1);
    task.tile_size = tile_size;
    task.tile_overlap = 8;
    task.output_quality = 90;
    task.input_data_length = static_cast<uint32_t>(image_bytes.size());
    return task;
}

auto recv_sealed(TCPSocket& sock, EncryptedSession& session)
    -> std::optional<std::pair<MessageHeader, std::vector<uint8_t>>> {
    std::vector<uint8_t> hdr(Protocol::HEADER_SIZE);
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

// Send one CLIENT_SUBMIT (struct + encoded file bytes) and drain frames until
// the terminal MSG_CLIENT_RESPONSE. Returns the parsed response + assembled
// result payload, or nullopt on transport/protocol failure.
auto submit_and_await(TCPSocket& sock, EncryptedSession& session,
                      const std::vector<uint8_t>& png_bytes, const char* model_name,
                      uint32_t tile_size = 64, const char* input_format = "png")
    -> std::optional<std::pair<ClientTaskResponse, std::vector<uint8_t>>> {
    ClientTaskSubmit task = make_task(png_bytes, model_name, input_format, tile_size);

    std::vector<uint8_t> payload(sizeof(task) + png_bytes.size());
    std::memcpy(payload.data(), &task, sizeof(task));
    std::memcpy(payload.data() + sizeof(task), png_bytes.data(), png_bytes.size());
    if (!send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                     payload.data(), payload.size())) {
        return std::nullopt;
    }

    std::vector<uint8_t> result;
    bool have_response = false;
    size_t expected_total = 0;
    while (true) {
        auto frame = recv_sealed(sock, session);
        if (!frame) return std::nullopt;
        if (frame->first.type == MessageType::MSG_TASK_PROGRESS) {
            continue;  // streamed progress; not asserted here
        }
        if (frame->first.type == MessageType::MSG_CLIENT_DATA) {
            if (!have_response) return std::nullopt;
            result.insert(result.end(), frame->second.begin(), frame->second.end());
            if (result.size() >= expected_total) break;
            continue;
        }
        if (frame->first.type != MessageType::MSG_CLIENT_RESPONSE) return std::nullopt;
        have_response = true;
        result = std::move(frame->second);
        if (result.size() < sizeof(ClientTaskResponse)) return std::nullopt;
        const auto* hdr = reinterpret_cast<const ClientTaskResponse*>(result.data());
        expected_total = sizeof(ClientTaskResponse) + hdr->result_data_length;
        if (result.size() >= expected_total) break;
    }
    ClientTaskResponse resp{};
    std::memcpy(&resp, result.data(), sizeof(resp));
    result.erase(result.begin(), result.begin() + sizeof(resp));
    return std::make_pair(resp, std::move(result));
}

// Drain frames after a submit until the terminal MSG_CLIENT_RESPONSE (+
// CLIENT_DATA continuations) assembles the full result. `on_progress` runs
// for every streamed progress frame — the cancel tests use it to fire
// MSG_TASK_CANCEL mid-task. Returns like submit_and_await.
auto drain_until_response(
    TCPSocket& sock, EncryptedSession& session,
    const std::function<void(const TaskProgress&)>& on_progress)
    -> std::optional<std::pair<ClientTaskResponse, std::vector<uint8_t>>> {
    std::vector<uint8_t> result;
    bool have_response = false;
    size_t expected_total = 0;
    while (true) {
        auto frame = recv_sealed(sock, session);
        if (!frame) return std::nullopt;
        if (frame->first.type == MessageType::MSG_TASK_PROGRESS) {
            if (frame->second.size() >= sizeof(TaskProgress) && on_progress) {
                TaskProgress prog{};
                std::memcpy(&prog, frame->second.data(), sizeof(prog));
                on_progress(prog);
            }
            continue;
        }
        if (frame->first.type == MessageType::MSG_CLIENT_DATA) {
            if (!have_response) return std::nullopt;
            result.insert(result.end(), frame->second.begin(), frame->second.end());
            if (result.size() >= expected_total) break;
            continue;
        }
        if (frame->first.type != MessageType::MSG_CLIENT_RESPONSE) return std::nullopt;
        have_response = true;
        result = std::move(frame->second);
        if (result.size() < sizeof(ClientTaskResponse)) return std::nullopt;
        const auto* hdr = reinterpret_cast<const ClientTaskResponse*>(result.data());
        expected_total = sizeof(ClientTaskResponse) + hdr->result_data_length;
        if (result.size() >= expected_total) break;
    }
    ClientTaskResponse resp{};
    std::memcpy(&resp, result.data(), sizeof(resp));
    result.erase(result.begin(), result.begin() + sizeof(resp));
    return std::make_pair(resp, std::move(result));
}

// Deterministic noise image (shared by the big-input tests). Seeded, so the
// JPEG bytes — and therefore the inference inputs — are identical on every
// run and across machines.
auto make_noise_jpeg(int width, int height, int jpeg_quality)
    -> std::vector<uint8_t> {
    std::mt19937 rng(0x53534358U);
    Image img(width, height, 3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(width) +
                           static_cast<size_t>(x)) * 3;
            px[0] = static_cast<uint8_t>(rng());
            px[1] = static_cast<uint8_t>(rng());
            px[2] = static_cast<uint8_t>(rng());
        }
    }
    auto saved = img.save_to_memory("jpg", jpeg_quality, "", {});
    CHECK(saved.has_value());
    return std::move(*saved);
}

// Equivalence of two encoded outputs: identical pixels (via full decode) and
// identical encoded size. Raw byte-equality is not usable across submits —
// each output embeds the SR-marker XMP cs:ts wall-clock timestamp, so two
// submits a second apart differ in those bytes alone.
auto outputs_equivalent(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
    -> bool {
    if (a.size() != b.size()) {
        return false;
    }
    if (a == b) {
        return true;  // fast path (same second or non-image formats)
    }
    auto da = Image::load_from_memory("jpg", a);
    if (!da.has_value()) {
        da = Image::load_from_memory("png", a);
    }
    auto db = Image::load_from_memory("jpg", b);
    if (!db.has_value()) {
        db = Image::load_from_memory("png", b);
    }
    if (!da.has_value() || !db.has_value()) {
        return false;
    }
    if (da->width() != db->width() || da->height() != db->height() ||
        da->channels() != db->channels() || da->size() != db->size()) {
        return false;
    }
    return std::memcmp(da->data(), db->data(), da->size()) == 0;
}

// New-format chunked submit: struct-only CLIENT_SUBMIT frame followed by the
// input bytes as MSG_CLIENT_DATA continuation frames (mirrors the phone's
// send_distributed_submit for >4MB inputs). `chunk_bytes` is adjustable so
// the test can force multi-chunk reassembly on small inputs.
auto submit_chunked_and_await(
    TCPSocket& sock, EncryptedSession& session,
    const std::vector<uint8_t>& image_bytes, const char* model_name,
    const char* input_format, uint32_t tile_size,
    size_t chunk_bytes = CLIENT_DATA_CHUNK_BYTES)
    -> std::optional<std::pair<ClientTaskResponse, std::vector<uint8_t>>> {
    ClientTaskSubmit task = make_task(image_bytes, model_name, input_format, tile_size);
    if (!send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                     &task, sizeof(task))) {
        return std::nullopt;
    }
    for (size_t off = 0; off < image_bytes.size(); off += chunk_bytes) {
        const size_t n = std::min(chunk_bytes, image_bytes.size() - off);
        if (!send_sealed(sock, session, MessageType::MSG_CLIENT_DATA,
                         image_bytes.data() + off, n)) {
            return std::nullopt;
        }
    }
    return drain_until_response(sock, session, nullptr);
}

// ── Peak-RSS probes (/proc/self/status VmHWM) for the memory regression
//    check of chunked vs single-frame submits. clear_refs(5) resets the
//    high-water mark to the current RSS so each path gets an independent
//    measurement within one process.
auto peak_rss_kb() -> long {
    std::ifstream status("/proc/self/status");
    std::string key;
    long value = 0;
    std::string unit;
    while (status >> key) {
        if (key == "VmHWM:") {
            status >> value >> unit;
            return value;
        }
        status.ignore(4096, '\n');
    }
    return -1;
}

auto reset_peak_rss() -> bool {
    std::ofstream clear_refs("/proc/self/clear_refs", std::ios::trunc);
    clear_refs << "5\n";
    return clear_refs.good();
}

// Connect + handshake + pairing gate on a fresh socket (several tests open a
// second connection to the same coordinator).
auto connect_and_pair(TCPSocket& sock, uint16_t port,
                      const IdentityKey& server_identity,
                      const IdentityKey& client_identity)
    -> std::optional<EncryptedSession> {
    if (!sock.connect_with_timeout("127.0.0.1", port, 5000)) {
        return std::nullopt;
    }
    sock.set_timeout(120000);
    auto session = client_handshake(sock, server_identity, client_identity);
    if (!session.has_value()) {
        return std::nullopt;
    }
    ClientConnectRequest creq{};
    std::strncpy(creq.device_name, "loopback-test", sizeof(creq.device_name) - 1);
    const auto fp = fingerprint(client_identity.public_key());
    std::strncpy(creq.fingerprint, fp.c_str(), sizeof(creq.fingerprint) - 1);
    creq.fingerprint[sizeof(creq.fingerprint) - 1] = '\0';
    if (!send_sealed(sock, *session, MessageType::MSG_CLIENT_CONNECT_REQUEST,
                     &creq, sizeof(creq))) {
        return std::nullopt;
    }
    auto frame = recv_sealed(sock, *session);
    if (!frame || frame->first.type != MessageType::MSG_CLIENT_CONNECT_RESPONSE ||
        frame->second.size() < sizeof(ClientConnectResponse)) {
        return std::nullopt;
    }
    const auto* cresp = reinterpret_cast<const ClientConnectResponse*>(
        frame->second.data());
    if (cresp->approved != 1) {
        return std::nullopt;
    }
    if (cresp->pipeline_depth != 2) {
        return std::nullopt;
    }
    return session;
}
// Authenticate and send the required gate request without waiting for its
// response. Pairing tests use this to observe the server's pending approval.
auto request_pairing(TCPSocket& sock, uint16_t port,
                     const IdentityKey& server_identity,
                     const IdentityKey& client_identity)
    -> std::optional<EncryptedSession> {
    if (!sock.connect_with_timeout("127.0.0.1", port, 5000)) {
        return std::nullopt;
    }
    sock.set_timeout(5000);
    auto session = client_handshake(sock, server_identity, client_identity);
    if (!session) {
        return std::nullopt;
    }
    ClientConnectRequest creq{};
    std::strncpy(creq.device_name, "pairing-test", sizeof(creq.device_name) - 1);
    const auto fp = fingerprint(client_identity.public_key());
    std::strncpy(creq.fingerprint, fp.c_str(), sizeof(creq.fingerprint) - 1);
    if (!send_sealed(sock, *session, MessageType::MSG_CLIENT_CONNECT_REQUEST,
                     &creq, sizeof(creq))) {
        return std::nullopt;
    }
    return session;
}

auto await_approval(Coordinator& coordinator) -> std::optional<PendingApproval> {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto request = coordinator.pop_pending_approval()) {
            return request;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::nullopt;
}

auto recv_connect_response(TCPSocket& sock, EncryptedSession& session)
    -> std::optional<ClientConnectResponse> {
    auto frame = recv_sealed(sock, session);
    if (!frame || frame->first.type != MessageType::MSG_CLIENT_CONNECT_RESPONSE ||
        frame->second.size() < sizeof(ClientConnectResponse)) {
        return std::nullopt;
    }
    ClientConnectResponse response{};
    std::memcpy(&response, frame->second.data(), sizeof(response));
    return response;
}

auto reserve_test_port(Coordinator& coordinator, IdentityKey& identity,
                       const std::filesystem::path& trust_path) -> uint16_t {
    coordinator.set_trust_store_path(trust_path);
    for (uint32_t candidate = 39600; candidate <= 39629; ++candidate) {
        if (coordinator.start(static_cast<uint16_t>(candidate), identity).has_value()) {
            return static_cast<uint16_t>(candidate);
        }
    }
    CHECK(false && "could not bind pairing test coordinator");
    return 0;
}

}  // namespace

int main() {
    sodium::init();

    // ── Temp workspace: identities + pre-seeded TrustStore (auto-approve). ──
    const auto dir = std::filesystem::temp_directory_path() /
        ("upix-test-session-" + std::to_string(current_pid()));
    std::filesystem::create_directories(dir);
    const auto server_id_path = dir / "server_identity";
    const auto client_id_path = dir / "client_identity";
    const auto trust_path = dir / "trusted_clients";
    const auto models_dir = dir / "models";
    std::filesystem::create_directories(models_dir);

    auto server_identity = IdentityKey::load_or_create(server_id_path);
    auto client_identity = IdentityKey::load_or_create(client_id_path);
    {
        auto store = TrustStore::load(trust_path);
        store.add(client_identity.public_key());
        store.save();
    }

    // ── Coordinator on a free port (empty models dir → per-task failures,
    //    which is exactly the path that must keep the session alive). ────────
    Coordinator coordinator;
    coordinator.set_trust_store_path(trust_path);
    coordinator.set_models_directory(models_dir);
    uint16_t port = 0;
    for (uint32_t candidate = 39527; candidate <= 39546; ++candidate) {
        if (coordinator.start(static_cast<uint16_t>(candidate), server_identity).has_value()) {
            port = static_cast<uint16_t>(candidate);
            break;
        }
    }
    CHECK(port != 0);

    // ── Connect, handshake, pairing gate. ───────────────────────────────────
    TCPSocket sock;
    CHECK(sock.connect_with_timeout("127.0.0.1", port, 5000));
    sock.set_timeout(30000);
    auto session_opt = client_handshake(sock, server_identity, client_identity);
    CHECK(session_opt.has_value());
    auto& session = *session_opt;

    {
        ClientConnectRequest creq{};
        std::strncpy(creq.device_name, "loopback-test", sizeof(creq.device_name) - 1);
        const auto fp = fingerprint(client_identity.public_key());
        std::strncpy(creq.fingerprint, fp.c_str(), sizeof(creq.fingerprint));
        creq.fingerprint[sizeof(creq.fingerprint) - 1] = '\0';
        CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_CONNECT_REQUEST,
                          &creq, sizeof(creq)));
        auto frame = recv_sealed(sock, session);
        CHECK(frame.has_value());
        CHECK(frame->first.type == MessageType::MSG_CLIENT_CONNECT_RESPONSE);
        CHECK(frame->second.size() >= sizeof(ClientConnectResponse));
        const auto* cresp = reinterpret_cast<const ClientConnectResponse*>(
            frame->second.data());
        CHECK(cresp->approved == 1);
        CHECK(cresp->trusted == 1);
        // This PC advertises submit-ahead: the phone may stage task N+1
        // (struct + DATA chunks) while task N still computes.
        CHECK(cresp->pipeline_depth == 2);
    }

    // ── A tiny valid PNG as input. ──────────────────────────────────────────
    std::vector<uint8_t> png_bytes;
    {
        Image img(64, 48, 3);
        for (int y = 0; y < 48; ++y) {
            for (int x = 0; x < 64; ++x) {
                uint8_t* px = img.data() + (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 3;
                px[0] = static_cast<uint8_t>(x * 4);
                px[1] = static_cast<uint8_t>(y * 5);
                px[2] = 0x80;
            }
        }
        auto saved = img.save_to_memory("png", 90, "", {});
        CHECK(saved.has_value());
        png_bytes = std::move(*saved);
        CHECK(png_bytes.size() > 100);
    }

    // ── Task #1 on this connection. ─────────────────────────────────────────
    auto first = submit_and_await(sock, session, png_bytes, "no-such-model");
    CHECK(first.has_value());
    CHECK(first->first.success == 0);  // engine/model not ready (empty models dir)
    CHECK(first->first.result_data_length == 0);
    CHECK(first->second.empty());
    std::println("OK submit #1 answered on-session (failure: {})",
                 first->first.error_message);

    // Idle gap between submits (the phone writes output N + checkpoints here).
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // ── Task #2 on the SAME connection — the actual regression guard. ───────
    auto second = submit_and_await(sock, session, png_bytes, "no-such-model");
    CHECK(second.has_value());
    CHECK(second->first.success == 0);
    CHECK(second->first.result_data_length == 0);
    std::println("OK submit #2 answered on the same connection");

    // Identical failure text for identical requests.
    CHECK(std::strcmp(first->first.error_message, second->first.error_message) == 0);

    // ── Task #3 with a broken (undecodable) input: per-task error must also
    //    keep the session alive (decode failure path). ────────────────────────
    std::vector<uint8_t> garbage(1024, 0x5A);
    auto third = submit_and_await(sock, session, garbage, "no-such-model");
    CHECK(third.has_value());
    CHECK(third->first.success == 0);
    std::println("OK undecodable input answered without killing the session");

    // ── Task #4 after the decode failure: session still usable. ─────────────
    auto fourth = submit_and_await(sock, session, png_bytes, "no-such-model");
    CHECK(fourth.has_value());
    CHECK(fourth->first.success == 0);
    std::println("OK submit #4 after decode failure still answered");

    // ── Stray MSG_TASK_CANCEL with no task in flight: must be ignored, the
    //    session stays usable (a cancel can race the response on the wire —
    //    the PC already answered, the phone already moved on). ─────────────
    {
        const uint8_t empty = 0;
        CHECK(send_sealed(sock, session, MessageType::MSG_TASK_CANCEL,
                          &empty, 0));
        auto fifth = submit_and_await(sock, session, png_bytes, "no-such-model");
        CHECK(fifth.has_value());
        CHECK(fifth->first.success == 0);
        std::println("OK stray CANCEL (no task running) ignored; session usable");
    }

    // ── Chunked submit (new format): struct-only frame + MSG_CLIENT_DATA
    //    continuations. Without a model the task fails per-task (engine not
    //    ready) — which is exactly the path that must keep the session alive. ──
    {
        ClientTaskSubmit task = make_task(png_bytes, "no-such-model", "png", 64);
        CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                          &task, sizeof(task)));
        const size_t chunk = png_bytes.size() / 3 + 1;
        for (size_t off = 0; off < png_bytes.size(); off += chunk) {
            const size_t n = std::min(chunk, png_bytes.size() - off);
            CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_DATA,
                              png_bytes.data() + off, n));
        }
        auto chunked = drain_until_response(sock, session, nullptr);
        CHECK(chunked.has_value());
        CHECK(chunked->first.success == 0);
        CHECK(chunked->first.result_data_length == 0);
        std::println("OK chunked submit answered on-session (failure: {})",
                     chunked->first.error_message);

        // Mixed formats on one session: legacy single frame still works after
        // a chunked one.
        auto legacy_after = submit_and_await(sock, session, png_bytes, "no-such-model");
        CHECK(legacy_after.has_value());
        CHECK(legacy_after->first.success == 0);
        std::println("OK legacy single-frame submit after a chunked one");
    }

    // ── Chunked >4 MB prefetch regression: maybe_launch_head_prefetch must
    //    launch start_ahead_decode on complete chunked uploads (payload ==
    //    sizeof(ClientTaskSubmit), staged_data.size() >= want) rather than
    //    bailing on payload.size() <= sizeof(ClientTaskSubmit). ──────────────
    {
        const auto over_4mb = make_noise_jpeg(2100, 1700, 98);
        constexpr size_t kFourMB = 4ull * 1024ull * 1024ull;
        CHECK(over_4mb.size() > kFourMB);

        const auto prefetch_log = dir / "chunked_prefetch_capture.log";
        std::fflush(stdout);
        const int saved_stdout = dup_stdout_fd();
        CHECK(saved_stdout >= 0);
        const std::string prefetch_log_str = prefetch_log.string();
        CHECK(std::freopen(prefetch_log_str.c_str(), "w", stdout) != nullptr);

        auto resp = submit_chunked_and_await(
            sock, session, over_4mb, "no-such-model", "jpg", 64);

        std::fflush(stdout);
        restore_stdout_fd(saved_stdout);
        CHECK(resp.has_value());
        CHECK(resp->first.success == 0);

        std::string captured;
        {
            std::ifstream in(prefetch_log);
            std::string line;
            while (std::getline(in, line)) {
                captured += line + '\n';
            }
        }
        CHECK(captured.find("Submit-ahead prefetch decode started for") !=
              std::string::npos);
        CHECK(captured.find("(chunked)") != std::string::npos);
        std::println("OK chunked >4 MB prefetch started ({:.2f} MB)",
                     static_cast<double>(over_4mb.size()) / (1024.0 * 1024.0));

        // Corrupted >4 MB chunked upload must surface the same per-task decode
        // error via the background prefetch path and keep the session usable.
        auto broken_over_4mb = over_4mb;
        broken_over_4mb[0] = 0xDE;
        broken_over_4mb[1] = 0xAD;
        auto broken_resp = submit_chunked_and_await(
            sock, session, broken_over_4mb, "no-such-model", "jpg", 64);
        CHECK(broken_resp.has_value());
        CHECK(broken_resp->first.success == 0);
        const std::string broken_err(broken_resp->first.error_message);
        CHECK(broken_err.find("input decode failed") != std::string::npos);
        auto after_broken = submit_chunked_and_await(
            sock, session, over_4mb, "no-such-model", "jpg", 64);
        CHECK(after_broken.has_value());
        CHECK(after_broken->first.success == 0);
        std::println("OK chunked >4 MB prefetch decode failure propagated per-task");
    }

    // ── Malformed chunked submit: struct promises N bytes but a non-DATA
    //    frame arrives instead. Must be a per-task error (session alive), so
    //    a version-mismatched phone can fall back to the legacy format. ────
    {
        ClientTaskSubmit task{};
        std::strncpy(task.model_name, "no-such-model", sizeof(task.model_name) - 1);
        std::strncpy(task.input_format, "png", sizeof(task.input_format) - 1);
        task.tile_size = 64;
        task.tile_overlap = 8;
        task.output_quality = 90;
        task.input_data_length = 4096;  // promise bytes we never send
        CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                          &task, sizeof(task)));
        // A submit frame where the PC expects a DATA chunk.
        CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                          &task, sizeof(task)));
        auto broken = drain_until_response(sock, session, nullptr);
        CHECK(broken.has_value());
        CHECK(broken->first.success == 0);
        const std::string err = broken->first.error_message;
        CHECK(err.find("interrupted") != std::string::npos ||
              err.find("CLIENT_DATA") != std::string::npos);
        std::println("OK malformed chunked submit rejected per-task: {}", err);

        auto recovered = submit_and_await(sock, session, png_bytes, "no-such-model");
        CHECK(recovered.has_value());
        CHECK(recovered->first.success == 0);
        std::println("OK session usable after a malformed chunked submit");
    }

    // ── Truncated CLIENT_SUBMIT: a payload shorter than ClientTaskSubmit is
    //    neither a chunked declaration (payload == struct) nor a legacy inline
    //    frame (payload > struct). The PC must not read the struct out of it
    //    (the submit-ahead prefetch used to memcpy sizeof(ClientTaskSubmit)
    //    bytes from it) and must not keep polling for DATA chunks that can
    //    never complete it — the session is dropped instead. ────────────────
    {
        const std::vector<uint8_t> truncated(sizeof(ClientTaskSubmit) - 80, 0xAB);
        CHECK(send_sealed(sock, session, MessageType::MSG_CLIENT_SUBMIT,
                          truncated.data(), truncated.size()));
        // Dropped, not answered: the next read sees EOF/error, not a frame.
        auto after = drain_until_response(sock, session, nullptr);
        CHECK(!after.has_value());
        std::println("OK truncated CLIENT_SUBMIT dropped without an OOB read");
    }

    sock.close();
    coordinator.stop();

    // ── First-time identities remain untrusted after denial, and an
    //    affirmative approval is persisted for a later reconnect. ───────────
    {
        const auto pairing_trust_path = dir / "pairing_trust";
        Coordinator pairing;
        const uint16_t pairing_port = reserve_test_port(
            pairing, server_identity, pairing_trust_path);

        TCPSocket denied_sock;
        auto denied_session = request_pairing(denied_sock, pairing_port,
                                               server_identity, client_identity);
        CHECK(denied_session.has_value());
        auto denied_request = await_approval(pairing);
        CHECK(denied_request.has_value());
        CHECK(denied_request->fingerprint == fingerprint(client_identity.public_key()));
        pairing.resolve_approval(denied_request->id, false);
        auto denied_response = recv_connect_response(denied_sock, *denied_session);
        CHECK(denied_response.has_value());
        CHECK(denied_response->approved == 0);
        CHECK(!TrustStore::load(pairing_trust_path).contains(
            client_identity.public_key()));
        denied_sock.close();

        TCPSocket approved_sock;
        auto approved_session = request_pairing(approved_sock, pairing_port,
                                                 server_identity, client_identity);
        CHECK(approved_session.has_value());
        auto approved_request = await_approval(pairing);
        CHECK(approved_request.has_value());
        CHECK(approved_request->id != denied_request->id);
        pairing.resolve_approval(approved_request->id, true);
        auto approved_response = recv_connect_response(approved_sock, *approved_session);
        CHECK(approved_response.has_value());
        CHECK(approved_response->approved == 1);
        // Trust store must be durably persisted on disk BEFORE CONNECT_RESPONSE
        // reaches the client, with strict owner-only permissions.
        CHECK(TrustStore::load(pairing_trust_path).contains(
            client_identity.public_key()));
        {
            struct stat st{};
            const std::string p = pairing_trust_path.string();
            CHECK(::stat(p.c_str(), &st) == 0);
#ifndef _WIN32
            CHECK((st.st_mode & 0777) == 0600);
#endif
        }
        auto devs = pairing.trusted_devices();
        CHECK(devs.size() == 1);
        CHECK(!devs[0].fingerprint.empty());
        CHECK(!devs[0].label.empty());
        CHECK(!devs[0].added_at.empty());
        auto approved_task = submit_and_await(approved_sock, *approved_session,
                                               png_bytes, "no-such-model");
        CHECK(approved_task.has_value());
        approved_sock.close();

        TCPSocket reconnect_sock;
        auto reconnect_session = request_pairing(reconnect_sock, pairing_port,
                                                  server_identity, client_identity);
        CHECK(reconnect_session.has_value());
        auto reconnect_response = recv_connect_response(reconnect_sock, *reconnect_session);
        CHECK(reconnect_response.has_value());
        CHECK(reconnect_response->approved == 1);
        CHECK(reconnect_response->trusted == 1);
        CHECK(!pairing.pop_pending_approval().has_value());
        reconnect_sock.close();

        // Revoke via remove_trusted_device -> persisted and forces re-pairing.
        const std::string saved_fp = devs[0].fingerprint;
        CHECK(pairing.remove_trusted_device(saved_fp));
        CHECK(!pairing.remove_trusted_device(saved_fp));
        CHECK(pairing.trusted_devices().empty());
        CHECK(!TrustStore::load(pairing_trust_path).contains(
            client_identity.public_key()));

        TCPSocket revoked_sock;
        auto revoked_session = request_pairing(revoked_sock, pairing_port,
                                               server_identity, client_identity);
        CHECK(revoked_session.has_value());
        auto revoked_req = await_approval(pairing);
        CHECK(revoked_req.has_value());
        pairing.resolve_approval(revoked_req->id, false);
        auto revoked_resp = recv_connect_response(revoked_sock, *revoked_session);
        CHECK(revoked_resp.has_value());
        CHECK(revoked_resp->approved == 0);
        revoked_sock.close();

        // Re-trust and verify clear_trusted_devices().
        {
            TCPSocket re_sock;
            auto re_sess = request_pairing(re_sock, pairing_port,
                                           server_identity, client_identity);
            CHECK(re_sess.has_value());
            auto re_req = await_approval(pairing);
            CHECK(re_req.has_value());
            pairing.resolve_approval(re_req->id, true);
            auto re_resp = recv_connect_response(re_sock, *re_sess);
            CHECK(re_resp.has_value());
            CHECK(re_resp->approved == 1);
            re_sock.close();
            CHECK(pairing.trusted_devices().size() == 1);
            pairing.clear_trusted_devices();
            CHECK(pairing.trusted_devices().empty());
            CHECK(!TrustStore::load(pairing_trust_path).contains(
                client_identity.public_key()));
        }

        // Atomic save preserves existing file / refuses colliding dir without leaks.
        {
            const auto atomic_target = dir / "atomic_test_file";
            std::error_code ec;
            CHECK(write_private_file_atomic(atomic_target, "first", 5, ec));
            CHECK(!ec);
            struct stat st{};
            const std::string p = atomic_target.string();
            CHECK(::stat(p.c_str(), &st) == 0);
#ifndef _WIN32
            CHECK((st.st_mode & 0777) == 0600);
#endif

            const auto collision_dir = dir / "atomic_dir_collision";
            std::filesystem::create_directories(collision_dir / "nested");
            CHECK(!write_private_file_atomic(collision_dir, "bad", 3, ec));
            CHECK(ec);
            // Verify no leftover .tmp files in dir.
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                CHECK(entry.path().extension() != ".tmp");
            }
        }

        // Event-driven pairing wakeups: immediate wakeup on resolve_approval(),
        // immediate abort on peer disconnect or premature data, and immediate
        // wakeup on Coordinator::stop().
        {
            // (a) Immediate wakeup after sleeping past the old 100 ms poll window.
            TCPSocket wake_sock;
            auto wake_sess = request_pairing(wake_sock, pairing_port, server_identity, client_identity);
            CHECK(wake_sess.has_value());
            auto wake_req = await_approval(pairing);
            CHECK(wake_req.has_value());
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            const auto resolve_t0 = std::chrono::steady_clock::now();
            pairing.resolve_approval(wake_req->id, false);
            auto wake_resp = recv_connect_response(wake_sock, *wake_sess);
            const double wake_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - resolve_t0).count();
            CHECK(wake_resp.has_value());
            CHECK(wake_resp->approved == 0);
            CHECK(wake_ms < 50.0);
            wake_sock.close();

            // (b) Peer disconnect while waiting for approval aborts immediately.
            {
                TCPSocket drop_sock;
                auto drop_sess = request_pairing(drop_sock, pairing_port, server_identity, client_identity);
                CHECK(drop_sess.has_value());
                // Do not pop the request yet; closing the peer must cancel it
                // so pop_pending_approval() skips the stale entry.
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                drop_sock.close();
                const auto drop_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                // Wait briefly for the handler to wake on EOF and erase the entry.
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                auto popped = pairing.pop_pending_approval();
                if (popped.has_value()) {
                    // Retry once if the scheduler delayed the EOF wakeup slightly.
                    while (std::chrono::steady_clock::now() < drop_deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    pairing.resolve_approval(popped->id, false);
                }
                CHECK(!pairing.pop_pending_approval().has_value());
            }

            // (c) Premature data while waiting for approval aborts immediately.
            {
                TCPSocket early_sock;
                auto early_sess = request_pairing(early_sock, pairing_port, server_identity, client_identity);
                CHECK(early_sess.has_value());
                auto early_req = await_approval(pairing);
                CHECK(early_req.has_value());
                CHECK(send_sealed(early_sock, *early_sess, MessageType::MSG_TASK_CANCEL, nullptr, 0));
                // Server must abort and close instead of replying CONNECT_RESPONSE.
                auto early_resp = recv_connect_response(early_sock, *early_sess);
                CHECK(!early_resp.has_value());
                pairing.resolve_approval(early_req->id, false);
                early_sock.close();
            }
        }

        // (d) Coordinator::stop() wakes a pending pairing prompt immediately.
        {
            TCPSocket stop_sock;
            auto stop_sess = request_pairing(stop_sock, pairing_port, server_identity, client_identity);
            CHECK(stop_sess.has_value());
            auto stop_req = await_approval(pairing);
            CHECK(stop_req.has_value());
            const auto stop_t0 = std::chrono::steady_clock::now();
            pairing.stop();
            const double stop_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - stop_t0).count();
            CHECK(stop_ms < 500.0);
            stop_sock.close();
        }
        std::println("OK denied/revoked reconnect prompts again; approved identity persisted before response & 0600");
    }

    // ── Model upload installs a PAIR and must never damage the installed one.
    //    Three cases, each on its own (one-shot) session: a clean install, a
    //    destination that is not a regular file, and a failure AFTER the .param
    //    rename (parked non-empty directory on the .bin backup name) — in all
    //    three the previous .param/.bin must be byte-identical afterwards. ───
    {
        const auto upload_models = dir / "upload_models";
        std::filesystem::create_directories(upload_models);
        const auto upload_trust_path = dir / "upload_trust";

        Coordinator uploads;
        uploads.set_models_directory(upload_models);
        const uint16_t upload_port =
            reserve_test_port(uploads, server_identity, upload_trust_path);

        auto read_file = [](const std::filesystem::path& p) {
            std::ifstream in(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        auto write_file = [](const std::filesystem::path& p, const std::string& data) {
            std::filesystem::create_directories(p.parent_path());
            std::ofstream(p, std::ios::binary | std::ios::trunc) << data;
        };
        // One MSG_MODEL_UPLOAD per session: the PC answers, then closes the
        // connection (one-shot op), so every attempt opens its own.
        auto upload_model = [&](TCPSocket& s, EncryptedSession& sess, const char* name,
                                const std::string& param, const std::string& bin)
            -> std::optional<ModelOpResponse> {
            ModelUploadRequest req{};
            std::strncpy(req.name, name, sizeof(req.name) - 1);
            req.scale_factor = 2;
            req.param_size = static_cast<uint32_t>(param.size());
            req.bin_size = static_cast<uint32_t>(bin.size());
            std::vector<uint8_t> payload(sizeof(req) + param.size() + bin.size());
            std::memcpy(payload.data(), &req, sizeof(req));
            std::memcpy(payload.data() + sizeof(req), param.data(), param.size());
            std::memcpy(payload.data() + sizeof(req) + param.size(), bin.data(),
                        bin.size());
            if (!send_sealed(s, sess, MessageType::MSG_MODEL_UPLOAD, payload.data(),
                             payload.size())) {
                return std::nullopt;
            }
            auto frame = recv_sealed(s, sess);
            if (!frame || frame->first.type != MessageType::MSG_MODEL_UPLOAD_RESPONSE ||
                frame->second.size() < sizeof(ModelOpResponse)) {
                return std::nullopt;
            }
            ModelOpResponse resp{};
            std::memcpy(&resp, frame->second.data(), sizeof(resp));
            return resp;
        };
        // First time this identity is seen by `uploads`: approve once; later
        // connections are trusted and auto-approved.
        bool approved_once = false;
        auto attempt = [&](const char* name, const std::string& param,
                           const std::string& bin) -> std::optional<ModelOpResponse> {
            TCPSocket s;
            auto sess = request_pairing(s, upload_port, server_identity, client_identity);
            if (!sess.has_value()) {
                return std::nullopt;
            }
            if (!approved_once) {
                auto req = await_approval(uploads);
                if (!req.has_value()) {
                    return std::nullopt;
                }
                uploads.resolve_approval(req->id, true);
                approved_once = true;
            }
            auto cresp = recv_connect_response(s, *sess);
            if (!cresp.has_value() || cresp->approved != 1) {
                return std::nullopt;
            }
            auto resp = upload_model(s, *sess, name, param, bin);
            s.close();
            return resp;
        };

        // 1) Clean install.
        auto clean_upload = attempt("pairtest", "param-v1", "bin-v1");
        CHECK(clean_upload.has_value());
        CHECK(clean_upload->success == 1);
        CHECK(read_file(upload_models / "pairtest.param") == "param-v1");
        CHECK(read_file(upload_models / "pairtest.bin") == "bin-v1");

        // 2) A directory parked on the .bin destination: refused, and the
        //    installed .param stays intact (nothing of the user's is renamed
        //    away either).
        std::filesystem::remove(upload_models / "pairtest.bin");
        std::filesystem::create_directories(upload_models / "pairtest.bin");
        write_file(upload_models / "pairtest.bin" / "keep.txt", "keep");
        auto rejected = attempt("pairtest", "param-v2", "bin-v2");
        CHECK(rejected.has_value());
        CHECK(rejected->success == 0);
        CHECK(std::string(rejected->error).find("regular") != std::string::npos);
        CHECK(read_file(upload_models / "pairtest.param") == "param-v1");
        CHECK(std::filesystem::is_directory(upload_models / "pairtest.bin"));
        CHECK(read_file(upload_models / "pairtest.bin" / "keep.txt") == "keep");
        std::filesystem::remove_all(upload_models / "pairtest.bin");

        // 3) Force the failure AFTER the .param rename: a non-empty directory on
        //    the .bin backup name makes that rename fail, so the rollback has to
        //    put the previous .param back instead of leaving param-v3 beside the
        //    old .bin (which would be a model that no longer loads).
        write_file(upload_models / "pairtest.param", "param-v1");
        write_file(upload_models / "pairtest.bin", "bin-v1");
        std::filesystem::create_directories(upload_models / "pairtest.bin.upix-backup");
        write_file(upload_models / "pairtest.bin.upix-backup" / "occupied.txt", "x");

        auto failed = attempt("pairtest", "param-v3", "bin-v3");
        CHECK(failed.has_value());
        CHECK(failed->success == 0);
        CHECK(read_file(upload_models / "pairtest.param") == "param-v1");
        CHECK(read_file(upload_models / "pairtest.bin") == "bin-v1");
        CHECK(read_file(upload_models / "pairtest.bin.upix-backup" / "occupied.txt") == "x");

        uploads.stop();
        std::println("OK model upload keeps the installed pair on every failure path");
    }

    // ── An authenticated peer cannot skip CONNECT_REQUEST and reach a
    //    submit or model operation. ──────────────────────────────────────────
    {
        Coordinator gated;
        const uint16_t gated_port = reserve_test_port(
            gated, server_identity, dir / "gated_trust");
        TCPSocket skipped_sock;
        CHECK(skipped_sock.connect_with_timeout("127.0.0.1", gated_port, 5000));
        skipped_sock.set_timeout(5000);
        auto skipped_session = client_handshake(skipped_sock, server_identity,
                                                client_identity);
        CHECK(skipped_session.has_value());
        ClientTaskSubmit skipped_submit{};
        CHECK(send_sealed(skipped_sock, *skipped_session,
                          MessageType::MSG_CLIENT_SUBMIT,
                          &skipped_submit, sizeof(skipped_submit)));
        CHECK(!recv_sealed(skipped_sock, *skipped_session).has_value());
        CHECK(!gated.pop_pending_approval().has_value());
        skipped_sock.close();

        // Model-library frames are gated by the same required request.
        TCPSocket skipped_model_sock;
        CHECK(skipped_model_sock.connect_with_timeout("127.0.0.1", gated_port, 5000));
        skipped_model_sock.set_timeout(5000);
        auto skipped_model_session = client_handshake(
            skipped_model_sock, server_identity, client_identity);
        CHECK(skipped_model_session.has_value());
        CHECK(send_sealed(skipped_model_sock, *skipped_model_session,
                          MessageType::MSG_MODEL_LIST_REQUEST, nullptr, 0));
        CHECK(!recv_sealed(skipped_model_sock, *skipped_model_session).has_value());
        CHECK(!gated.pop_pending_approval().has_value());
        skipped_model_sock.close();

        // Even after CONNECT_REQUEST is queued, no business frame is served
        // while the UI decision is outstanding.
        TCPSocket pending_sock;
        auto pending_session = request_pairing(pending_sock, gated_port,
                                               server_identity, client_identity);
        CHECK(pending_session.has_value());
        auto pending_request = await_approval(gated);
        CHECK(pending_request.has_value());
        CHECK(send_sealed(pending_sock, *pending_session,
                          MessageType::MSG_MODEL_LIST_REQUEST, nullptr, 0));
        CHECK(!recv_sealed(pending_sock, *pending_session).has_value());
        gated.resolve_approval(pending_request->id, true);
        pending_sock.close();
        gated.stop();
        std::println("OK task and model frames are gated by CONNECT_REQUEST approval");
    }

    // ── stop rejects both a queued request and one already popped by the UI;
    //    resolving either stale id after shutdown is harmless. ───────────────
    {
        Coordinator queued;
        const uint16_t queued_port = reserve_test_port(
            queued, server_identity, dir / "queued_trust");
        TCPSocket queued_sock;
        auto queued_session = request_pairing(queued_sock, queued_port,
                                               server_identity, client_identity);
        CHECK(queued_session.has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        queued.stop();
        queued.resolve_approval(1, true);
        CHECK(!recv_connect_response(queued_sock, *queued_session).has_value());
        queued_sock.close();

        Coordinator popped;
        const uint16_t popped_port = reserve_test_port(
            popped, server_identity, dir / "popped_trust");
        TCPSocket popped_sock;
        auto popped_session = request_pairing(popped_sock, popped_port,
                                               server_identity, client_identity);
        CHECK(popped_session.has_value());
        auto popped_request = await_approval(popped);
        CHECK(popped_request.has_value());
        popped.stop();
        popped.resolve_approval(popped_request->id, true);
        CHECK(!recv_connect_response(popped_sock, *popped_session).has_value());
        popped_sock.close();
        std::println("OK stop rejects queued and popped approvals; late resolution is safe");
    }

    // ── Event-driven wakeups: wait_pending_approval(), immediate stop(),
    //    and parked engine_reaper_loop() wakeup. ─────────────────────────────
    {
        Coordinator ev_coord;
        ev_coord.set_models_directory(models_dir);
        ev_coord.set_engine_idle_timeout(std::chrono::seconds(1));
        const uint16_t ev_port = reserve_test_port(
            ev_coord, server_identity, dir / "event_wake_trust");

        // 1. wait_pending_approval(stop_token) wakes immediately on stop_token.
        {
            std::stop_source ss;
            std::atomic<int64_t> cancel_ms{-1};
            std::optional<PendingApproval> res;
            std::jthread waiter([&] {
                const auto t0 = std::chrono::steady_clock::now();
                res = ev_coord.wait_pending_approval(ss.get_token());
                cancel_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            ss.request_stop();
            waiter.join();
            CHECK(!res.has_value());
            CHECK(cancel_ms.load() < 300);
        }

        // 2. wait_pending_approval() wakes immediately when a pairing request arrives.
        {
            std::optional<PendingApproval> got;
            std::atomic<int64_t> wake_ms{-1};
            std::jthread waiter([&] {
                const auto t0 = std::chrono::steady_clock::now();
                got = ev_coord.wait_pending_approval();
                wake_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count());
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            TCPSocket pair_sock;
            auto pair_session = request_pairing(pair_sock, ev_port,
                                                server_identity, client_identity);
            CHECK(pair_session.has_value());
            waiter.join();
            CHECK(got.has_value());
            CHECK(wake_ms.load() < 1000);
            ev_coord.resolve_approval(got->id, true);
            auto cresp = recv_connect_response(pair_sock, *pair_session);
            CHECK(cresp.has_value() && cresp->approved == 1);

            // Trigger ensure_engine_ready_locked() with a missing model so the
            // engine slot acquires an engine and wakes the parked reaper thread.
            auto sresp = submit_and_await(pair_sock, *pair_session, png_bytes,
                                          "definitely-missing-model");
            CHECK(sresp.has_value());
            pair_sock.close();
        }

        // 3. Coordinator::stop() wakes TCPServer::accept(), approval_cv_, and
        //    engine_reaper_cv_ promptly (well below the old 500 ms poll tick).
        {
            std::optional<PendingApproval> stop_res;
            std::jthread stop_waiter([&] {
                stop_res = ev_coord.wait_pending_approval();
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            const auto t0 = std::chrono::steady_clock::now();
            ev_coord.stop();
            const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            stop_waiter.join();
            CHECK(!stop_res.has_value());
            CHECK(stop_ms < 400);
        }
        std::println("OK event-driven pairing wait, stop wake, and reaper wake");
    }

    // ── stop() with silent sessions. One peer connects and never sends its
    //    first frame (its handler is parked in the 10 s handshake window), the
    //    other completes the handshake + gate and then goes quiet (parked in
    //    the 30 s pre-session / 60 s session window). request_stop() alone
    //    cannot reach either — a handler only observes the token between
    //    frames — so stop() must wake them instead of waiting those windows
    //    out. Both peers must then see the session dropped. ────────────────
    {
        Coordinator silent;
        const uint16_t silent_port = reserve_test_port(
            silent, server_identity, trust_path);
        TCPSocket mute;  // connects, then never writes a byte
        CHECK(mute.connect_with_timeout("127.0.0.1", silent_port, 5000));
        mute.set_timeout(5000);

        TCPSocket idle;  // auto-approved pair (seeded TrustStore), then silence
        auto idle_session = connect_and_pair(idle, silent_port, server_identity,
                                             client_identity);
        CHECK(idle_session.has_value());
        idle.set_timeout(5000);

        // Give both handlers time to reach their blocking read.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        const auto stop_t0 = std::chrono::steady_clock::now();
        silent.stop();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - stop_t0).count();
        std::println("OK stop with two silent sessions returned in {} ms",
                     static_cast<long long>(stop_ms));
        // Poll granularity (500 ms accept tick) plus handler join, nowhere
        // near the 10 s/30 s windows the handlers are parked in.
        CHECK(stop_ms < 3000);

        uint8_t byte = 0;
        CHECK(!mute.receive(&byte, 1).has_value());
        CHECK(!idle.receive(&byte, 1).has_value());
        mute.close();
        idle.close();
        std::println("OK stop drops silent and idle sessions instead of waiting "
                     "out their receive timeouts");
    }

    // ── Optional real-model success path (needs UPIX_TEST_MODEL_DIR + _NAME):
    //    two identical submits on one session must both succeed and return
    //    byte-identical results (deterministic GPU pipeline regression guard).
    const char* model_dir_env = std::getenv("UPIX_TEST_MODEL_DIR");
    const char* model_name_env = std::getenv("UPIX_TEST_MODEL_NAME");
    if (model_dir_env != nullptr && model_name_env != nullptr &&
        *model_name_env != '\0' && std::filesystem::is_directory(model_dir_env)) {
        Coordinator real;
        real.set_trust_store_path(trust_path);
        real.set_models_directory(model_dir_env);
        uint16_t real_port = 0;
        for (uint32_t candidate = 39627; candidate <= 39646; ++candidate) {
            if (real.start(static_cast<uint16_t>(candidate), server_identity).has_value()) {
                real_port = static_cast<uint16_t>(candidate);
                break;
            }
        }
        CHECK(real_port != 0);

        TCPSocket rsock;
        CHECK(rsock.connect_with_timeout("127.0.0.1", real_port, 5000));
        // First submit pays engine init + model load; later iterations can be
        // long on big models — give the socket a generous budget.
        rsock.set_timeout(180000);
        auto rsession = client_handshake(rsock, server_identity, client_identity);
        CHECK(rsession.has_value());
        {
            ClientConnectRequest creq{};
            std::strncpy(creq.device_name, "loopback-test", sizeof(creq.device_name) - 1);
            const auto rfp = fingerprint(client_identity.public_key());
            std::strncpy(creq.fingerprint, rfp.c_str(), sizeof(creq.fingerprint));
            creq.fingerprint[sizeof(creq.fingerprint) - 1] = '\0';
            CHECK(send_sealed(rsock, *rsession, MessageType::MSG_CLIENT_CONNECT_REQUEST,
                              &creq, sizeof(creq)));
            auto frame = recv_sealed(rsock, *rsession);
            CHECK(frame.has_value());
            CHECK(frame->first.type == MessageType::MSG_CLIENT_CONNECT_RESPONSE);
            const auto* cresp = reinterpret_cast<const ClientConnectResponse*>(
                frame->second.data());
            CHECK(cresp->approved == 1);
            CHECK(cresp->pipeline_depth == 2);
        }

        auto real_first = submit_and_await(rsock, *rsession, png_bytes, model_name_env);
        CHECK(real_first.has_value());
        CHECK(real_first->first.success == 1);
        CHECK(real_first->second.size() > 1000);
        auto real_second = submit_and_await(rsock, *rsession, png_bytes, model_name_env);
        CHECK(real_second.has_value());
        CHECK(real_second->first.success == 1);
        // Byte-equality of two submits is NOT a sound invariant: every output
        // embeds the SR-marker XMP with a wall-clock cs:ts (second
        // granularity), so submits landing in different seconds differ in
        // exactly those bytes. Compare the decoded pixels (and the encoded
        // size) instead — deterministic for a deterministic pipeline.
        CHECK(outputs_equivalent(real_first->second, real_second->second));
        std::println("OK real-model path ({}): two submits on one session, {}-byte "
                     "pixel-identical results", model_name_env, real_first->second.size());

        // ── tile_size=0 (remote auto): the PC must resolve it itself. The
        //    PC log line "Auto-selected tile size ... for remote task" goes
        //    to this process's stdout (the coordinator runs in-process), so
        //    capture stdout around the submit and assert the log appeared.
        //    Two 0-submits must also be byte-identical: the probe cache
        //    guarantees the same tile is picked for the same model+buckets.
        const auto cap_path = dir / "tile0_capture.log";
        std::fflush(stdout);
        const int saved_stdout = dup_stdout_fd();
        CHECK(saved_stdout >= 0);
        const std::string cap_path_str = cap_path.string();
        CHECK(std::freopen(cap_path_str.c_str(), "w", stdout) != nullptr);
        auto auto_first = submit_and_await(rsock, *rsession, png_bytes, model_name_env, 0);
        std::fflush(stdout);
        restore_stdout_fd(saved_stdout);
        CHECK(auto_first.has_value());
        CHECK(auto_first->first.success == 1);
        CHECK(auto_first->second.size() > 1000);
        std::string captured;
        {
            std::ifstream in(cap_path);
            std::string line;
            while (std::getline(in, line)) {
                captured += line + '\n';
            }
        }
        CHECK(captured.find("Auto-selected tile size") != std::string::npos);
        CHECK(captured.find("for remote task") != std::string::npos);
        std::println("OK tile_size=0 auto path: PC logged auto-selection");
        auto auto_second = submit_and_await(rsock, *rsession, png_bytes, model_name_env, 0);
        CHECK(auto_second.has_value());
        CHECK(auto_second->first.success == 1);
        CHECK(outputs_equivalent(auto_first->second, auto_second->second));
        std::println("OK tile_size=0 auto path: two 0-submits pixel-identical "
                     "(probe cache picked the same tile)");

        // ── Protocol-level task cancel. Submit a multi-second task, shoot
        //    MSG_TASK_CANCEL at the first progress tick, and require:
        //      (a) a prompt success=0 / "canceled" answer (not a timeout),
        //      (b) the session stays usable afterwards. ────────────────────
        {
            const auto big = make_noise_jpeg(2600, 2000, 98);
            ClientTaskSubmit task = make_task(big, model_name_env, "jpg", 0);
            std::vector<uint8_t> payload(sizeof(task) + big.size());
            std::memcpy(payload.data(), &task, sizeof(task));
            std::memcpy(payload.data() + sizeof(task), big.data(), big.size());
            CHECK(send_sealed(rsock, *rsession, MessageType::MSG_CLIENT_SUBMIT,
                              payload.data(), payload.size()));

            bool cancel_sent = false;
            auto t_cancel = std::chrono::steady_clock::now();
            auto canceled = drain_until_response(
                rsock, *rsession,
                [&](const TaskProgress& p) {
                    if (!cancel_sent && p.stage == 0 && p.percent > 0) {
                        const uint8_t empty = 0;
                        CHECK(send_sealed(rsock, *rsession,
                                          MessageType::MSG_TASK_CANCEL,
                                          &empty, 0));
                        cancel_sent = true;
                        t_cancel = std::chrono::steady_clock::now();
                    }
                });
            CHECK(canceled.has_value());
            CHECK(cancel_sent);
            CHECK(canceled->first.success == 0);
            CHECK(std::string(canceled->first.error_message).find("canceled") !=
                  std::string::npos);
            const double cancel_s = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - t_cancel).count();
            CHECK(cancel_s < 60.0);
            std::println("OK MSG_TASK_CANCEL answered '{}' after {:.2f} s",
                         canceled->first.error_message, cancel_s);

            // Session reuse after the cancel: the very next submit must
            // still succeed on the same connection.
            auto after = submit_and_await(rsock, *rsession, png_bytes,
                                          model_name_env);
            CHECK(after.has_value());
            CHECK(after->first.success == 1);
            std::println("OK session still serves submits after a cancel");
        }

        // ── Dead connection mid-task: the PC must ABORT the task (not run
        //    it to completion). Open a second connection, submit the same
        //    slow input, drop the socket at the first progress tick, and
        //    watch the coordinator log for the abort line. ────────────────
        {
            TCPSocket dsock;
            auto dsession = connect_and_pair(dsock, real_port, server_identity,
                                             client_identity);
            CHECK(dsession.has_value());

            const auto big = make_noise_jpeg(2600, 2000, 98);
            ClientTaskSubmit task = make_task(big, model_name_env, "jpg", 0);
            std::vector<uint8_t> payload(sizeof(task) + big.size());
            std::memcpy(payload.data(), &task, sizeof(task));
            std::memcpy(payload.data() + sizeof(task), big.data(), big.size());
            CHECK(send_sealed(dsock, *dsession, MessageType::MSG_CLIENT_SUBMIT,
                              payload.data(), payload.size()));

            // Wait for the first real progress tick, then pull the plug.
            bool dropped = false;
            while (!dropped) {
                auto frame = recv_sealed(dsock, *dsession);
                CHECK(frame.has_value());
                CHECK(frame->first.type == MessageType::MSG_TASK_PROGRESS);
                if (frame->second.size() >= sizeof(TaskProgress)) {
                    TaskProgress prog{};
                    std::memcpy(&prog, frame->second.data(), sizeof(prog));
                    if (prog.stage == 0 && prog.percent > 0) {
                        dsock.close();
                        dropped = true;
                    }
                }
            }
            CHECK(dropped);

            // The coordinator runs in-process; its log goes to stdout.
            // Redirect stdout to a file, then poll the file for BOTH lines:
            // the handler noticing the dead peer, and — the one that matters
            // for "PC stops computing" — the worker actually exiting
            // inference after the cancel.
            const auto disc_cap_path = dir / "disconnect_capture.log";
            std::fflush(stdout);
            const int disc_saved_stdout = dup_stdout_fd();
            CHECK(disc_saved_stdout >= 0);
            const std::string disc_cap_path_str = disc_cap_path.string();
            CHECK(std::freopen(disc_cap_path_str.c_str(), "w", stdout) != nullptr);
            bool aborted = false;
            auto t_drop = std::chrono::steady_clock::now();
            double abort_s = 0.0;
            for (int i = 0; i < 480 && !aborted; ++i) {  // ≤ 120 s
                std::fflush(stdout);
                std::ifstream in(disc_cap_path);
                std::string line;
                while (std::getline(in, line)) {
                    if (line.find("inference stopped after cancel") !=
                        std::string::npos) {
                        aborted = true;
                        abort_s = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - t_drop).count();
                        break;
                    }
                }
                if (!aborted) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
            }
            std::fflush(stdout);
            restore_stdout_fd(disc_saved_stdout);
            CHECK(aborted);
            std::println("OK dead-connection mid-task: PC inference stopped after "
                         "{:.2f} s (handler noticed at first poll tick)", abort_s);

            // The surviving session must still work (engine freed, no
            // cross-connection cancel bleed).
            auto after = submit_and_await(rsock, *rsession, png_bytes,
                                          model_name_env);
            CHECK(after.has_value());
            CHECK(after->first.success == 1);
            std::println("OK other session unaffected by the dropped one");
        }

        // ── Submit-ahead staging (pipeline_depth >= 1): while a multi-second
        //    task still computes, stream in the NEXT chunked submit — its
        //    struct arms the mid-task capture and every MSG_CLIENT_DATA
        //    continuation lands across later poll ticks — then drain both
        //    responses in order. Regression for "a DATA frame arriving
        //    mid-task used to count as a protocol violation and dropped the
        //    whole session" and for "chunked prefetch size guard skipped
        //    start_ahead_decode on >4 MB chunked uploads". The staged output
        //    must also be pixel-equal to a serial resubmit of the same input. ─
        {
            const auto slow = make_noise_jpeg(2600, 2000, 98);
            const auto pipelined = make_noise_jpeg(2400, 2200, 97);
            constexpr size_t kFourMB = 4ull * 1024ull * 1024ull;
            CHECK(slow.size() > kFourMB);
            CHECK(pipelined.size() > kFourMB);

            const auto staged_log = dir / "staged_chunked_prefetch.log";
            std::fflush(stdout);
            const int staged_saved_stdout = dup_stdout_fd();
            CHECK(staged_saved_stdout >= 0);
            const std::string staged_log_str = staged_log.string();
            CHECK(std::freopen(staged_log_str.c_str(), "w", stdout) != nullptr);

            // Task A fully uploaded first — reassembly is eager, so its
            // worker is computing while task B travels.
            ClientTaskSubmit ta = make_task(slow, model_name_env, "jpg", 0);
            CHECK(send_sealed(rsock, *rsession,
                              MessageType::MSG_CLIENT_SUBMIT, &ta, sizeof(ta)));
            for (size_t off = 0; off < slow.size(); off += CLIENT_DATA_CHUNK_BYTES) {
                const size_t n =
                    std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, slow.size() - off);
                CHECK(send_sealed(rsock, *rsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  slow.data() + off, n));
            }

            // Task B streams in while A computes: exactly what a depth-2
            // phone produces.
            ClientTaskSubmit tb = make_task(pipelined, model_name_env, "jpg", 0);
            CHECK(send_sealed(rsock, *rsession,
                              MessageType::MSG_CLIENT_SUBMIT, &tb, sizeof(tb)));
            for (size_t off = 0; off < pipelined.size(); off += CLIENT_DATA_CHUNK_BYTES) {
                const size_t n =
                    std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, pipelined.size() - off);
                CHECK(send_sealed(rsock, *rsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  pipelined.data() + off, n));
            }

            auto resp_a = drain_until_response(rsock, *rsession, nullptr);
            CHECK(resp_a.has_value());
            CHECK(resp_a->first.success == 1);
            auto resp_b = drain_until_response(rsock, *rsession, nullptr);
            CHECK(resp_b.has_value());
            CHECK(resp_b->first.success == 1);

            std::fflush(stdout);
            restore_stdout_fd(staged_saved_stdout);

            size_t chunked_prefetch_count = 0;
            {
                std::ifstream in(staged_log);
                std::string line;
                while (std::getline(in, line)) {
                    if (line.find("Submit-ahead prefetch decode started for") !=
                            std::string::npos &&
                        line.find("(chunked)") != std::string::npos) {
                        ++chunked_prefetch_count;
                    }
                }
            }
            CHECK(chunked_prefetch_count >= 2);

            auto serial_b = submit_chunked_and_await(
                rsock, *rsession, pipelined, model_name_env, "jpg", 0);
            CHECK(serial_b.has_value());
            CHECK(serial_b->first.success == 1);
            CHECK(outputs_equivalent(resp_b->second, serial_b->second));
            std::println("OK submit-ahead staging: {:.2f} MB+{:.2f} MB pipelined, "
                         "{} chunked prefetch(es), responses in order, pixels identical to serial",
                         static_cast<double>(slow.size()) / (1024.0 * 1024.0),
                         static_cast<double>(pipelined.size()) / (1024.0 * 1024.0),
                         chunked_prefetch_count);
        }

        // ── Submit-ahead prefetch DECODE failure: the head staged entry now
        //    decodes on a helper thread while task A computes. A corrupted
        //    task B must surface exactly the inline-path per-task error in
        //    its own response (success=0), never kill the session, and leave
        //    a following submit working. ────────────────────────────────────
        {
            const auto slow = make_noise_jpeg(2600, 2000, 98);
            auto broken = make_noise_jpeg(2400, 2200, 97);
            // Kill the JPEG signature so the decoder rejects it deterministically.
            broken[0] = 0xDE;
            broken[1] = 0xAD;

            ClientTaskSubmit ta = make_task(slow, model_name_env, "jpg", 0);
            CHECK(send_sealed(rsock, *rsession,
                              MessageType::MSG_CLIENT_SUBMIT, &ta, sizeof(ta)));
            for (size_t off = 0; off < slow.size(); off += CLIENT_DATA_CHUNK_BYTES) {
                const size_t n =
                    std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, slow.size() - off);
                CHECK(send_sealed(rsock, *rsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  slow.data() + off, n));
            }

            ClientTaskSubmit tb = make_task(broken, model_name_env, "jpg", 0);
            CHECK(send_sealed(rsock, *rsession,
                              MessageType::MSG_CLIENT_SUBMIT, &tb, sizeof(tb)));
            for (size_t off = 0; off < broken.size(); off += CLIENT_DATA_CHUNK_BYTES) {
                const size_t n =
                    std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, broken.size() - off);
                CHECK(send_sealed(rsock, *rsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  broken.data() + off, n));
            }

            auto resp_a = drain_until_response(rsock, *rsession, nullptr);
            CHECK(resp_a.has_value());
            CHECK(resp_a->first.success == 1);
            auto resp_b = drain_until_response(rsock, *rsession, nullptr);
            CHECK(resp_b.has_value());
            CHECK(resp_b->first.success == 0);
            const std::string err(resp_b->first.error_message);
            CHECK(err.find("input decode failed") != std::string::npos);

            auto after = submit_chunked_and_await(
                rsock, *rsession, slow, model_name_env, "jpg", 0);
            CHECK(after.has_value());
            CHECK(after->first.success == 1);
            std::println("OK submit-ahead prefetch failure: '{}' propagated "
                         "per-task, session survived",
                         err);
        }

        // ── Queue-head promotion prefetch: send 5 >4 MB chunked submits so
        //    inflight saturates at kMaxInflightTasks (3) and multiple complete
        //    captures sit in captures. Popping capture #4 must immediately
        //    trigger prefetch for capture #5 when it becomes the new head. ──
        {
            const auto over_4mb = make_noise_jpeg(2100, 1700, 98);
            constexpr size_t kFourMB = 4ull * 1024ull * 1024ull;
            CHECK(over_4mb.size() > kFourMB);
            constexpr size_t kPromoBatch = 5;

            const auto promo_log = dir / "queue_head_promo_prefetch.log";
            std::fflush(stdout);
            const int promo_saved_stdout = dup_stdout_fd();
            CHECK(promo_saved_stdout >= 0);
            const std::string promo_log_str = promo_log.string();
            CHECK(std::freopen(promo_log_str.c_str(), "w", stdout) != nullptr);

            for (size_t i = 0; i < kPromoBatch; ++i) {
                ClientTaskSubmit t = make_task(over_4mb, model_name_env, "jpg", 512);
                CHECK(send_sealed(rsock, *rsession,
                                  MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                for (size_t off = 0; off < over_4mb.size(); off += CLIENT_DATA_CHUNK_BYTES) {
                    const size_t n =
                        std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, over_4mb.size() - off);
                    CHECK(send_sealed(rsock, *rsession,
                                      MessageType::MSG_CLIENT_DATA,
                                      over_4mb.data() + off, n));
                }
            }
            for (size_t i = 0; i < kPromoBatch; ++i) {
                auto resp = drain_until_response(rsock, *rsession, nullptr);
                CHECK(resp.has_value());
                CHECK(resp->first.success == 1);
            }

            std::fflush(stdout);
            restore_stdout_fd(promo_saved_stdout);

            size_t promo_prefetch_count = 0;
            {
                std::ifstream in(promo_log);
                std::string line;
                while (std::getline(in, line)) {
                    if (line.find("Submit-ahead prefetch decode started for") !=
                            std::string::npos &&
                        line.find("(chunked)") != std::string::npos) {
                        ++promo_prefetch_count;
                    }
                }
            }
            CHECK(promo_prefetch_count == kPromoBatch);
            std::println("OK queue-head promotion prefetch: {}/{} >4 MB chunked "
                         "submits prefetched",
                         promo_prefetch_count, kPromoBatch);
        }

        // ── Big input, chunked vs single-frame upload. The same noise JPEG
        //    (8-20MB) is submitted through both wire formats; the real model
        //    must produce equivalent outputs (identical decoded pixels), and
        //    the process peak RSS must be LOWER on the chunked path — that
        //    is the whole point of chunking: neither side ever materializes
        //    full plaintext+wire copies of the input simultaneously. ───────
        {
            const auto big = make_noise_jpeg(2600, 2000, 100);
            constexpr uint64_t MB = 1024ull * 1024ull;
            CHECK(big.size() >= 8 * MB);
            CHECK(big.size() <= 20 * MB);
            std::println("big-input test: {:.2f} MB noise JPEG",
                         static_cast<double>(big.size()) / MB);

            const bool can_measure = reset_peak_rss();
            auto via_chunks = submit_chunked_and_await(
                rsock, *rsession, big, model_name_env, "jpg", 0);
            CHECK(via_chunks.has_value());
            CHECK(via_chunks->first.success == 1);
            const long peak_chunked = can_measure ? peak_rss_kb() : -1;

            if (can_measure) {
                CHECK(reset_peak_rss());
            }
            auto via_single = submit_and_await(rsock, *rsession, big,
                                               model_name_env, 0, "jpg");
            CHECK(via_single.has_value());
            CHECK(via_single->first.success == 1);
            const long peak_single = can_measure ? peak_rss_kb() : -1;

            CHECK(outputs_equivalent(via_chunks->second, via_single->second));
            std::println("OK big input: chunked and single-frame outputs equivalent "
                         "({} vs {} bytes)",
                         via_chunks->second.size(), via_single->second.size());

            if (can_measure && peak_chunked > 0 && peak_single > 0) {
                const double c = static_cast<double>(peak_chunked) / 1024.0;
                const double s = static_cast<double>(peak_single) / 1024.0;
                std::println("peak RSS: chunked {:.1f} MB vs single-frame {:.1f} MB "
                             "(saved {:.1f} MB)", c, s, s - c);
                CHECK(peak_chunked < peak_single);
            } else {
                std::println("peak RSS probe unavailable; skipping the "
                             "chunked<singe assertion");
            }
        }

        // ── EXIF orientation=6 (portrait JPEG): the PC must bake the
        //    rotation in after decode, so the same stored 64x48 frame comes
        //    back as width/height swapped relative to the EXIF-free JPEG of
        //    identical pixels. Asserted on the decoded output dimensions.
        auto exif_jpeg_dims = [&]() -> std::pair<int, int> {
            // 64x48 landscape stored, tagged orientation 6 (rotate 90° CW).
            std::vector<uint8_t> jpeg_bytes;
            {
                Image img(64, 48, 3);
                for (int y = 0; y < 48; ++y) {
                    for (int x = 0; x < 64; ++x) {
                        uint8_t* px = img.data() + (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 3;
                        px[0] = static_cast<uint8_t>(x * 4);
                        px[1] = static_cast<uint8_t>(y * 5);
                        px[2] = 0x80;
                    }
                }
                auto saved = img.save_to_memory("jpg", 90);
                CHECK(saved.has_value());
                jpeg_bytes = std::move(*saved);
            }
            // APP1 "Exif\0\0" with an IFD0 holding only Orientation=6,
            // spliced after the SOI (same shape as test_exif's builder).
            const uint8_t app1[] = {
                0xFF, 0xE1, 0x00, 0x22,
                'E', 'x', 'i', 'f', 0, 0,
                'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,
                0x01, 0x00,
                0x12, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00,
                0x06, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00,
            };
            std::vector<uint8_t> tagged;
            tagged.reserve(jpeg_bytes.size() + sizeof(app1));
            const auto* jb = jpeg_bytes.data();
            tagged.insert(tagged.end(), jb, jb + 2);
            tagged.insert(tagged.end(), app1, app1 + sizeof(app1));
            tagged.insert(tagged.end(), jb + 2, jb + jpeg_bytes.size());

            auto out = submit_and_await(rsock, *rsession, tagged, model_name_env,
                                        64, "jpg");
            CHECK(out.has_value());
            CHECK(out->first.success == 1);
            auto decoded = Image::load_from_memory("jpg", out->second);
            CHECK(decoded.has_value());
            return {decoded->width(), decoded->height()};
        }();
        // Baseline: the same JPEG pixels without the EXIF tag.
        {
            Image img(64, 48, 3);
            for (int y = 0; y < 48; ++y) {
                for (int x = 0; x < 64; ++x) {
                    uint8_t* px = img.data() + (static_cast<size_t>(y) * 64 + static_cast<size_t>(x)) * 3;
                    px[0] = static_cast<uint8_t>(x * 4);
                    px[1] = static_cast<uint8_t>(y * 5);
                    px[2] = 0x80;
                }
            }
            auto saved = img.save_to_memory("jpg", 90);
            CHECK(saved.has_value());
            auto out = submit_and_await(rsock, *rsession, *saved, model_name_env,
                                        64, "jpg");
            CHECK(out.has_value());
            CHECK(out->first.success == 1);
            auto decoded = Image::load_from_memory("jpg", out->second);
            CHECK(decoded.has_value());
            CHECK(decoded->width() > decoded->height());  // landscape base
            CHECK(exif_jpeg_dims.first == decoded->height());
            CHECK(exif_jpeg_dims.second == decoded->width());
            std::println("OK orientation=6 remote path: output {}x{} vs baseline "
                         "{}x{} (width/height swapped)",
                         exif_jpeg_dims.first, exif_jpeg_dims.second,
                         decoded->width(), decoded->height());
        }

        rsock.close();
        real.stop();
    }

    // ── Zero-copy payload staging, prefetch handoff, and process_locally move
    //    unit & regression tests (always run, no real model weights needed). ─
    {
        // (1) Multi-chunk staging reserves exact `want` capacity once (no 2x
        //     growth over-allocation or reallocation) and single-chunk staging
        //     moves the incoming vector buffer without copying.
        {
            constexpr uint32_t kWant = 300 * 1024;
            CoordinatorTestAccess::CapturedSubmit cap;
            const uint8_t* first_buf = nullptr;
            uint32_t sent = 0;
            uint8_t fill = 1;
            while (sent < kWant) {
                const uint32_t n = std::min<uint32_t>(64 * 1024, kWant - sent);
                std::vector<uint8_t> chunk(n, fill++);
                CoordinatorTestAccess::stage_chunk_data(cap, std::move(chunk), kWant);
                if (first_buf == nullptr) {
                    first_buf = cap.staged_data.data();
                }
                CHECK(cap.staged_data.data() == first_buf);
                CHECK(cap.staged_data.capacity() == kWant);
                sent += n;
            }
            CHECK(cap.staged_data.size() == kWant);
            CHECK(cap.staged_data.capacity() == kWant);
            CHECK(cap.staged_data[0] == 1);
            CHECK(cap.staged_data[kWant - 1] == static_cast<uint8_t>(fill - 1));
            std::println("OK multi-chunk staging reserved exact {} bytes with zero reallocations",
                         kWant);
        }
        {
            constexpr uint32_t kWant = 128 * 1024;
            CoordinatorTestAccess::CapturedSubmit cap;
            std::vector<uint8_t> chunk(kWant, 0x5A);
            const uint8_t* orig_ptr = chunk.data();
            CoordinatorTestAccess::stage_chunk_data(cap, std::move(chunk), kWant);
            CHECK(cap.staged_data.data() == orig_ptr);
            CHECK(cap.staged_data.size() == kWant);
            CHECK(cap.staged_data.capacity() == kWant);
            std::println("OK single-chunk staging moved buffer pointer without copying");
        }

        // (2) Prefetched head capture (cap.ahead != nullptr) transfers
        //     staged_data ownership to the prefetch worker, is recognized as
        //     complete by capture_input_complete, and skips copying compressed
        //     bytes in assemble_capture. Non-prefetched chunked assemble_capture
        //     moves staged_data without copying.
        {
            Coordinator unit_coord;
            ClientTaskSubmit task = make_task(png_bytes, "fake-payload-x1", "png", 64);
            std::vector<uint8_t> hdr_payload(sizeof(ClientTaskSubmit));
            std::memcpy(hdr_payload.data(), &task, sizeof(task));

            // Non-prefetched chunked capture: assemble_capture moves staged_data.
            {
                CoordinatorTestAccess::CapturedSubmit cap;
                cap.payload = hdr_payload;
                cap.staged_data = png_bytes;
                const uint8_t* staged_ptr = cap.staged_data.data();
                CHECK(CoordinatorTestAccess::capture_input_complete(unit_coord, cap));

                ClientTaskSubmit parsed{};
                std::vector<uint8_t> input_out;
                std::string err;
                CHECK(CoordinatorTestAccess::assemble_capture(
                    unit_coord, cap, parsed, input_out, err));
                CHECK(err.empty());
                CHECK(parsed.input_data_length == png_bytes.size());
                CHECK(input_out.data() == staged_ptr);
                CHECK(input_out.size() == png_bytes.size());
                CHECK(cap.staged_data.empty());
            }

            // Prefetched chunked capture: start_ahead_decode moves staged_data
            // out, capture_input_complete stays true, assemble_capture leaves
            // input_out empty while preserving task_out.
            {
                CoordinatorTestAccess::CapturedSubmit cap;
                cap.payload = hdr_payload;
                cap.staged_data = png_bytes;
                CoordinatorTestAccess::start_ahead_decode(unit_coord, cap);
                CHECK(cap.ahead != nullptr);
                CHECK(cap.staged_data.empty());
                CHECK(CoordinatorTestAccess::capture_input_complete(unit_coord, cap));

                ClientTaskSubmit parsed{};
                std::vector<uint8_t> input_out = {1, 2, 3};
                std::string err;
                CHECK(CoordinatorTestAccess::assemble_capture(
                    unit_coord, cap, parsed, input_out, err));
                CHECK(err.empty());
                CHECK(parsed.input_data_length == png_bytes.size());
                CHECK(input_out.empty());

                std::unique_lock<std::mutex> lk(cap.ahead->mtx);
                cap.ahead->cv.wait(lk, [&] { return cap.ahead->ready; });
                CHECK(cap.ahead->ok);
                CHECK(cap.ahead->width == 64);
                CHECK(cap.ahead->height == 48);
            }
            std::println("OK prefetched & chunked capture_input_complete / assemble_capture move semantics");
        }

        // (3) process_locally moves the encoded std::vector<uint8_t> out of
        //     save_to_memory without copying, AND a pipelined chunked batch
        //     with a prefetched head capture is not intercepted by the head
        //     reassembly gate when subsequent chunked submits arrive.
        {
            const auto fake_models = dir / "fake_models";
            std::filesystem::create_directories(fake_models);
            {
                std::ofstream(fake_models / "fake-payload-x1.param") << "7767517\n0 0\n";
                std::ofstream(fake_models / "fake-payload-x1.bin") << "0";
            }

            Coordinator fake_coord;
            fake_coord.set_models_directory(fake_models);
            fake_coord.set_trust_store_path(trust_path);
            fake_coord.set_engine_idle_timeout(std::chrono::seconds{0});
            fake_coord.set_engine_factory([]() -> std::expected<std::unique_ptr<Engine>, std::string> {
                return std::make_unique<FakePayloadTestEngine>(30);
            });

            // Direct process_locally move check: save_png_libdeflate reserves
            // compressed_size + meta_reserve (> size()), so a copy shrinks
            // capacity() to size() whereas std::move(*encoded) preserves the
            // original buffer with capacity() > size().
            {
                std::vector<uint8_t> raw(32 * 24 * 3, 0x7F);
                ProcessingConfig cfg;
                cfg.tile_size = 64;
                cfg.tile_overlap = 4;
                auto res = fake_coord.process_locally(
                    raw, 32, 24, 3, "fake-payload-x1", cfg, "png", 90);
                CHECK(res.has_value());
                CHECK(!res->empty());
                CHECK(res->capacity() > res->size());
                auto decoded = Image::load_from_memory("png", *res);
                CHECK(decoded.has_value());
                CHECK(decoded->width() == 32 && decoded->height() == 24);
                std::println("OK process_locally moved encoded buffer (size={} capacity={})",
                             res->size(), res->capacity());
            }

            // Animated GIF local processing: animated output preserved for gif/webp,
            // flattened to static first frame for png.
            {
                AnimatedImage anim;
                anim.width = 12;
                anim.height = 10;
                anim.loop_count = 0;
                Image f1(12, 10, 3);
                std::fill(f1.data(), f1.data() + 12 * 10 * 3, static_cast<uint8_t>(0x30));
                Image f2(12, 10, 3);
                std::fill(f2.data(), f2.data() + 12 * 10 * 3, static_cast<uint8_t>(0xC0));
                anim.frames.push_back(AnimationFrame{std::move(f1), 80});
                anim.frames.push_back(AnimationFrame{std::move(f2), 120});
                auto gif_bytes = save_animated_to_memory(anim, "gif", 90);
                CHECK(gif_bytes.has_value());

                ProcessingConfig cfg;
                cfg.tile_size = 64;
                cfg.tile_overlap = 4;

                auto anim_gif_out =
                    fake_coord.process_locally_animated("gif", *gif_bytes, "fake-payload-x1", cfg, "gif", 90);
                CHECK(anim_gif_out.has_value());
                auto decoded_gif = load_animated_from_memory("gif", *anim_gif_out);
                CHECK(decoded_gif.has_value());
                CHECK(decoded_gif->frames.size() == 2);
                CHECK(decoded_gif->width == 12 && decoded_gif->height == 10);

                auto anim_png_out =
                    fake_coord.process_locally_animated("gif", *gif_bytes, "fake-payload-x1", cfg, "png", 90);
                CHECK(anim_png_out.has_value());
                auto decoded_png = Image::load_from_memory("png", *anim_png_out);
                CHECK(decoded_png.has_value());
                CHECK(decoded_png->width() == 12 && decoded_png->height() == 10);
                std::println("OK process_locally_animated preserved 2-frame GIF and flattened PNG fallback");
            }

            // Direct prepare_task_input regression test: 16-bit PNG & TIFF (1..4ch)
            // must normalize to 8-bit without null-pointer dereference.
            {
                for (const char* fmt : {"png", "tiff"}) {
                    for (int ch : {1, 2, 3, 4}) {
                        Image img16(12, 8, ch, 16);
                        for (size_t i = 0; i < img16.sample_count(); ++i) {
                            img16.data16()[i] = static_cast<uint16_t>((i * 1531u + 257u) & 0xFFFFu);
                        }
                        auto enc = img16.save_to_memory(fmt);
                        CHECK(enc.has_value());

                        ClientTaskSubmit t = make_task(*enc, "fake-payload-x1", fmt, 64);
                        std::vector<uint8_t> pixels_out;
                        int w = 0, h = 0, c = 0;
                        ImageMetadata meta_out;
                        auto err = CoordinatorTestAccess::prepare_task_input(fake_coord, t, *enc, pixels_out, w, h, c,
                                                                             meta_out);
                        CHECK(!err.has_value());
                        CHECK(w == 12 && h == 8);
                        const int expected_c = (ch == 4) ? 4 : 3;
                        CHECK(c == expected_c);
                        CHECK(pixels_out.size() == static_cast<size_t>(w * h * c));
                        for (size_t i = 0; i < static_cast<size_t>(w * h); ++i) {
                            const uint16_t* s = img16.data16() + i * static_cast<size_t>(ch);
                            const uint8_t* d = pixels_out.data() + i * static_cast<size_t>(c);
                            const uint8_t exp_r = Image::downconvert_u16_to_u8(s[0]);
                            const uint8_t exp_g = Image::downconvert_u16_to_u8(ch >= 3 ? s[1] : s[0]);
                            const uint8_t exp_b = Image::downconvert_u16_to_u8(ch >= 3 ? s[2] : s[0]);
                            CHECK(d[0] == exp_r && d[1] == exp_g && d[2] == exp_b);
                            if (c == 4) {
                                CHECK(d[3] == Image::downconvert_u16_to_u8(s[3]));
                            }
                        }
                    }
                }
                std::println("OK prepare_task_input normalized 16-bit PNG and TIFF (1..4ch) to 8-bit");
            }

            // End-to-end pipelined chunked batch: 5 multi-chunk submits back-
            // to-back saturate kMaxInflightTasks (3), leaving capture #4
            // prefetched at captures.front() while capture #5's SUBMIT and DATA
            // chunks arrive. Head reassembly gate must not intercept capture #5.
            const uint16_t fake_port = reserve_test_port(
                fake_coord, server_identity, trust_path);
            TCPSocket fsock;
            CHECK(fsock.connect_with_timeout("127.0.0.1", fake_port, 5000));
            fsock.set_timeout(30000);
            auto fsession = client_handshake(fsock, server_identity, client_identity);
            CHECK(fsession.has_value());
            {
                ClientConnectRequest creq{};
                std::strncpy(creq.device_name, "loopback-fake", sizeof(creq.device_name) - 1);
                const auto fp = fingerprint(client_identity.public_key());
                std::strncpy(creq.fingerprint, fp.c_str(), sizeof(creq.fingerprint) - 1);
                CHECK(send_sealed(fsock, *fsession,
                                  MessageType::MSG_CLIENT_CONNECT_REQUEST,
                                  &creq, sizeof(creq)));
                auto cframe = recv_sealed(fsock, *fsession);
                CHECK(cframe.has_value());
                CHECK(cframe->first.type == MessageType::MSG_CLIENT_CONNECT_RESPONSE);
            }

            constexpr size_t kBatch = 5;
            const size_t half = std::max<size_t>(1, png_bytes.size() / 2);
            for (size_t i = 0; i < kBatch; ++i) {
                ClientTaskSubmit t = make_task(png_bytes, "fake-payload-x1", "png", 64);
                CHECK(send_sealed(fsock, *fsession,
                                  MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                CHECK(send_sealed(fsock, *fsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  png_bytes.data(), half));
                CHECK(send_sealed(fsock, *fsession,
                                  MessageType::MSG_CLIENT_DATA,
                                  png_bytes.data() + half, png_bytes.size() - half));
            }
            for (size_t i = 0; i < kBatch; ++i) {
                auto resp = drain_until_response(fsock, *fsession, nullptr);
                CHECK(resp.has_value());
                CHECK(resp->first.success == 1);
                auto dec = Image::load_from_memory("jpg", resp->second);
                CHECK(dec.has_value());
                CHECK(dec->width() == 64 && dec->height() == 48);
            }

            // End-to-end 16-bit PNG and TIFF remote offload through FakePayloadTestEngine.
            for (const char* fmt : {"png", "tiff"}) {
                const uint64_t trims_before_task = trim_process_memory_count();
                Image img16(24, 16, 3, 16);
                for (size_t i = 0; i < img16.sample_count(); ++i) {
                    img16.data16()[i] = static_cast<uint16_t>((i * 2029u + 511u) & 0xFFFFu);
                }
                auto enc = img16.save_to_memory(fmt);
                CHECK(enc.has_value());
                ClientTaskSubmit t = make_task(*enc, "fake-payload-x1", fmt, 64);
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_DATA, enc->data(), enc->size()));
                auto resp = drain_until_response(fsock, *fsession, nullptr);
                CHECK(resp.has_value());
                CHECK(resp->first.success == 1);
                auto dec = Image::load_from_memory("jpg", resp->second);
                CHECK(dec.has_value());
                CHECK(dec->width() == 24 && dec->height() == 16);
                // Coordinator::run_client_task() must call trim_process_memory() after task completion.
                const auto trim_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (trim_process_memory_count() == trims_before_task &&
                       std::chrono::steady_clock::now() < trim_deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                }
                CHECK(trim_process_memory_count() > trims_before_task);
            }

            // Error path in run_client_task() (missing model) must also trim process memory.
            {
                const uint64_t trims_before_err = trim_process_memory_count();
                ClientTaskSubmit t = make_task(png_bytes, "nonexistent-model-for-trim-test", "png", 64);
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_DATA, png_bytes.data(), png_bytes.size()));
                auto resp = drain_until_response(fsock, *fsession, nullptr);
                CHECK(resp.has_value());
                CHECK(resp->first.success == 0);
                const auto trim_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
                while (trim_process_memory_count() == trims_before_err &&
                       std::chrono::steady_clock::now() < trim_deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{5});
                }
                CHECK(trim_process_memory_count() > trims_before_err);
            }

            // Coordinator::release_engine_if_idle() must call trim_process_memory() when releasing.
            {
                fake_coord.set_engine_idle_timeout(std::chrono::seconds{1});
                // Submit one task after changing the policy so engine_slot_ arms last_used_.
                ClientTaskSubmit t = make_task(png_bytes, "fake-payload-x1", "png", 64);
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_DATA, png_bytes.data(), png_bytes.size()));
                auto resp = drain_until_response(fsock, *fsession, nullptr);
                CHECK(resp.has_value());
                CHECK(resp->first.success == 1);
                CHECK(fake_coord.has_engine());

                // Wait until the task thread finishes its own run_client_task trim,
                // then wait for the 1s idle window to expire and release the engine.
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
                const uint64_t trims_before_idle = trim_process_memory_count();
                const auto idle_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{4};
                while (fake_coord.has_engine() && std::chrono::steady_clock::now() < idle_deadline) {
                    if (CoordinatorTestAccess::release_engine_if_idle(fake_coord)) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{20});
                }
                CHECK(!fake_coord.has_engine());
                CHECK(trim_process_memory_count() >= trims_before_idle + 1);
                // Calling again with no engine loaded is a no-op and must not trim.
                const uint64_t trims_after_idle = trim_process_memory_count();
                CHECK(!CoordinatorTestAccess::release_engine_if_idle(fake_coord));
                CHECK(trim_process_memory_count() == trims_after_idle);
            }
            // Direct Image::take_u8_pixels() contract test: moves 8-bit buffer
            // without reallocating, trims +16 upload slack to exact size(),
            // resets moved-from Image to invalid, and converts 16-bit images.
            {
                Image img8(17, 13, 3, 8);
                for (size_t i = 0; i < img8.size(); ++i) {
                    img8.data()[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
                }
                const uint8_t* orig_ptr = img8.data();
                const size_t orig_size = img8.size();
                std::vector<uint8_t> moved = img8.take_u8_pixels();
                CHECK(moved.data() == orig_ptr);
                CHECK(moved.size() == orig_size);
                CHECK(!img8.valid());
                CHECK(img8.width() == 0 && img8.height() == 0);
                for (size_t i = 0; i < orig_size; ++i) {
                    CHECK(moved[i] == static_cast<uint8_t>((i * 37u + 11u) & 0xFFu));
                }

                Image img16(11, 7, 3, 16);
                for (size_t i = 0; i < img16.sample_count(); ++i) {
                    img16.data16()[i] = static_cast<uint16_t>((i * 1009u + 73u) & 0xFFFFu);
                }
                std::vector<uint8_t> conv = img16.take_u8_pixels();
                CHECK(conv.size() == 11u * 7u * 3u);
                CHECK(!img16.valid());
                for (size_t i = 0; i < conv.size(); ++i) {
                    CHECK(conv[i] == Image::downconvert_u16_to_u8(static_cast<uint16_t>((i * 1009u + 73u) & 0xFFFFu)));
                }

                Image empty;
                CHECK(empty.take_u8_pixels().empty());
                std::println("OK Image::take_u8_pixels moved 8-bit buffer without copy and trimmed slack");
            }

            // Bounded MSG_CLIENT_RESPONSE + MSG_CLIENT_DATA chunked response test:
            // An incompressible PNG result > CLIENT_DATA_CHUNK_BYTES (8 MiB) must
            // cap the leading MSG_CLIENT_RESPONSE frame to sizeof(ClientTaskResponse)
            // + CLIENT_DATA_CHUNK_BYTES and stream remaining bytes as <=8 MiB
            // MSG_CLIENT_DATA frames matching jni_remote_session.cpp reassembly.
            {
                constexpr int kNoiseW = 1920;
                constexpr int kNoiseH = 1600;
                std::mt19937 rng(0xC41A7E01U);
                Image noise_img(kNoiseW, kNoiseH, 3, 8);
                for (size_t i = 0; i < noise_img.size(); ++i) {
                    noise_img.data()[i] = static_cast<uint8_t>(rng());
                }
                auto noise_png = noise_img.save_to_memory("png", 61);
                CHECK(noise_png.has_value());
                CHECK(noise_png->size() > CLIENT_DATA_CHUNK_BYTES);

                ClientTaskSubmit t = make_task(*noise_png, "fake-payload-x1", "png", 512);
                std::strncpy(t.output_format, "png", sizeof(t.output_format) - 1);
                t.tile_overlap = 0;
                t.output_quality = 61;
                CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_SUBMIT, &t, sizeof(t)));
                for (size_t off = 0; off < noise_png->size(); off += CLIENT_DATA_CHUNK_BYTES) {
                    const size_t n = std::min<size_t>(CLIENT_DATA_CHUNK_BYTES, noise_png->size() - off);
                    CHECK(send_sealed(fsock, *fsession, MessageType::MSG_CLIENT_DATA, noise_png->data() + off, n));
                }

                std::vector<uint8_t> assembled;
                bool have_response = false;
                size_t expected_total = 0;
                size_t data_chunks = 0;
                while (true) {
                    auto frame = recv_sealed(fsock, *fsession);
                    CHECK(frame.has_value());
                    if (frame->first.type == MessageType::MSG_TASK_PROGRESS) {
                        continue;
                    }
                    if (frame->first.type == MessageType::MSG_CLIENT_DATA) {
                        CHECK(have_response);
                        CHECK(frame->second.size() > 0);
                        CHECK(frame->second.size() <= CLIENT_DATA_CHUNK_BYTES);
                        ++data_chunks;
                        assembled.insert(assembled.end(), frame->second.begin(), frame->second.end());
                        if (assembled.size() >= expected_total) {
                            break;
                        }
                        continue;
                    }
                    CHECK(frame->first.type == MessageType::MSG_CLIENT_RESPONSE);
                    CHECK(!have_response);
                    have_response = true;
                    CHECK(frame->second.size() == sizeof(ClientTaskResponse) + CLIENT_DATA_CHUNK_BYTES);
                    assembled = std::move(frame->second);
                    const auto* hdr = reinterpret_cast<const ClientTaskResponse*>(assembled.data());
                    CHECK(hdr->success == 1);
                    CHECK(hdr->result_data_length > CLIENT_DATA_CHUNK_BYTES);
                    expected_total = sizeof(ClientTaskResponse) + hdr->result_data_length;
                }
                CHECK(data_chunks >= 1);
                CHECK(assembled.size() == expected_total);

                const std::span<const uint8_t> png_span(assembled.data() + sizeof(ClientTaskResponse),
                                                        assembled.size() - sizeof(ClientTaskResponse));
                auto dec = Image::load_from_memory("png", png_span);
                CHECK(dec.has_value());
                CHECK(dec->width() == kNoiseW && dec->height() == kNoiseH && dec->channels() == 3);
                CHECK(std::memcmp(dec->data(), noise_img.data(), noise_img.size()) == 0);
                std::println(
                    "OK bounded 8 MiB MSG_CLIENT_RESPONSE + {} MSG_CLIENT_DATA chunk(s) ({} bytes) decoded bit-exact",
                    data_chunks, png_span.size());
            }

            fsock.close();
            fake_coord.stop();
            std::println("OK pipelined 5x multi-chunk batch + 16-bit PNG/TIFF offload + memory trims passed");
        }
    }

    std::filesystem::remove_all(dir);
    std::println("ALL DISTRIBUTED SESSION TESTS PASSED");
    return 0;
}
