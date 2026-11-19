#include "jni_common.hpp"

#include <errno.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <mutex>
#include <string_view>

#include "utils/crypto_sodium.hpp"

namespace upix::jni {

namespace {

// Per-thread JNI error slot: concurrent calls from different Java threads no
// longer clobber each other's message.
thread_local std::string g_jni_last_error;

// Process-wide long-term Ed25519 identity. Loaded once via nativeLoadIdentity;
// used by every worker/client connection to sign the ECDH handshake.
// Guarded by g_identity_mutex because nativeLoadIdentity may run while other
// threads are mid-call; readers take a cheap shared_ptr snapshot instead of
// holding the lock across network I/O.
std::mutex g_identity_mutex;
std::shared_ptr<const upix::IdentityKey> g_identity;

auto finish_encrypted_frame(
    upix::TCPSocket& socket,
    upix::EncryptedSession& session,
    const std::vector<uint8_t>& hdr_buf,
    std::string_view label
) -> upix::expected<DecryptedFrame, std::string> {
    auto parsed = upix::Protocol::parse_header(hdr_buf);
    if (!parsed) {
        return std::unexpected(std::format("{} header invalid", label));
    }
    if (parsed->payload_length > MAX_PAYLOAD_LENGTH) {
        return std::unexpected(
            std::format("{} payload too large: {} bytes", label, parsed->payload_length));
    }
    std::vector<uint8_t> wire(upix::Protocol::HEADER_SIZE + parsed->payload_length);
    std::memcpy(wire.data(), hdr_buf.data(), upix::Protocol::HEADER_SIZE);
    if (parsed->payload_length > 0) {
        if (!socket.receive_all(wire.data() + upix::Protocol::HEADER_SIZE,
                                parsed->payload_length).has_value()) {
            return std::unexpected(std::format("{} payload recv failed", label));
        }
    }
    auto opened = session.open(wire.data(), wire.size());
    if (!opened) {
        return std::unexpected(std::format("{} MAC failed", label));
    }
    return std::move(*opened);
}

}  // namespace

std::atomic<bool> g_peer_avif_decode{false};
std::atomic<bool> g_peer_avif_encode{false};
std::atomic<int> g_peer_pipeline_depth{0};

void set_jni_last_error(const std::string& error_message) {
    g_jni_last_error = error_message;
}

auto get_jni_last_error() -> std::string {
    return g_jni_last_error;
}

auto identity_snapshot() -> std::shared_ptr<const upix::IdentityKey> {
    std::lock_guard<std::mutex> lock(g_identity_mutex);
    return g_identity;
}

void set_identity(std::shared_ptr<const upix::IdentityKey> identity) {
    std::lock_guard<std::mutex> lock(g_identity_mutex);
    g_identity = std::move(identity);
}

auto build_encoder_options(
    jint png_level,
    jint jpeg_subsampling,
    jint webp_method,
    jboolean webp_lossless,
    jint avif_speed,
    jint avif_subsampling,
    jint avif_threads
) -> upix::EncoderOptions {
    upix::EncoderOptions opts;
    opts.png_level = std::clamp(static_cast<int>(png_level), -1, 9);
    opts.jpeg_subsampling = (jpeg_subsampling == 422 || jpeg_subsampling == 444)
        ? static_cast<int>(jpeg_subsampling)
        : 420;
    opts.webp_method = std::clamp(static_cast<int>(webp_method), -1, 6);
    opts.webp_lossless = (webp_lossless == JNI_TRUE);
    opts.avif_speed = std::clamp(static_cast<int>(avif_speed), 0, 10);
    opts.avif_subsampling = (avif_subsampling == 444) ? 444 : 420;
    opts.avif_threads = std::clamp(static_cast<int>(avif_threads), 0, 64);
    return opts;
}

auto read_jstring(JNIEnv* env, jstring value) -> upix::expected<std::string, std::string> {
    if (value == nullptr) {
        return std::unexpected("Java string is null");
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) {
        return std::unexpected("GetStringUTFChars failed");
    }
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

auto run_client_handshake(
    upix::TCPSocket& socket,
    const std::array<uint8_t, 32>& peer_identity_pubkey,
    const upix::IdentityKey& local_identity,
    bool tofu_mode,
    std::array<uint8_t, 32>* learned_peer_pub
) -> upix::expected<upix::EncryptedSession, std::string> {
    upix::sodium::init();

    // (1) Generate ephemeral X25519 keypair, send KEY_HELLO (plaintext).
    auto eph = upix::sodium::x25519_keygen();
    const auto c_eph_pub = eph.public_key;
    const auto c_id_pub = local_identity.public_key();

    upix::KeyHelloMessage c_hello{};
    std::memcpy(c_hello.eph_pub, c_eph_pub.data(), 32);
    std::memcpy(c_hello.id_pub, c_id_pub.data(), 32);
    std::memset(c_hello.sig, 0, 64);  // client's hello carries no signature

    {
        upix::MessageHeader hh{};
        hh.type = upix::MessageType::MSG_KEY_HELLO;
        hh.payload_length = sizeof(c_hello);
        auto wire = upix::Protocol::serialize(hh, &c_hello);
        if (!socket.send_all(wire.data(), wire.size()).has_value()) {
            return std::unexpected("KEY_HELLO send failed");
        }
    }

    // (2) Receive server KEY_HELLO with its signature.
    upix::KeyHelloMessage s_hello{};
    {
        std::vector<uint8_t> hdr_buf(upix::Protocol::HEADER_SIZE);
        if (!socket.receive_all(hdr_buf.data(), hdr_buf.size()).has_value()) {
            return std::unexpected("KEY_HELLO header recv failed");
        }
        auto parsed_hdr = upix::Protocol::parse_header(hdr_buf);
        if (!parsed_hdr || parsed_hdr->type != upix::MessageType::MSG_KEY_HELLO ||
            parsed_hdr->payload_length != sizeof(s_hello)) {
            return std::unexpected("unexpected message during handshake");
        }
        std::vector<uint8_t> payload(parsed_hdr->payload_length);
        if (!socket.receive_all(payload.data(), payload.size()).has_value()) {
            return std::unexpected("KEY_HELLO payload recv failed");
        }
        std::memcpy(&s_hello, payload.data(), sizeof(s_hello));
    }

    // (3) Build transcript c_eph||c_id||s_eph||s_id (128 bytes). Both sides
    // MUST construct this identical byte sequence.
    std::array<uint8_t, 128> transcript{};
    std::memcpy(transcript.data() + 0,  c_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 32, c_hello.id_pub,  32);
    std::memcpy(transcript.data() + 64, s_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 96, s_hello.id_pub,  32);

    // (4) MITM check: server's identity pubkey must match the one we expect.
    //     In TOFU mode (manual connect by IP+port, no prior key), we skip the
    //     equality check and instead learn the server's identity for the caller
    //     to surface as a fingerprint for user verification.
    std::array<uint8_t, 32> s_id_pub_arr{};
    std::memcpy(s_id_pub_arr.data(), s_hello.id_pub, 32);
    if (tofu_mode) {
        if (learned_peer_pub != nullptr) {
            *learned_peer_pub = s_id_pub_arr;
        }
        LOGI("TOFU: learned server identity, fingerprint=%s",
             upix::fingerprint(s_id_pub_arr).c_str());
    } else if (s_id_pub_arr != peer_identity_pubkey) {
        return std::unexpected("server identity mismatch (possible MITM)");
    }

    // (5) Verify server signature over the transcript.
    std::array<uint8_t, 64> s_sig_arr{};
    std::memcpy(s_sig_arr.data(), s_hello.sig, 64);
    if (!upix::sodium::ed25519_verify(s_id_pub_arr, s_sig_arr,
                                      transcript.data(), transcript.size())) {
        return std::unexpected("server identity signature invalid");
    }

    // (6) Derive session key and activate EncryptedSession.
    std::array<uint8_t, 32> s_eph_pub_arr{};
    std::memcpy(s_eph_pub_arr.data(), s_hello.eph_pub, 32);
    auto session_key = upix::sodium::x25519_shared(eph.private_key, s_eph_pub_arr);

    upix::EncryptedSession session;
    session.activate(session_key);

    // (7) Sign the same transcript with our identity, send AUTH_PROOF (encrypted).
    auto c_sig = local_identity.sign(transcript.data(), transcript.size());
    upix::AuthProofMessage proof{};
    std::memcpy(proof.sig, c_sig.data(), 64);
    {
        upix::MessageHeader ph{};
        ph.type = upix::MessageType::MSG_AUTH_PROOF;
        ph.payload_length = sizeof(proof);
        auto pwire = session.seal(ph, &proof);
        if (!socket.send_all(pwire.data(), pwire.size()).has_value()) {
            return std::unexpected("AUTH_PROOF send failed");
        }
    }

    // (8) Receive AUTH_RESPONSE (encrypted).
    {
        std::vector<uint8_t> hdr_buf(upix::Protocol::HEADER_SIZE);
        if (!socket.receive_all(hdr_buf.data(), hdr_buf.size()).has_value()) {
            return std::unexpected("AUTH_RESPONSE header recv failed");
        }
        auto opened = finish_encrypted_frame(socket, session, hdr_buf, "AUTH_RESPONSE");
        if (!opened) {
            return std::unexpected(std::move(opened.error()));
        }
        auto& [resp_hdr, resp_payload] = *opened;
        if (resp_hdr.type != upix::MessageType::MSG_AUTH_RESPONSE ||
            resp_payload.size() < sizeof(upix::AuthResponse)) {
            return std::unexpected("authentication rejected by server");
        }
        const auto* auth_resp =
            reinterpret_cast<const upix::AuthResponse*>(resp_payload.data());
        if (auth_resp->authenticated == 0) {
            return std::unexpected("authentication rejected by server");
        }
    }

    return session;
}

auto perform_connect_request(
    upix::TCPSocket& socket,
    upix::EncryptedSession& session,
    const std::string& device_name,
    const std::string& own_fingerprint
) -> upix::expected<void, std::string> {
    g_peer_avif_decode.store(false);
    g_peer_avif_encode.store(false);
    g_peer_pipeline_depth.store(0);

    // (1) Construct ClientConnectRequest: device name + own fingerprint.
    upix::ClientConnectRequest req{};
    std::memset(req.device_name, 0, sizeof(req.device_name));
    std::strncpy(req.device_name, device_name.c_str(), sizeof(req.device_name) - 1);
    std::memset(req.fingerprint, 0, sizeof(req.fingerprint));
    std::strncpy(req.fingerprint, own_fingerprint.c_str(), sizeof(req.fingerprint) - 1);

    upix::MessageHeader req_hdr{};
    req_hdr.type = upix::MessageType::MSG_CLIENT_CONNECT_REQUEST;
    req_hdr.payload_length = sizeof(req);
    auto req_wire = session.seal(req_hdr, &req);
    if (!socket.send_all(req_wire.data(), req_wire.size()).has_value()) {
        return std::unexpected("CONNECT_REQUEST send failed");
    }

    // (2) Receive and decrypt CONNECT_RESPONSE.
    std::vector<uint8_t> hdr_buf(upix::Protocol::HEADER_SIZE);
    if (!socket.receive_all(hdr_buf.data(), hdr_buf.size()).has_value()) {
        return std::unexpected("CONNECT_RESPONSE header recv failed");
    }
    auto opened = finish_encrypted_frame(socket, session, hdr_buf, "CONNECT_RESPONSE");
    if (!opened) {
        return std::unexpected(std::move(opened.error()));
    }
    auto& [resp_hdr, resp_payload] = *opened;
    // ClientConnectResponse only ever grows at the tail: accept anything from
    // the 4-byte legacy floor (approved/trusted/avif_*) upward. Older PCs
    // without pipeline_depth simply report depth 0 (= serial submits).
    constexpr size_t kLegacyConnectResponseSize = 4;
    if (resp_hdr.type != upix::MessageType::MSG_CLIENT_CONNECT_RESPONSE ||
        resp_payload.size() < kLegacyConnectResponseSize) {
        return std::unexpected("unexpected response during pairing");
    }
    const auto* resp =
        reinterpret_cast<const upix::ClientConnectResponse*>(resp_payload.data());
    if (resp->approved == 0) {
        return std::unexpected("PC denied the connection");
    }
    g_peer_avif_decode.store(resp->avif_decode != 0);
    g_peer_avif_encode.store(resp->avif_encode != 0);
    if (resp_payload.size() >= sizeof(upix::ClientConnectResponse)) {
        g_peer_pipeline_depth.store(static_cast<int>(resp->pipeline_depth));
    }
    return {};
}

auto recv_encrypted_frame(
    upix::TCPSocket& socket,
    upix::EncryptedSession& session
) -> upix::expected<DecryptedFrame, std::string> {
    std::vector<uint8_t> hdr_buf(upix::Protocol::HEADER_SIZE);
    if (!socket.receive_all(hdr_buf.data(), hdr_buf.size()).has_value()) {
        return std::unexpected("response header receive failed");
    }
    return finish_encrypted_frame(socket, session, hdr_buf, "response");
}

auto recv_encrypted_frame_poll(
    upix::TCPSocket& socket,
    upix::EncryptedSession& session,
    int poll_ms
) -> upix::expected<std::optional<DecryptedFrame>, std::string> {
    socket.set_recv_timeout(poll_ms);
    std::vector<uint8_t> hdr_buf(upix::Protocol::HEADER_SIZE);
    size_t got = 0;
    while (got < upix::Protocol::HEADER_SIZE) {
        auto chunk = socket.receive(hdr_buf.data() + got,
                                    upix::Protocol::HEADER_SIZE - got);
        if (!chunk.has_value()) {
            const int code = chunk.error().code;
            if (got == 0 && (code == EAGAIN || code == EWOULDBLOCK)) {
                return std::optional<DecryptedFrame>{std::nullopt};
            }
            return std::unexpected("response header receive failed");
        }
        got += chunk.value();
        if (got > 0) {
            // Bytes are in: finish this frame patiently, not on the poll clock.
            socket.set_recv_timeout(IO_TIMEOUT_MS);
        }
    }
    auto frame = finish_encrypted_frame(socket, session, hdr_buf, "response");
    if (!frame) {
        return std::unexpected(std::move(frame.error()));
    }
    return std::optional<DecryptedFrame>{std::move(*frame)};
}

auto open_paired_link(
    const std::string& host,
    uint16_t port,
    const std::array<uint8_t, 32>& peer_pk
) -> upix::expected<PairedLink, std::string> {
    auto identity = identity_snapshot();
    if (!identity) {
        return std::unexpected("identity not loaded; call loadIdentity first");
    }

    PairedLink link;
    if (!link.socket.connect_with_timeout(host, port, CONNECT_TIMEOUT_MS)) {
        return std::unexpected(
            std::format("connect failed (timeout or unreachable): {}:{}", host, port));
    }
    link.socket.set_timeout(IO_TIMEOUT_MS);

    auto session = run_client_handshake(link.socket, peer_pk, *identity);
    if (!session) {
        return std::unexpected(std::format("handshake failed: {}", session.error()));
    }

    const std::string own_fp = upix::fingerprint(identity->public_key());
    if (auto connect_res = perform_connect_request(
            link.socket, *session, "Upix-Android", own_fp); !connect_res) {
        return std::unexpected(std::format("pairing failed: {}", connect_res.error()));
    }

    link.session = std::move(*session);
    return link;
}

auto send_sealed(
    PairedLink& link,
    upix::MessageType type,
    const void* payload,
    size_t len
) -> upix::expected<void, std::string> {
    upix::MessageHeader header{};
    header.type = type;
    header.payload_length = static_cast<uint32_t>(len);
    try {
        auto wire = link.session.seal(header, payload);
        if (!link.socket.send_all(wire.data(), wire.size()).has_value()) {
            return std::unexpected("frame send failed");
        }
        return {};
    } catch (const std::exception& e) {
        return std::unexpected(std::format("frame seal failed: {}", e.what()));
    }
}

auto resolve_endpoint_params(
    JNIEnv* env,
    jstring host,
    jint port,
    jstring peer_pubkey_b64
) -> upix::expected<EndpointParams, std::string> {
    if (host == nullptr) {
        return std::unexpected("model library op: host is null");
    }
    if (port <= 0 || port > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected("model library op: port is invalid");
    }
    auto host_str = read_jstring(env, host);
    if (!host_str) {
        return std::unexpected("model library op: failed to read host string");
    }

    EndpointParams params;
    params.host = std::move(*host_str);
    params.port = static_cast<uint16_t>(port);

    std::string peer_b64;
    if (peer_pubkey_b64 != nullptr) {
        if (auto parsed = read_jstring(env, peer_pubkey_b64)) {
            peer_b64 = std::move(*parsed);
        }
    }
    auto pk_bytes = upix::base64_decode(peer_b64);
    if (!pk_bytes || pk_bytes->size() != 32) {
        return std::unexpected("model library op: invalid peer pubkey (expected 32-byte base64)");
    }
    std::memcpy(params.peer_pk.data(), pk_bytes->data(), 32);
    return params;
}

}  // namespace upix::jni
