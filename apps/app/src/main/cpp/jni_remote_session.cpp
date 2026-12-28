#include "jni_common.hpp"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <expected>

#include "core/config.hpp"
#include "utils/crypto_sodium.hpp"

using namespace upix;
using namespace upix::jni;

namespace {

// ── Persistent distributed session (phone → PC) ─────────────────────────────
// One ECDH handshake + pairing per batch; every image then travels over the
// same TCP connection (the PC coordinator serves repeated CLIENT_SUBMITs in a
// session loop). Splitting send/receive lets the caller upload image N+1
// while the PC still processes N, and persist output N in between.

struct DistributedSession {
    upix::TCPSocket socket;
    std::optional<upix::EncryptedSession> session;
    // Cross-thread task cancel. cancel_requested is set from ANY thread
    // (nativeCancelDistributedTask, e.g. the main thread when the user hits
    // cancel), which then signals cancel_wake_fd (eventfd) to immediately wake
    // the receive thread out of TCPSocket::wait_readable(). The receive thread
    // then sends the MSG_TASK_CANCEL frame itself and keeps draining until the
    // PC's terminal "canceled" response (or CANCEL_DRAIN_TIMEOUT_MS).
    std::atomic<bool> cancel_requested{false};
    // Set once the CANCEL frame went out for the current task; the loop then
    // keeps draining until the PC's terminal "canceled" response (or a
    // bounded deadline).
    std::atomic<bool> cancel_sent{false};
    int cancel_wake_fd = -1;

    DistributedSession() = default;
    ~DistributedSession() {
        if (cancel_wake_fd >= 0) {
            ::close(cancel_wake_fd);
            cancel_wake_fd = -1;
        }
    }
    DistributedSession(const DistributedSession&) = delete;
    DistributedSession& operator=(const DistributedSession&) = delete;
};

// After MSG_TASK_CANCEL was sent, keep waiting this long for the terminal
// "canceled" response: the PC aborts at the next tile boundary, which for
// huge tiles / contended GPUs can be several seconds, but never minutes.
constexpr int CANCEL_DRAIN_TIMEOUT_MS = 90 * 1000;

void drain_eventfd(int fd) {
    if (fd < 0) {
        return;
    }
    uint64_t val = 0;
    for (;;) {
        const ssize_t n = ::read(fd, &val, sizeof(val));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

// Sealed submit payload = ClientTaskSubmit struct + input + 24B nonce + 16B
// MAC on top of the raw file bytes; the PC rejects frames whose payload
// exceeds MAX_NETWORK_PAYLOAD. Keep the input under the wire budget so a
// near-100MB image cannot slip past this side and die as a silent server
// disconnect (the old one-shot path admitted it and then failed opaquely).
constexpr size_t MAX_SUBMIT_INPUT_BYTES =
    static_cast<size_t>(upix::MAX_NETWORK_PAYLOAD) - sizeof(upix::ClientTaskSubmit) - 64;

// Seal + send one CLIENT_SUBMIT. Two formats (see ClientTaskSubmit in
// protocol.hpp): inputs ≤ SINGLE_FRAME_SUBMIT_BYTES ride the legacy
// struct+bytes single frame (one RTT, no chunk overhead); larger inputs are
// sent as a struct-only frame followed by ≤8MB MSG_CLIENT_DATA chunks. The
// chunked path never materializes a whole plaintext or whole wire copy of
// the input — peak extra memory is one chunk (~8MB wire) instead of ~2x
// input size. `allow_chunked` = false forces the legacy format (the
// version-fallback resend against an old PC that rejected a chunked submit).
constexpr size_t SINGLE_FRAME_SUBMIT_BYTES = 4u * 1024u * 1024u;

auto send_distributed_submit(upix::TCPSocket& socket, upix::EncryptedSession& session, const std::string& model_name,
                             int tile_size, int tile_overlap, const std::string& input_format,
                             const uint8_t* input_data, size_t input_len, const std::string& output_format,
                             int output_quality, const upix::EncoderOptions& encoder_opts, double output_scale,
                             int output_width, int output_height, const std::string& resize_filter,
                             bool peer_supports_custom_sizing, bool allow_chunked) -> std::expected<void, std::string> {
    if (input_len == 0 || input_len > MAX_SUBMIT_INPUT_BYTES) {
        return std::unexpected("Distributed processing input size is invalid");
    }
    upix::ClientTaskSubmit submit_request{};
    std::strncpy(submit_request.model_name, model_name.c_str(),
                 sizeof(submit_request.model_name) - 1);
    std::strncpy(submit_request.input_format, input_format.c_str(),
                 sizeof(submit_request.input_format) - 1);
    std::strncpy(submit_request.output_format, output_format.c_str(),
                 sizeof(submit_request.output_format) - 1);
    // tile_size 0 = remote auto (PC-side TileSizeOptimizer); every explicit
    // size is still clamped to the 16px protocol minimum.
    submit_request.tile_size = static_cast<uint32_t>(
        tile_size == 0 ? 0 : std::max(tile_size, 16));
    submit_request.tile_overlap = static_cast<uint32_t>(std::max(tile_overlap, 0));
    submit_request.output_quality = static_cast<uint32_t>(std::clamp(output_quality, 1, 100));
    submit_request.encoder = to_wire(encoder_opts);
    submit_request.input_data_length = static_cast<uint32_t>(input_len);
    if (peer_supports_custom_sizing) {
        submit_request.output_scale = static_cast<float>(
            std::clamp(output_scale, 0.0, upix::kOutputScaleMax));
        submit_request.output_width = static_cast<uint32_t>(
            std::clamp(output_width, 0, upix::kOutputDimMax));
        submit_request.output_height = static_cast<uint32_t>(
            std::clamp(output_height, 0, upix::kOutputDimMax));
        submit_request.resize_filter = upix::to_wire_resize_filter(resize_filter);
    }

    // Legacy PCs without CONNECT_RESPONSE.custom_sizing validate exact 140-byte
    // ClientTaskSubmit framing; send only the legacy prefix to keep native-scale
    // offload working seamlessly.
    const size_t submit_struct_size = peer_supports_custom_sizing
        ? sizeof(submit_request)
        : upix::kLegacyClientTaskSubmitSize;

    const bool chunked = allow_chunked && input_len > SINGLE_FRAME_SUBMIT_BYTES;
    if (!chunked) {
        std::vector<uint8_t> plaintext(submit_struct_size + input_len);
        std::memcpy(plaintext.data(), &submit_request, submit_struct_size);
        std::memcpy(plaintext.data() + submit_struct_size, input_data, input_len);

        upix::MessageHeader submit_header{};
        submit_header.type = upix::MessageType::MSG_CLIENT_SUBMIT;
        submit_header.payload_length = static_cast<uint32_t>(plaintext.size());
        auto submit_wire = session.seal(submit_header, plaintext.data());
        if (!socket.send_all(submit_wire.data(), submit_wire.size()).has_value()) {
            return std::unexpected("Distributed submit send failed");
        }
        return {};
    }

    // Chunked: struct-only frame, then ≤8MB DATA chunks sealed one at a
    // time. input_data stays the caller's buffer; only the current chunk's
    // wire copy exists at any moment.
    {
        upix::MessageHeader submit_header{};
        submit_header.type = upix::MessageType::MSG_CLIENT_SUBMIT;
        submit_header.payload_length = static_cast<uint32_t>(submit_struct_size);
        auto submit_wire = session.seal(submit_header, &submit_request);
        if (!socket.send_all(submit_wire.data(), submit_wire.size()).has_value()) {
            return std::unexpected("Distributed submit send failed");
        }
    }
    size_t offset = 0;
    while (offset < input_len) {
        const size_t n = std::min<size_t>(
            upix::CLIENT_DATA_CHUNK_BYTES, input_len - offset);
        upix::MessageHeader chunk_header{};
        chunk_header.type = upix::MessageType::MSG_CLIENT_DATA;
        chunk_header.payload_length = static_cast<uint32_t>(n);
        auto chunk_wire = session.seal(chunk_header, input_data + offset);
        if (!socket.send_all(chunk_wire.data(), chunk_wire.size()).has_value()) {
            return std::unexpected("Distributed submit chunk send failed");
        }
        offset += n;
    }
    return {};
}

struct DistributedResultBuffer {
    std::vector<uint8_t> buffer;
    size_t payload_offset = 0;
    size_t payload_size = 0;

    const uint8_t* payload_data() const noexcept { return buffer.data() + payload_offset; }
};

// Drain MSG_TASK_PROGRESS frames (each forwarded to progress_cb) until the
// terminal MSG_CLIENT_RESPONSE (+ MSG_CLIENT_DATA continuations) assembles
// the full encoded result. Blocks in TCPSocket::wait_readable() on the socket
// and cancel_wake_fd (eventfd) with zero periodic wakeups: a cross-thread
// nativeCancelDistributedTask wakes poll() immediately so this thread sends
// MSG_TASK_CANCEL itself and keeps draining until the PC's terminal "canceled"
// response or CANCEL_DRAIN_TIMEOUT_MS. Returns the assembled response buffer
// with the payload offset/size past ClientTaskResponse (avoiding an in-place
// memmove), or an error string. Cancel-related failures report
// "Distributed task canceled..." so the Kotlin layer can distinguish them
// from both task errors and PC-gone.
auto receive_distributed_result(DistributedSession& session_state,
                                const std::function<void(uint32_t stage, uint32_t percent, uint32_t eta)>& progress_cb)
    -> std::expected<DistributedResultBuffer, std::string> {
    upix::TCPSocket& socket = session_state.socket;
    upix::EncryptedSession& session = *session_state.session;

    // New wait, new cancel state. Clearing here (instead of at submit time)
    // keeps a user cancel racing a concurrent submit-ahead upload from being
    // erased before this loop can observe it: sends no longer touch the
    // flags at all. A stale flag from an aborted batch cannot leak — cancel
    // always ends that batch with closeSession(), and a fresh session object
    // starts zeroed.
    session_state.cancel_requested.store(false, std::memory_order_release);
    session_state.cancel_sent.store(false, std::memory_order_release);
    drain_eventfd(session_state.cancel_wake_fd);

    std::vector<uint8_t> result_payload;
    size_t expected_total = 0;
    bool have_response = false;
    auto cancel_deadline = std::chrono::steady_clock::time_point::max();
    while (true) {
        // Honor a cross-thread cancel request: send the CANCEL frame from
        // THIS thread, then keep waiting for the terminal response so the
        // session is left in a clean state.
        if (session_state.cancel_requested.load(std::memory_order_acquire) &&
            !session_state.cancel_sent.exchange(true, std::memory_order_acq_rel)) {
            upix::MessageHeader cancel_hdr{};
            cancel_hdr.type = upix::MessageType::MSG_TASK_CANCEL;
            cancel_hdr.payload_length = 0;
            const uint8_t empty = 0;
            auto wire = session.seal(cancel_hdr, &empty);
            if (!socket.send_all(wire.data(), wire.size()).has_value()) {
                return std::unexpected("Distributed task canceled (connection lost)");
            }
            LOGI("Sent MSG_TASK_CANCEL; waiting for the PC to abort the task");
            cancel_deadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(CANCEL_DRAIN_TIMEOUT_MS);
        }

        const bool draining_cancel =
            session_state.cancel_sent.load(std::memory_order_acquire);
        int wait_timeout_ms = -1;
        if (draining_cancel) {
            const auto remaining_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    cancel_deadline - std::chrono::steady_clock::now()).count();
            if (remaining_ms <= 0) {
                return std::unexpected("Distributed task canceled (no response from PC)");
            }
            wait_timeout_ms = static_cast<int>(
                std::min<int64_t>(remaining_ms, std::numeric_limits<int>::max()));
        }

        const auto wait_res = socket.wait_readable(
            draining_cancel ? -1 : session_state.cancel_wake_fd,
            wait_timeout_ms);
        if (wait_res == upix::TCPSocket::WaitResult::Wakeup) {
            drain_eventfd(session_state.cancel_wake_fd);
            continue;
        }
        if (wait_res == upix::TCPSocket::WaitResult::Timeout) {
            if (std::chrono::steady_clock::now() >= cancel_deadline) {
                return std::unexpected("Distributed task canceled (no response from PC)");
            }
            continue;
        }
        if (wait_res == upix::TCPSocket::WaitResult::Error) {
            if (session_state.cancel_sent.load(std::memory_order_acquire)) {
                return std::unexpected("Distributed task canceled (connection lost)");
            }
            return std::unexpected("Distributed response wait failed");
        }

        auto frame_res = recv_encrypted_frame(socket, session);
        if (!frame_res) {
            if (session_state.cancel_sent.load(std::memory_order_acquire)) {
                // Old PC (no CANCEL support) dropped the connection, or the
                // link died right after we canceled: the user asked for a
                // cancel, not a PC failure.
                return std::unexpected("Distributed task canceled (connection lost)");
            }
            return std::unexpected(std::format("Distributed {}", frame_res.error()));
        }
        auto& frame = *frame_res;
        if (frame.first.type == upix::MessageType::MSG_TASK_PROGRESS &&
            frame.second.size() >= sizeof(upix::TaskProgress)) {
            upix::TaskProgress prog{};
            std::memcpy(&prog, frame.second.data(), sizeof(prog));
            if (progress_cb) {
                progress_cb(prog.stage, prog.percent, prog.eta_seconds);
            } else if (prog.stage == 0) {
                LOGI("PC progress: %u%%, ETA %us", prog.percent, prog.eta_seconds);
            }
            continue;  // progress update; drain and wait for the result
        }
        if (frame.first.type == upix::MessageType::MSG_CLIENT_DATA) {
            if (!have_response) {
                return std::unexpected("Distributed result data arrived before the response header");
            }
            // One reserve per result: the total is declared by the response
            // header, so growing chunk-by-chunk with reallocation is waste.
            if (expected_total > result_payload.capacity()) {
                result_payload.reserve(expected_total);
            }
            result_payload.insert(result_payload.end(),
                                  frame.second.begin(), frame.second.end());
            if (result_payload.size() > MAX_TOTAL_RESULT_BYTES) {
                return std::unexpected("Distributed result exceeds the total size limit");
            }
            if (result_payload.size() >= expected_total) {
                break;
            }
            continue;
        }
        if (frame.first.type != upix::MessageType::MSG_CLIENT_RESPONSE) {
            return std::unexpected("Distributed response frame type is invalid");
        }
        have_response = true;
        result_payload = std::move(frame.second);
        if (result_payload.size() < sizeof(upix::ClientTaskResponse)) {
            return std::unexpected("Distributed response payload is truncated");
        }
        const auto* hdr = reinterpret_cast<const upix::ClientTaskResponse*>(
            result_payload.data());
        expected_total = sizeof(upix::ClientTaskResponse) + hdr->result_data_length;
        if (expected_total > MAX_TOTAL_RESULT_BYTES) {
            return std::unexpected("Distributed result exceeds the total size limit");
        }
        if (result_payload.size() >= expected_total) {
            break;  // single-frame result (the common case)
        }
    }
    const auto* task_response = reinterpret_cast<const upix::ClientTaskResponse*>(
        result_payload.data());
    if (task_response->success == 0) {
        return std::unexpected(std::format(
            "Distributed task failed: {}",
            static_cast<const char*>(task_response->error_message)));
    }
    // result_data_length is only trusted as a byte count to wait for; the
    // truncation check validates it against bytes actually received, so no
    // allocation ever happens from a claimed length.
    const size_t resp_hdr_size = sizeof(upix::ClientTaskResponse);
    const size_t payload_size = task_response->result_data_length;
    if (payload_size > result_payload.size() - resp_hdr_size) {
        return std::unexpected("Distributed result payload truncated");
    }
    if (payload_size > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
        return std::unexpected("Distributed result is too large for a Java byte array");
    }
    return DistributedResultBuffer{
        .buffer = std::move(result_payload),
        .payload_offset = resp_hdr_size,
        .payload_size = payload_size,
    };
}

}  // namespace

extern "C" {

// Open a persistent encrypted session to the PC: TCP connect + ECDH+Ed25519
// handshake + CONNECT_REQUEST/RESPONSE pairing, once per batch. Returns an
// opaque handle (0 on failure; details via nativeGetLastError).
JNIEXPORT jlong JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeOpenDistributedSession(
    JNIEnv* env,
    jobject thiz,
    jstring host,
    jint port,
    jstring peer_pubkey_b64
) {
    (void)thiz;
    try {
        if (host == nullptr || peer_pubkey_b64 == nullptr ||
            port <= 0 || port > std::numeric_limits<uint16_t>::max()) {
            set_jni_last_error("Distributed session parameters are invalid");
            return 0;
        }

        auto host_str = read_jstring(env, host);
        auto peer_pubkey_b64_str = read_jstring(env, peer_pubkey_b64);
        if (!host_str || !peer_pubkey_b64_str) {
            set_jni_last_error("Failed to read distributed session strings from Java");
            return 0;
        }

        auto peer_pk_bytes = upix::base64_decode(*peer_pubkey_b64_str);
        if (!peer_pk_bytes || peer_pk_bytes->size() != 32) {
            set_jni_last_error("invalid peer identity pubkey (expected 32-byte base64)");
            return 0;
        }
        std::array<uint8_t, 32> peer_pk{};
        std::memcpy(peer_pk.data(), peer_pk_bytes->data(), 32);

        auto identity = identity_snapshot();
        if (!identity) {
            set_jni_last_error("identity not loaded; call loadIdentity first");
            return 0;
        }

        auto* session_state = new DistributedSession();
        session_state->cancel_wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (session_state->cancel_wake_fd < 0) {
            const int err = errno;
            delete session_state;
            set_jni_last_error(std::format(
                "Distributed session failed to create cancel eventfd: errno={}", err));
            return 0;
        }
        if (!session_state->socket.connect_with_timeout(
                *host_str, static_cast<uint16_t>(port), CONNECT_TIMEOUT_MS)) {
            delete session_state;
            set_jni_last_error(std::format(
                "Distributed connect failed (timeout or unreachable): {}:{}",
                *host_str, port));
            return 0;
        }
        session_state->socket.set_timeout(IO_TIMEOUT_MS);

        auto session = run_client_handshake(session_state->socket, peer_pk, *identity);
        if (!session) {
            session_state->socket.close();
            delete session_state;
            set_jni_last_error(std::format(
                "Distributed handshake failed: {}", session.error()));
            return 0;
        }

        // Pairing gate right after the handshake, mirroring the one-shot flow:
        // trusted peers auto-approve; first-time peers block on the PC's
        // interactive approval. Only after approval may submits travel.
        const std::string own_fp = upix::fingerprint(identity->public_key());
        if (auto connect_res = perform_connect_request(
                session_state->socket, *session, "Upix-Android", own_fp); !connect_res) {
            session_state->socket.close();
            delete session_state;
            set_jni_last_error(std::format(
                "Distributed pairing failed: {}", connect_res.error()));
            return 0;
        }

        session_state->session = std::move(*session);
        return reinterpret_cast<jlong>(session_state);
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeOpenDistributedSession failed: {}", exception.what()));
        return 0;
    } catch (...) {
        set_jni_last_error("nativeOpenDistributedSession failed: unknown native error");
        return 0;
    }
}

// Upload one image on an open session (seal + send CLIENT_SUBMIT; >4MB
// inputs travel as a struct frame + ≤8MB DATA chunks unless allowChunked is
// false — the legacy resend path against old PCs). Split from receive so the
// caller can push image N+1 while the PC still works on N.
// Returns false on failure (details via nativeGetLastError).
JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeSendDistributedTask(
    JNIEnv* env,
    jobject thiz,
    jlong handle,
    jstring model_name,
    jint tile_size,
    jint tile_overlap,
    jstring input_format,
    jbyteArray input_image,
    jstring output_format,
    jint output_quality,
    jint png_level,
    jint jpeg_subsampling,
    jint webp_method,
    jboolean webp_lossless,
    jint avif_speed,
    jint avif_subsampling,
    jint avif_threads,
    jdouble output_scale,
    jint output_width,
    jint output_height,
    jstring resize_filter,
    jboolean allow_chunked
) {
    (void)thiz;
    try {
        if (handle == 0 || model_name == nullptr || input_format == nullptr ||
            input_image == nullptr) {
            set_jni_last_error("Distributed task parameters are incomplete");
            return JNI_FALSE;
        }
        auto* session_state = reinterpret_cast<DistributedSession*>(handle);
        if (!session_state->session.has_value()) {
            set_jni_last_error("Distributed session is closed");
            return JNI_FALSE;
        }

        auto model_str = read_jstring(env, model_name);
        auto input_format_str = read_jstring(env, input_format);
        if (!model_str || !input_format_str) {
            set_jni_last_error("Failed to read distributed task strings from Java");
            return JNI_FALSE;
        }

        std::string output_format_str = "jpg";
        if (auto raw_out_format = read_jstring(env, output_format)) {
            output_format_str = normalize_output_format(*raw_out_format);
        }
        if (!is_supported_output_format(output_format_str)) {
            output_format_str = "jpg";
        }

        const jsize input_size = env->GetArrayLength(input_image);
        if (input_size <= 0) {
            set_jni_last_error("Distributed task input size is invalid");
            return JNI_FALSE;
        }

        // NOTE: the per-task cancel flags are deliberately NOT cleared here.
        // With submit-ahead (pipeline_depth >= 1) this send can run
        // concurrently with a blocked nativeReceiveDistributedResult; wiping
        // cancel_requested at send time raced a user cancel and could erase
        // it before the receive loop observed it. The receive side clears
        // both flags once, when a new wait begins.

        const upix::EncoderOptions encoder_opts = build_encoder_options(
            png_level,
            jpeg_subsampling,
            webp_method,
            webp_lossless,
            avif_speed,
            avif_subsampling,
            avif_threads
        );

        std::string resize_filter_str = "lanczos";
        if (resize_filter != nullptr) {
            if (auto raw_filter = read_jstring(env, resize_filter);
                raw_filter && !raw_filter->empty()) {
                resize_filter_str = *raw_filter;
            }
        }

        ScopedByteArrayElements input_bytes(env, input_image);
        if (!input_bytes.data()) {
            set_jni_last_error("Failed to access distributed task input array");
            return JNI_FALSE;
        }

        auto sent = send_distributed_submit(
            session_state->socket, *session_state->session, *model_str, tile_size, tile_overlap, *input_format_str,
            input_bytes.data(), static_cast<size_t>(input_size), output_format_str, static_cast<int>(output_quality),
            encoder_opts, static_cast<double>(output_scale), static_cast<int>(output_width),
            static_cast<int>(output_height), resize_filter_str, g_peer_custom_sizing.load(), allow_chunked == JNI_TRUE);
        if (!sent) {
            set_jni_last_error(sent.error());
            return JNI_FALSE;
        }
        return JNI_TRUE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeSendDistributedTask failed: {}", exception.what()));
        return JNI_FALSE;
    } catch (...) {
        set_jni_last_error("nativeSendDistributedTask failed: unknown native error");
        return JNI_FALSE;
    }
}

// Block until the current task's result arrives, streaming TASK_PROGRESS
// updates to `progressListener` (io.upix.nativelib.DistributedProgressListener,
// nullable). Returns the encoded output bytes, or null on failure (details
// via nativeGetLastError; an error starting with "Distributed task failed:"
// marks a PC-side task error — the session itself stays usable).
JNIEXPORT jbyteArray JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeReceiveDistributedResult(
    JNIEnv* env,
    jobject thiz,
    jlong handle,
    jobject progress_listener
) {
    (void)thiz;
    try {
        if (handle == 0) {
            set_jni_last_error("Distributed session handle is invalid");
            return nullptr;
        }
        auto* session_state = reinterpret_cast<DistributedSession*>(handle);
        if (!session_state->session.has_value()) {
            set_jni_last_error("Distributed session is closed");
            return nullptr;
        }

        std::function<void(uint32_t, uint32_t, uint32_t)> progress_cb;
        if (progress_listener != nullptr) {
            jclass listener_class = env->GetObjectClass(progress_listener);
            jmethodID on_progress = listener_class != nullptr
                ? env->GetMethodID(listener_class, "onProgress", "(III)V")
                : nullptr;
            if (on_progress != nullptr) {
                // The listener is only invoked during this call, on this
                // thread, so the local reference is safe without a global.
                progress_cb = [env, progress_listener, on_progress](
                                  uint32_t stage, uint32_t percent, uint32_t eta) {
                    env->CallVoidMethod(
                        progress_listener, on_progress,
                        static_cast<jint>(stage), static_cast<jint>(percent),
                        static_cast<jint>(eta));
                };
            }
        }

        auto result = receive_distributed_result(*session_state, progress_cb);
        if (!result) {
            set_jni_last_error(result.error());
            return nullptr;
        }
        jbyteArray encoded_array = env->NewByteArray(static_cast<jsize>(result->payload_size));
        if (encoded_array == nullptr) {
            set_jni_last_error("Distributed output allocation failed");
            return nullptr;
        }
        if (result->payload_size > 0) {
            env->SetByteArrayRegion(encoded_array, 0, static_cast<jsize>(result->payload_size),
                                    reinterpret_cast<const jbyte*>(result->payload_data()));
        }
        set_jni_last_error("");
        return encoded_array;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::format("nativeReceiveDistributedResult failed: {}", exception.what()));
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeReceiveDistributedResult failed: unknown native error");
        return nullptr;
    }
}

// Request cancellation of the task currently in flight on this session.
// Thread-safe and non-blocking: flips the per-session cancel flag and writes
// to cancel_wake_fd (eventfd) so a blocked nativeReceiveDistributedResult
// wakes immediately from poll(), sends MSG_TASK_CANCEL itself, and returns
// promptly with a "Distributed task canceled..." error once the PC's terminal
// response (or the drain deadline) arrives. No-op when no task is in flight —
// the flag and eventfd are reset by the next nativeReceiveDistributedResult.
JNIEXPORT jboolean JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeCancelDistributedTask(
    JNIEnv* env,
    jobject thiz,
    jlong handle
) {
    (void)env;
    (void)thiz;
    if (handle == 0) {
        return JNI_TRUE;  // no open session: nothing in flight
    }
    auto* session_state = reinterpret_cast<DistributedSession*>(handle);
    if (!session_state->session.has_value()) {
        return JNI_TRUE;
    }
    session_state->cancel_requested.store(true, std::memory_order_release);
    if (session_state->cancel_wake_fd >= 0) {
        const uint64_t one = 1;
        ssize_t n;
        do {
            n = ::write(session_state->cancel_wake_fd, &one, sizeof(one));
        } while (n < 0 && errno == EINTR);
    }
    return JNI_TRUE;
}

// Close + free a session handle. Safe on 0 and on already-closed handles.
JNIEXPORT void JNICALL
Java_io_upix_nativelib_NCNNEngine_nativeCloseDistributedSession(
    JNIEnv* env,
    jobject thiz,
    jlong handle
) {
    (void)env;
    (void)thiz;
    if (handle == 0) {
        return;
    }
    auto* session_state = reinterpret_cast<DistributedSession*>(handle);
    session_state->socket.close();
    delete session_state;
}

}  // extern "C"
