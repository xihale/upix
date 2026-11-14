#include "jni_common.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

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
    // cancel); the blocking receive loop polls it between frames and sends
    // the MSG_TASK_CANCEL frame ITSELF from the receiving thread. That keeps
    // the send on the socket's io owner-of-the-moment: the socket lock is
    // only held during individual receive calls (each bounded by the short
    // poll timeout), so there is always a gap for the loop's own send — a
    // naive "another thread sends while receive is blocked" design would
    // deadlock on StreamSocket's single recursive io_mutex.
    std::atomic<bool> cancel_requested{false};
    // Set once the CANCEL frame went out for the current task; the loop then
    // keeps draining until the PC's terminal "canceled" response (or a
    // bounded deadline) instead of treating poll timeouts as PC-gone.
    std::atomic<bool> cancel_sent{false};
};

// Receive-side poll cadence while a task is in flight: how often the blocked
// nativeReceiveDistributedResult re-checks cancel_requested. Also the upper
// bound for how long a cancel takes to reach the wire.
constexpr int RECEIVE_POLL_MS = 200;
// After MSG_TASK_CANCEL was sent, keep waiting this long for the terminal
// "canceled" response: the PC aborts at the next tile boundary, which for
// huge tiles / contended GPUs can be several seconds, but never minutes.
constexpr int CANCEL_DRAIN_TIMEOUT_MS = 90 * 1000;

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

auto send_distributed_submit(
    upix::TCPSocket& socket,
    upix::EncryptedSession& session,
    const std::string& model_name,
    int tile_size,
    int tile_overlap,
    const std::string& input_format,
    const uint8_t* input_data,
    size_t input_len,
    const std::string& output_format,
    int output_quality,
    const upix::EncoderOptions& encoder_opts,
    bool allow_chunked
) -> bool {
    if (input_len == 0 || input_len > MAX_SUBMIT_INPUT_BYTES) {
        set_jni_last_error("Distributed processing input size is invalid");
        return false;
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

    const bool chunked = allow_chunked && input_len > SINGLE_FRAME_SUBMIT_BYTES;
    if (!chunked) {
        std::vector<uint8_t> plaintext(sizeof(submit_request) + input_len);
        std::memcpy(plaintext.data(), &submit_request, sizeof(submit_request));
        std::memcpy(plaintext.data() + sizeof(submit_request), input_data, input_len);

        upix::MessageHeader submit_header{};
        submit_header.type = upix::MessageType::MSG_CLIENT_SUBMIT;
        submit_header.payload_length = static_cast<uint32_t>(plaintext.size());
        auto submit_wire = session.seal(submit_header, plaintext.data());
        if (!socket.send_all(submit_wire.data(), submit_wire.size()).has_value()) {
            set_jni_last_error("Distributed submit send failed");
            return false;
        }
        return true;
    }

    // Chunked: struct-only frame, then ≤8MB DATA chunks sealed one at a
    // time. input_data stays the caller's buffer; only the current chunk's
    // wire copy exists at any moment.
    {
        upix::MessageHeader submit_header{};
        submit_header.type = upix::MessageType::MSG_CLIENT_SUBMIT;
        submit_header.payload_length = static_cast<uint32_t>(sizeof(submit_request));
        auto submit_wire = session.seal(submit_header, &submit_request);
        if (!socket.send_all(submit_wire.data(), submit_wire.size()).has_value()) {
            set_jni_last_error("Distributed submit send failed");
            return false;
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
            set_jni_last_error("Distributed submit chunk send failed");
            return false;
        }
        offset += n;
    }
    return true;
}

// Drain MSG_TASK_PROGRESS frames (each forwarded to progress_cb) until the
// terminal MSG_CLIENT_RESPONSE (+ MSG_CLIENT_DATA continuations) assembles
// the full encoded result. Runs as a poll loop (RECEIVE_POLL_MS) instead of
// a blocking receive so a cross-thread nativeCancelDistributedTask is
// honored within one tick: the loop then sends MSG_TASK_CANCEL itself and
// keeps draining for the PC's "canceled" response. Returns the result bytes
// without the ClientTaskResponse header, or nullopt (thread-local error
// set). Cancel-related failures report "Distributed task canceled..." so the
// Kotlin layer can distinguish them from both task errors and PC-gone.
auto receive_distributed_result(
    DistributedSession& session_state,
    const std::function<void(uint32_t stage, uint32_t percent, uint32_t eta)>& progress_cb
) -> std::optional<std::vector<uint8_t>> {
    upix::TCPSocket& socket = session_state.socket;
    upix::EncryptedSession& session = *session_state.session;

    // New wait, new cancel state. Clearing here (instead of at submit time)
    // keeps a user cancel racing a concurrent submit-ahead upload from being
    // erased before this loop can observe it: sends no longer touch the
    // flags at all. A stale flag from an aborted batch cannot leak — cancel
    // always ends that batch with closeSession(), and a fresh session object
    // starts zeroed.
    session_state.cancel_requested.store(false);
    session_state.cancel_sent.store(false);

    // Leave the receive timeout in its normal (long) state on every exit.
    struct RecvTimeoutGuard {
        upix::TCPSocket& socket;
        ~RecvTimeoutGuard() { socket.set_recv_timeout(IO_TIMEOUT_MS); }
    } timeout_guard{socket};

    std::vector<uint8_t> result_payload;
    size_t expected_total = 0;
    bool have_response = false;
    auto cancel_deadline = std::chrono::steady_clock::time_point::max();
    while (true) {
        // Honor a cross-thread cancel request: send the CANCEL frame from
        // THIS thread (the only thread that can safely interleave a send
        // with the polled receive), then keep waiting for the terminal
        // response so the session is left in a clean state.
        if (session_state.cancel_requested.load() &&
            !session_state.cancel_sent.exchange(true)) {
            upix::MessageHeader cancel_hdr{};
            cancel_hdr.type = upix::MessageType::MSG_TASK_CANCEL;
            cancel_hdr.payload_length = 0;
            const uint8_t empty = 0;
            auto wire = session.seal(cancel_hdr, &empty);
            if (!socket.send_all(wire.data(), wire.size()).has_value()) {
                set_jni_last_error("Distributed task canceled (connection lost)");
                return std::nullopt;
            }
            LOGI("Sent MSG_TASK_CANCEL; waiting for the PC to abort the task");
            cancel_deadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(CANCEL_DRAIN_TIMEOUT_MS);
        }
        std::string frame_error;
        bool timed_out = false;
        auto frame = recv_encrypted_frame_poll(
            socket, session, RECEIVE_POLL_MS, frame_error, timed_out);
        if (!frame) {
            if (timed_out) {
                if (std::chrono::steady_clock::now() >= cancel_deadline) {
                    set_jni_last_error(
                        "Distributed task canceled (no response from PC)");
                    return std::nullopt;
                }
                continue;  // ordinary poll tick / still draining after cancel
            }
            if (session_state.cancel_sent.load()) {
                // Old PC (no CANCEL support) dropped the connection, or the
                // link died right after we canceled: the user asked for a
                // cancel, not a PC failure.
                set_jni_last_error("Distributed task canceled (connection lost)");
                return std::nullopt;
            }
            set_jni_last_error("Distributed " + frame_error);
            return std::nullopt;
        }
        if (frame->first.type == upix::MessageType::MSG_TASK_PROGRESS &&
            frame->second.size() >= sizeof(upix::TaskProgress)) {
            upix::TaskProgress prog{};
            std::memcpy(&prog, frame->second.data(), sizeof(prog));
            if (progress_cb) {
                progress_cb(prog.stage, prog.percent, prog.eta_seconds);
            } else if (prog.stage == 0) {
                LOGI("PC progress: %u%%, ETA %us", prog.percent, prog.eta_seconds);
            }
            continue;  // progress update; drain and wait for the result
        }
        if (frame->first.type == upix::MessageType::MSG_CLIENT_DATA) {
            if (!have_response) {
                set_jni_last_error("Distributed result data arrived before the response header");
                return std::nullopt;
            }
            // One reserve per result: the total is declared by the response
            // header, so growing chunk-by-chunk with reallocation is waste.
            if (expected_total > result_payload.capacity()) {
                result_payload.reserve(expected_total);
            }
            result_payload.insert(result_payload.end(),
                                  frame->second.begin(), frame->second.end());
            if (result_payload.size() > MAX_TOTAL_RESULT_BYTES) {
                set_jni_last_error("Distributed result exceeds the total size limit");
                return std::nullopt;
            }
            if (result_payload.size() >= expected_total) {
                break;
            }
            continue;
        }
        if (frame->first.type != upix::MessageType::MSG_CLIENT_RESPONSE) {
            set_jni_last_error("Distributed response frame type is invalid");
            return std::nullopt;
        }
        have_response = true;
        result_payload = std::move(frame->second);
        if (result_payload.size() < sizeof(upix::ClientTaskResponse)) {
            set_jni_last_error("Distributed response payload is truncated");
            return std::nullopt;
        }
        const auto* hdr = reinterpret_cast<const upix::ClientTaskResponse*>(
            result_payload.data());
        expected_total = sizeof(upix::ClientTaskResponse) + hdr->result_data_length;
        if (expected_total > MAX_TOTAL_RESULT_BYTES) {
            set_jni_last_error("Distributed result exceeds the total size limit");
            return std::nullopt;
        }
        if (result_payload.size() >= expected_total) {
            break;  // single-frame result (the common case)
        }
    }
    const auto* task_response = reinterpret_cast<const upix::ClientTaskResponse*>(
        result_payload.data());
    if (task_response->success == 0) {
        set_jni_last_error("Distributed task failed: " +
                           std::string(task_response->error_message));
        return std::nullopt;
    }
    // result_data_length is only trusted as a byte count to wait for; the
    // truncation check validates it against bytes actually received, so no
    // allocation ever happens from a claimed length.
    const size_t resp_hdr_size = sizeof(upix::ClientTaskResponse);
    if (resp_hdr_size + task_response->result_data_length > result_payload.size()) {
        set_jni_last_error("Distributed result payload truncated");
        return std::nullopt;
    }
    if (task_response->result_data_length > static_cast<size_t>(std::numeric_limits<jsize>::max())) {
        set_jni_last_error("Distributed result is too large for a Java byte array");
        return std::nullopt;
    }
    result_payload.erase(result_payload.begin(),
                         result_payload.begin() + static_cast<long>(resp_hdr_size));
    return result_payload;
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

        std::string host_str;
        std::string peer_pubkey_b64_str;
        if (!read_jstring(env, host, host_str) ||
            !read_jstring(env, peer_pubkey_b64, peer_pubkey_b64_str)) {
            set_jni_last_error("Failed to read distributed session strings from Java");
            return 0;
        }

        auto peer_pk_bytes = upix::base64_decode(peer_pubkey_b64_str);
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
        if (!session_state->socket.connect_with_timeout(
                host_str, static_cast<uint16_t>(port), CONNECT_TIMEOUT_MS)) {
            delete session_state;
            set_jni_last_error("Distributed connect failed (timeout or unreachable): " +
                               host_str + ":" + std::to_string(port));
            return 0;
        }
        session_state->socket.set_timeout(IO_TIMEOUT_MS);

        std::string handshake_error;
        auto session = run_client_handshake(
            session_state->socket, peer_pk, *identity, handshake_error);
        if (!session.has_value()) {
            session_state->socket.close();
            delete session_state;
            set_jni_last_error("Distributed handshake failed: " + handshake_error);
            return 0;
        }

        // Pairing gate right after the handshake, mirroring the one-shot flow:
        // trusted peers auto-approve; first-time peers block on the PC's
        // interactive approval. Only after approval may submits travel.
        const std::string own_fp = upix::fingerprint(identity->public_key());
        std::string pairing_error;
        if (!perform_connect_request(
                session_state->socket, *session, "Upix-Android", own_fp, pairing_error)) {
            session_state->socket.close();
            delete session_state;
            set_jni_last_error("Distributed pairing failed: " + pairing_error);
            return 0;
        }

        session_state->session = std::move(*session);
        return reinterpret_cast<jlong>(session_state);
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeOpenDistributedSession failed: ") + exception.what());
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

        std::string model_str;
        std::string input_format_str;
        if (!read_jstring(env, model_name, model_str) ||
            !read_jstring(env, input_format, input_format_str)) {
            set_jni_last_error("Failed to read distributed task strings from Java");
            return JNI_FALSE;
        }

        std::string output_format_str = "jpg";
        {
            std::string raw_out_format;
            if (read_jstring(env, output_format, raw_out_format)) {
                output_format_str = normalize_output_format(raw_out_format);
            }
        }
        if (!is_supported_output_format(output_format_str)) {
            output_format_str = "jpg";
        }

        const jsize input_size = env->GetArrayLength(input_image);
        if (input_size <= 0) {
            set_jni_last_error("Distributed task input size is invalid");
            return JNI_FALSE;
        }
        std::vector<uint8_t> input_bytes(static_cast<size_t>(input_size));
        env->GetByteArrayRegion(
            input_image, 0, input_size,
            reinterpret_cast<jbyte*>(input_bytes.data()));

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

        const bool sent = send_distributed_submit(
            session_state->socket,
            *session_state->session,
            model_str,
            tile_size,
            tile_overlap,
            input_format_str,
            input_bytes.data(),
            input_bytes.size(),
            output_format_str,
            static_cast<int>(output_quality),
            encoder_opts,
            allow_chunked == JNI_TRUE);
        return sent ? JNI_TRUE : JNI_FALSE;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeSendDistributedTask failed: ") + exception.what());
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
        if (!result.has_value()) {
            return nullptr;  // error already in the thread-local slot
        }
        jbyteArray encoded_array =
            env->NewByteArray(static_cast<jsize>(result->size()));
        if (encoded_array == nullptr) {
            set_jni_last_error("Distributed output allocation failed");
            return nullptr;
        }
        env->SetByteArrayRegion(
            encoded_array, 0, static_cast<jsize>(result->size()),
            reinterpret_cast<const jbyte*>(result->data()));
        set_jni_last_error("");
        return encoded_array;
    } catch (const std::exception& exception) {
        set_jni_last_error(std::string("nativeReceiveDistributedResult failed: ") + exception.what());
        return nullptr;
    } catch (...) {
        set_jni_last_error("nativeReceiveDistributedResult failed: unknown native error");
        return nullptr;
    }
}

// Request cancellation of the task currently in flight on this session.
// Thread-safe and non-blocking: it only flips the per-session cancel flag;
// the blocking nativeReceiveDistributedResult (on its IO thread) notices
// within one poll tick (RECEIVE_POLL_MS), sends MSG_TASK_CANCEL itself, and
// returns promptly with a "Distributed task canceled..." error once the PC's
// terminal response (or the drain deadline) arrives. No-op when no task is
// in flight — the flag is reset by the next nativeReceiveDistributedResult.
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
    session_state->cancel_requested.store(true);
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
