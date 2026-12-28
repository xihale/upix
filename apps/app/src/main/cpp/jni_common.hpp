#pragma once

// Shared JNI bridge infrastructure: error slot, identity state, peer capability
// flags, encoder option normalization, and encrypted handshake/pairing/frame I/O.

#include <android/log.h>
#include <jni.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/distributed/crypto_session.hpp"
#include "core/distributed/identity.hpp"
#include "protocol.hpp"
#include "utils/encoder_options.hpp"
#include <expected>
#include "utils/network.hpp"

#define LOG_TAG "Upix"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace upix::jni {

// Security fix: Maximum allowed payload size (100 MB) to prevent malicious
// servers from causing excessive memory allocation via crafted payload_length values.
inline constexpr uint32_t MAX_PAYLOAD_LENGTH = 100 * 1024 * 1024;

// Hard cap on the assembled distributed result (512 MB). expected_total is
// declared by the server; without a bound a malicious peer could promise an
// unbounded MSG_CLIENT_DATA stream and grow result_payload without limit.
inline constexpr size_t MAX_TOTAL_RESULT_BYTES = 512 * 1024 * 1024;

// Bounded connect and I/O timeouts for all JNI network paths. The I/O timeout
// is per send/recv call (SO_RCVTIMEO/SO_SNDTIMEO semantics), so an active
// transfer keeps renewing it; only a fully stalled peer trips it.
inline constexpr int CONNECT_TIMEOUT_MS = 10 * 1000;
inline constexpr int IO_TIMEOUT_MS = 60 * 1000;

void set_jni_last_error(const std::string& error_message);
auto get_jni_last_error() -> std::string;

// Peer capabilities learned from the most recent CONNECT_RESPONSE
// (perform_connect_request). Cleared whenever a pairing attempt starts,
// so a stale PC's flags never outlive its connection attempt.
extern std::atomic<bool> g_peer_avif_decode;
extern std::atomic<bool> g_peer_avif_encode;
// Submit-ahead depth the PC advertised (CONNECT_RESPONSE.pipeline_depth;
// 0 = old PC without the field). The phone may keep at most this many tasks
// submitted-but-unreceived: upload task N+1 while task N still computes.
extern std::atomic<int> g_peer_pipeline_depth;
// Custom output sizing capability advertised by CONNECT_RESPONSE.custom_sizing.
// false = legacy PC expecting kLegacyClientTaskSubmitSize (140 bytes).
extern std::atomic<bool> g_peer_custom_sizing;

auto identity_snapshot() -> std::shared_ptr<const upix::IdentityKey>;
void set_identity(std::shared_ptr<const upix::IdentityKey> identity);

// Normalizes/clamps direct JNI encoder parameters into upix::EncoderOptions
// using the same bounds as ProcessingConfig::validate().
auto build_encoder_options(
    jint png_level,
    jint jpeg_subsampling,
    jint webp_method,
    jboolean webp_lossless,
    jint avif_speed,
    jint avif_subsampling,
    jint avif_threads
) -> upix::EncoderOptions;

// Reads a non-null Java string. Returns an error message if `value` is null
// or GetStringUTFChars fails.
auto read_jstring(JNIEnv* env, jstring value) -> std::expected<std::string, std::string>;

/// RAII pin guard for JNI jbyteArray read-only access (always releases with JNI_ABORT).
class ScopedByteArrayElements {
public:
    ScopedByteArrayElements(JNIEnv* env, jbyteArray array) noexcept
        : env_(env), array_(array), ptr_(env && array ? env->GetByteArrayElements(array, nullptr) : nullptr) {}

    ~ScopedByteArrayElements() { release(); }

    ScopedByteArrayElements(const ScopedByteArrayElements&) = delete;
    ScopedByteArrayElements& operator=(const ScopedByteArrayElements&) = delete;

    const uint8_t* data() const noexcept { return reinterpret_cast<const uint8_t*>(ptr_); }

    void release() noexcept {
        if (ptr_ != nullptr) {
            env_->ReleaseByteArrayElements(array_, ptr_, JNI_ABORT);
            ptr_ = nullptr;
        }
    }

private:
    JNIEnv* env_;
    jbyteArray array_;
    jbyte* ptr_;
};

using DecryptedFrame = std::pair<upix::MessageHeader, std::vector<uint8_t>>;

// Client side of the 3-message ECDH+signature handshake. Mirrors
// Coordinator::run_handshake() byte-for-byte. On success returns an activated
// EncryptedSession.
auto run_client_handshake(upix::TCPSocket& socket, const std::array<uint8_t, 32>& peer_identity_pubkey,
                          const upix::IdentityKey& local_identity, bool tofu_mode = false,
                          std::array<uint8_t, 32>* learned_peer_pub = nullptr)
    -> std::expected<upix::EncryptedSession, std::string>;

// Pairing handshake after ECDH: sends CONNECT_REQUEST and validates
// CONNECT_RESPONSE, updating peer capability atomics on approval.
auto perform_connect_request(upix::TCPSocket& socket, upix::EncryptedSession& session, const std::string& device_name,
                             const std::string& own_fingerprint) -> std::expected<void, std::string>;

// Reads + decrypts one sealed frame from the server.
auto recv_encrypted_frame(upix::TCPSocket& socket,
                          upix::EncryptedSession& session) -> std::expected<DecryptedFrame, std::string>;

struct PairedLink {
    upix::TCPSocket socket;
    upix::EncryptedSession session;
};

// Opens a one-shot paired connection (TCP connect -> ECDH -> CONNECT_REQUEST).
auto open_paired_link(const std::string& host, uint16_t port,
                      const std::array<uint8_t, 32>& peer_pk) -> std::expected<PairedLink, std::string>;

auto send_sealed(PairedLink& link, upix::MessageType type, const void* payload,
                 size_t len) -> std::expected<void, std::string>;

struct EndpointParams {
    std::string host;
    uint16_t port = 0;
    std::array<uint8_t, 32> peer_pk{};
};

// Parses host/port/base64-pubkey params shared by model-library JNI calls.
auto resolve_endpoint_params(JNIEnv* env, jstring host, jint port,
                             jstring peer_pubkey_b64) -> std::expected<EndpointParams, std::string>;

}  // namespace upix::jni
