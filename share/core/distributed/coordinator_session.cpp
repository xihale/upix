#include "coordinator.hpp"
#include "coordinator_internal.hpp"
#include "core/gpu_deep_idle.hpp"
#include "utils/animated_image.hpp"
#include "utils/codec_threads.hpp"
#include "utils/image.hpp"
#include "utils/image_avif.hpp"
#include "utils/exif.hpp"
#include "utils/logger.hpp"
#include "utils/network.hpp"
#include "utils/wake_signal.hpp"
#include "utils/crypto.hpp"
#include "utils/crypto_sodium.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace upix {

// ── Session wake registration ───────────────────────────────────────────────
// The handler registers its descriptor for the whole session and clears it on
// every exit path, before `conn` (its owner) closes the descriptor: `wake` is
// declared after `conn` in handle_client, so its destructor runs first.
// stop() shutdown()s whatever is registered while holding the same
// `wake_mutex`, so a handler is either still parked in a blocking call
// (shutdown wakes it) or already deregistered (nothing is touched).
Coordinator::SessionWakeRegistration::SessionWakeRegistration(ClientThread& entry,
                                                             TCPSocket* socket)
    : entry_(entry) {
    std::lock_guard<std::mutex> lk(entry_.wake_mutex);
    entry_.session_socket = socket;
}

Coordinator::SessionWakeRegistration::~SessionWakeRegistration() {
    std::lock_guard<std::mutex> lk(entry_.wake_mutex);
    entry_.session_socket = nullptr;
}

// ── Encrypted-frame helpers (mirror Worker's) ────────────────────────────────
auto Coordinator::send_encrypted(WorkerConnection& conn, MessageType type,
                                 const void* payload, size_t len) -> bool {
    if (!conn.session.active()) return false;
    try {
        MessageHeader header{};
        header.type = type;
        header.payload_length = static_cast<uint32_t>(len);
        auto wire = conn.session.seal(header, payload);
        auto res = conn.socket->send_all(wire.data(), wire.size());
        return res.has_value();
    } catch (const std::exception&) {
        return false;
    }
}

auto Coordinator::recv_encrypted(WorkerConnection& conn)
    -> std::optional<std::pair<MessageHeader, std::vector<uint8_t>>> {
    if (!conn.session.active()) return std::nullopt;
    std::array<uint8_t, Protocol::HEADER_SIZE> hdr_buf{};
    auto hdr_recv = conn.socket->receive_all(hdr_buf.data(), hdr_buf.size());
    if (!hdr_recv.has_value()) return std::nullopt;
    auto parsed = Protocol::parse_header(hdr_buf);
    if (!parsed) return std::nullopt;
    if (parsed->payload_length > MAX_NETWORK_PAYLOAD) return std::nullopt;
    std::vector<uint8_t> wire(Protocol::HEADER_SIZE + parsed->payload_length);
    std::memcpy(wire.data(), hdr_buf.data(), Protocol::HEADER_SIZE);
    if (parsed->payload_length > 0) {
        auto pay_recv = conn.socket->receive_all(wire.data() + Protocol::HEADER_SIZE,
                                                 parsed->payload_length);
        if (!pay_recv.has_value()) return std::nullopt;
    }
    return conn.session.open(wire.data(), wire.size());
}

auto Coordinator::recv_encrypted_poll(WorkerConnection& conn, int poll_ms,
                                      std::optional<std::pair<MessageHeader, std::vector<uint8_t>>>& out)
    -> FramePoll {
    out.reset();
    if (!conn.session.active()) return FramePoll::Error;
    // Poll window for the first byte only; once any byte of the header is in,
    // the rest of the frame is read with the full session timeout (a poll
    // tick must never abandon a partially received frame while the peer is
    // merely slow — that would corrupt the stream framing).
    conn.socket->set_recv_timeout(poll_ms);
    std::array<uint8_t, Protocol::HEADER_SIZE> hdr_buf{};
    size_t got = 0;
    while (got < Protocol::HEADER_SIZE) {
        // Single-shot receive() per call: the io lock is taken and released
        // around each call, so the task worker's sends interleave cleanly.
        auto chunk = conn.socket->receive(hdr_buf.data() + got,
                                          Protocol::HEADER_SIZE - got);
        if (!chunk.has_value()) {
            const int code = chunk.error().code;
            // Windows SO_RCVTIMEO maps WSAETIMEDOUT -> ETIMEDOUT.
            if (got == 0 && (code == EAGAIN || code == EWOULDBLOCK || code == ETIMEDOUT)) {
                return FramePoll::Timeout;
            }
            return FramePoll::Error;
        }
        got += chunk.value();
        if (got > 0) {
            conn.socket->set_recv_timeout(detail::SESSION_FRAME_TIMEOUT_MS);
        }
    }
    auto parsed = Protocol::parse_header(hdr_buf);
    if (!parsed || parsed->payload_length > MAX_NETWORK_PAYLOAD) {
        return FramePoll::Error;
    }
    std::vector<uint8_t> wire(Protocol::HEADER_SIZE + parsed->payload_length);
    std::memcpy(wire.data(), hdr_buf.data(), Protocol::HEADER_SIZE);
    if (parsed->payload_length > 0) {
        auto pay_recv = conn.socket->receive_all(wire.data() + Protocol::HEADER_SIZE,
                                                 parsed->payload_length);
        if (!pay_recv.has_value()) return FramePoll::Error;
    }
    auto opened = conn.session.open(wire.data(), wire.size());
    if (!opened) return FramePoll::Error;
    out = std::move(opened);
    return FramePoll::Frame;
}

// Server side of the ECDH+signature handshake. `first_hdr_buf` already holds
// the 14 plaintext bytes of the client's KEY_HELLO header (peeked by the
// caller); `first_parsed` is the parsed header. Reads the client KEY_HELLO
// payload, generates the server eph keypair, signs the transcript, sends the
// server KEY_HELLO, derives & activates the session key, reads the (encrypted)
// AUTH_PROOF, verifies the client signature, consults the TrustStore, and
// sends the (encrypted) AUTH_RESPONSE. Returns true on success.
bool Coordinator::run_handshake(WorkerConnection& conn) {
    if (!identity_) {
        LOG_ERROR("Coordinator", "run_handshake: no identity configured");
        return false;
    }

    // (1) Generate server eph keypair + read client KEY_HELLO.
    auto eph = sodium::x25519_keygen();
    const auto s_eph_pub = eph.public_key;
    const auto s_id_pub = identity_->public_key();

    KeyHelloMessage c_hello{};
    {
        std::vector<uint8_t> payload(sizeof(c_hello));
        auto recv = conn.socket->receive_all(payload.data(), payload.size());
        if (!recv.has_value()) {
            LOG_WARNING("Coordinator", "Handshake aborted: client KEY_HELLO payload missing");
            return false;
        }
        std::memcpy(&c_hello, payload.data(), sizeof(c_hello));
    }

    // (2) Build transcript c_eph||c_id||s_eph||s_id (128 bytes).
    std::array<uint8_t, 128> transcript{};
    std::memcpy(transcript.data() + 0,  c_hello.eph_pub, 32);
    std::memcpy(transcript.data() + 32, c_hello.id_pub,  32);
    std::memcpy(transcript.data() + 64, s_eph_pub.data(), 32);
    std::memcpy(transcript.data() + 96, s_id_pub.data(),  32);

    // (3) Sign transcript, send server KEY_HELLO (plaintext).
    KeyHelloMessage s_hello{};
    std::memcpy(s_hello.eph_pub, s_eph_pub.data(), 32);
    std::memcpy(s_hello.id_pub,  s_id_pub.data(),  32);
    auto s_sig = identity_->sign(transcript.data(), transcript.size());
    std::memcpy(s_hello.sig, s_sig.data(), 64);
    {
        MessageHeader hh{};
        hh.type = MessageType::MSG_KEY_HELLO;
        hh.payload_length = sizeof(s_hello);
        auto wire = Protocol::serialize(hh, &s_hello);
        auto send_res = conn.socket->send_all(wire.data(), wire.size());
        if (!send_res.has_value()) {
            LOG_WARNING("Coordinator", "Handshake aborted: failed to send server KEY_HELLO");
            return false;
        }
    }

    // (4) Derive session key + activate. From here on everything is encrypted.
    std::array<uint8_t, 32> c_eph_pub_arr{};
    std::memcpy(c_eph_pub_arr.data(), c_hello.eph_pub, 32);
    auto session_key = sodium::x25519_shared(eph.private_key, c_eph_pub_arr);
    conn.session.activate(session_key);

    // (5) Receive AUTH_PROOF (encrypted) + verify client signature.
    auto proof_frame = recv_encrypted(conn);
    if (!proof_frame) {
        LOG_WARNING("Coordinator", "Handshake aborted: no AUTH_PROOF / MAC failed");
        return false;
    }
    auto& [proof_hdr, proof_payload] = *proof_frame;
    if (proof_hdr.type != MessageType::MSG_AUTH_PROOF ||
        proof_payload.size() < sizeof(AuthProofMessage)) {
        LOG_WARNING("Coordinator", "Handshake aborted: malformed AUTH_PROOF");
        return false;
    }
    const auto* proof = reinterpret_cast<const AuthProofMessage*>(proof_payload.data());

    std::array<uint8_t, 32> c_id_pub_arr{};
    std::memcpy(c_id_pub_arr.data(), c_hello.id_pub, 32);
    std::array<uint8_t, 64> c_sig_arr{};
    std::memcpy(c_sig_arr.data(), proof->sig, 64);
    if (!sodium::ed25519_verify(c_id_pub_arr, c_sig_arr,
                                transcript.data(), transcript.size())) {
        LOG_WARNING("Coordinator", "Handshake aborted: client signature verification failed");
        // Still reply so the worker doesn't block, but mark unauthenticated.
        AuthResponse resp{};
        resp.authenticated = 0;
        resp.trusted = 0;
        resp.device_id[0] = '\0';
        (void)send_encrypted(conn, MessageType::MSG_AUTH_RESPONSE, &resp, sizeof(resp));
        return false;
    }

    conn.peer_id_pub = c_id_pub_arr;
    // Authentication proves key ownership; only affirmative pairing approval
    // may add this identity to the TrustStore.
    bool was_known = false;
    {
        std::lock_guard<std::mutex> lock(trust_store_mtx_);
        was_known = trust_store_ && trust_store_->contains(c_id_pub_arr);
    }
    conn.peer_trusted = was_known;

    // (6) Send AUTH_RESPONSE (encrypted).
    AuthResponse resp{};
    resp.authenticated = 1;
    std::strncpy(resp.device_id, conn.device_id.c_str(), sizeof(resp.device_id) - 1);
    resp.device_id[sizeof(resp.device_id) - 1] = '\0';
    resp.trusted = was_known ? 1 : 0;  // trust requires prior approval
    if (!send_encrypted(conn, MessageType::MSG_AUTH_RESPONSE, &resp, sizeof(resp))) {
        LOG_WARNING("Coordinator", "Handshake aborted: failed to send AUTH_RESPONSE");
        return false;
    }

    conn.authenticated = true;
    LOG_INFO("Coordinator", "Client handshake ok (device_id=" + conn.device_id +
             ", trusted=" + (was_known ? "1" : "0 (approval required)") + ")");
    return true;
}

// Determine whether a captured CLIENT_SUBMIT payload carries the extended
// (156-byte) or legacy (140-byte) struct header, and unpack into `task_out`
// (zero-filling the sizing tail for legacy frames). Returns the header byte
// size on success, or 0 if the payload is shorter than the legacy struct.
static auto parse_submit_header(const std::vector<uint8_t>& payload,
                                ClientTaskSubmit& task_out) -> size_t {
    if (payload.size() < kLegacyClientTaskSubmitSize) {
        return 0;
    }
    uint32_t declared_len = 0;
    std::memcpy(&declared_len,
                payload.data() + offsetof(ClientTaskSubmit, input_data_length),
                sizeof(declared_len));

    size_t header_size = 0;
    if (payload.size() == sizeof(ClientTaskSubmit)) {
        header_size = sizeof(ClientTaskSubmit);
    } else if (payload.size() == kLegacyClientTaskSubmitSize) {
        header_size = kLegacyClientTaskSubmitSize;
    } else if (payload.size() > sizeof(ClientTaskSubmit) &&
               sizeof(ClientTaskSubmit) + static_cast<size_t>(declared_len) ==
                   payload.size()) {
        header_size = sizeof(ClientTaskSubmit);
    } else if (kLegacyClientTaskSubmitSize + static_cast<size_t>(declared_len) ==
               payload.size()) {
        header_size = kLegacyClientTaskSubmitSize;
    } else if (payload.size() >= sizeof(ClientTaskSubmit)) {
        header_size = sizeof(ClientTaskSubmit);
    } else {
        header_size = kLegacyClientTaskSubmitSize;
    }

    task_out = ClientTaskSubmit{};
    std::memcpy(static_cast<void*>(&task_out), payload.data(), header_size);
    return header_size;
}

// Declared chunked length for a captured submit (0 = legacy single-frame /
// invalid declaration). DATA continuations are matched against this.
uint32_t Coordinator::declared_chunk_len(const CapturedSubmit& cap) {
    if (cap.payload.size() != sizeof(ClientTaskSubmit) &&
        cap.payload.size() != kLegacyClientTaskSubmitSize) {
        return 0;
    }
    ClientTaskSubmit p{};
    if (parse_submit_header(cap.payload, p) == 0) {
        return 0;
    }
    if (p.input_data_length == 0 || p.input_data_length > MAX_NETWORK_PAYLOAD) {
        return 0;
    }
    return p.input_data_length;
}

void Coordinator::stage_chunk_data(CapturedSubmit& cap,
                                   std::vector<uint8_t>&& chunk,
                                   uint32_t want) {
    if (chunk.empty()) {
        return;
    }
    if (cap.staged_data.empty()) {
        if (chunk.size() == want) {
            cap.staged_data = std::move(chunk);
            return;
        }
        cap.staged_data.reserve(want);
    }
    cap.staged_data.insert(cap.staged_data.end(), chunk.begin(), chunk.end());
}

// EXIF sniff → decode → channel normalize → orientation bake. Byte-identical
// to what run_client_task has always built inline; factored out so the
// submit-ahead prefetch thread can produce the same input state while the
// GPU is still busy with the previous task.
auto Coordinator::prepare_task_input(const ClientTaskSubmit& task, const std::vector<uint8_t>& compressed,
                                     std::vector<uint8_t>& pixels_out, int& width_out, int& height_out,
                                     int& channels_out, ImageMetadata& metadata_out, bool& is_animated_out,
                                     int& frame_count_out,
                                     std::string& animated_input_format_out) -> std::optional<std::string> {
    is_animated_out = false;
    frame_count_out = 1;
    animated_input_format_out.clear();

    const std::string input_fmt = detail::bounded_string(task.input_format, sizeof(task.input_format));
    const AnimationInfo anim_info = probe_animation(input_fmt, compressed);
    if (anim_info.is_animated) {
        is_animated_out = true;
        width_out = anim_info.width;
        height_out = anim_info.height;
        channels_out = anim_info.has_alpha ? 4 : 3;
        frame_count_out = anim_info.frame_count;
        animated_input_format_out = input_fmt;
        return std::nullopt;
    }

    // Sniff EXIF orientation from the encoded bytes before they are freed:
    // portrait JPEGs (orientation 5-8) decode unrotated, and the bake-in
    // below keeps the remote path upright like the phone's local path.
    const int exif_orientation =
        exif::parse_jpeg_exif_orientation(compressed.data(),
                                          compressed.size());
    auto decoded = Image::load_from_memory(input_fmt, compressed);
    if (!decoded) {
        return "input decode failed: " + decoded.error().message;
    }
    decoded->ensure_8bit();
    // Normalize gray and other model inputs before inference. RGBA stays
    // intact for RGB models: TileProcessor splits off alpha and merges it
    // after inference instead of compositing it away here.
    int expected_channels = 0;
    {
        std::lock_guard<std::mutex> lk(models_mutex_);
        if (auto task_model = model_manager_.get_model(
                detail::bounded_string(task.model_name, sizeof(task.model_name)))) {
            expected_channels = task_model->input_channels;
        }
    }
    if (!upix::normalize_image_channels(*decoded, expected_channels,
                                        "remote task")) {
        return "channel conversion failed";
    }
    width_out = decoded->width();
    height_out = decoded->height();
    channels_out = decoded->channels();
    metadata_out = std::move(decoded->metadata());
    pixels_out.assign(decoded->data(), decoded->data() + decoded->size());
    if (exif_orientation != 1 &&
        exif::apply_exif_orientation_u8(pixels_out, width_out, height_out,
                                        channels_out, exif_orientation)) {
        exif::normalize_exif_orientation(metadata_out.exif);
        LOG_INFO("Coordinator", "applied EXIF orientation {}", exif_orientation);
    }
    return std::nullopt;
}

// Spawn the prefetch decoder for a fully-available head entry. Only ever
// called from the connection handler thread while it owns the queue, so no
// locking around the entry itself — the shared AheadDecode state is the sole
// cross-thread channel.
void Coordinator::start_ahead_decode(CapturedSubmit& cap) {
    cap.ahead = std::make_shared<AheadDecode>();
    // Capture a raw pointer rather than a shared_ptr: AheadDecode owns
    // `worker` as its last member, so ~AheadDecode() always joins `worker`
    // before any other member is destroyed. Capturing shared_ptr here creates
    // a reference cycle where the worker can drop the last reference on exit
    // and try to join itself (std::system_error: Resource deadlock avoided).
    AheadDecode* state = cap.ahead.get();
    ClientTaskSubmit task{};
    const size_t header_size = parse_submit_header(cap.payload, task);
    // Transfer ownership of staged_data into the prefetch worker for chunked
    // submits (once cap.ahead != nullptr, staged_data has moved out). Legacy
    // inline submits still copy the payload tail.
    std::vector<uint8_t> source;
    if (cap.staged_data.empty() && header_size > 0 &&
        cap.payload.size() > header_size) {
        source.assign(cap.payload.begin() + static_cast<std::ptrdiff_t>(header_size),
                      cap.payload.end());
    } else {
        source = std::move(cap.staged_data);
        cap.staged_data.clear();
    }
    static_assert(kMaxInflightTasks == detail::kCoordinatorMaxInflightTasks);
    const int codec_threads =
        detail::plan_coordinator_codec_thread_budgets(std::thread::hardware_concurrency(), kMaxInflightTasks)
            .worker_codec_threads;
    state->worker = std::make_unique<std::jthread>(
        [this, state, task, codec_threads, bytes = std::move(source)](std::stop_token) mutable {
            const ScopedCodecThreadBudget codec_budget(codec_threads);
            std::vector<uint8_t> pixels;
            ImageMetadata metadata;
            int w = 0, h = 0, c = 0;
            bool is_animated = false;
            int frame_count = 1;
            std::string anim_fmt;
            const auto err =
                prepare_task_input(task, bytes, pixels, w, h, c, metadata, is_animated, frame_count, anim_fmt);
            if (!is_animated) {
                bytes.clear();
                bytes.shrink_to_fit();
            }
            {
                std::lock_guard<std::mutex> lk(state->mtx);
                if (err) {
                    state->ok = false;
                    state->error = *err;
                } else {
                    state->ok = true;
                    state->pixels = std::move(pixels);
                    state->metadata = std::move(metadata);
                    state->width = w;
                    state->height = h;
                    state->channels = c;
                    state->is_animated = is_animated;
                    state->frame_count = frame_count;
                    state->animated_input_format = std::move(anim_fmt);
                    if (is_animated) {
                        state->animated_raw_bytes = std::move(bytes);
                    }
                }
                state->ready = true;
            }
            state->cv.notify_all();
        });
}

// Prefetch trigger for the current head entry: fires when its full input is
// present on the queue — legacy inline payloads are complete the moment they
// are armed; chunked completes once staged bytes reach the declared length.
void Coordinator::maybe_launch_head_prefetch(
    std::deque<CapturedSubmit>& q) {
    if (q.empty()) {
        return;
    }
    CapturedSubmit& head = q.front();
    if (head.ahead) {
        return;
    }
    // A payload shorter than the legacy submit struct is not a submit at all:
    // the pump answers it with a framing error when served. Read nothing from
    // it — the copy below would read past the buffer.
    if (head.payload.size() < kLegacyClientTaskSubmitSize) {
        return;
    }
    size_t have = 0;
    uint32_t want = 0;
    ClientTaskSubmit p{};
    const size_t header_size = parse_submit_header(head.payload, p);
    const bool is_chunked = (head.payload.size() == header_size);
    if (is_chunked) {
        // Chunked framing: declared length drives staged completion.
        want = declared_chunk_len(head);
        have = head.staged_data.size();
    } else {
        // Legacy single-frame framing: input rides behind the struct.
        want = p.input_data_length;
        have = head.payload.size() - header_size;
    }
    if (want == 0 || want > MAX_NETWORK_PAYLOAD || have < want) {
        return;
    }
    start_ahead_decode(head);
    LOG_INFO("Coordinator",
             "Submit-ahead prefetch decode started for {} ({})",
             detail::format_bytes(want),
             is_chunked ? "chunked" : "inline");
}

bool Coordinator::capture_input_complete(const CapturedSubmit& cap) {
    if (cap.ahead != nullptr) {
        return true;
    }
    if (cap.payload.size() == sizeof(ClientTaskSubmit) ||
        cap.payload.size() == kLegacyClientTaskSubmitSize) {
        // Chunked framing: complete once staged bytes reach the declared len.
        const uint32_t want = declared_chunk_len(cap);
        return want > 0 && cap.staged_data.size() >= want;
    }
    if (cap.payload.size() < kLegacyClientTaskSubmitSize) {
        return false;  // malformed; the pump replies an error when served
    }
    // Legacy single-frame framing: struct + input inline, so whatever the
    // declared length is, all bytes are already here.
    return true;
}

bool Coordinator::assemble_capture(CapturedSubmit& cap,
                                   ClientTaskSubmit& task_out,
                                   std::vector<uint8_t>& input_out,
                                   std::string& err) {
    const size_t header_size = parse_submit_header(cap.payload, task_out);
    if (header_size == 0) {
        err.clear();
        return false;
    }
    const uint32_t data_len = task_out.input_data_length;

    if (cap.payload.size() == header_size) {
        // Chunked: staged_data holds the declared payload unless ownership
        // already transferred to cap.ahead.
        if (data_len == 0 || data_len > MAX_NETWORK_PAYLOAD) {
            err = "invalid chunked submit size";
            return false;
        }
        if (cap.ahead != nullptr) {
            input_out.clear();
            return true;
        }
        input_out = std::move(cap.staged_data);
        cap.staged_data.clear();
        if (input_out.size() > data_len) {
            input_out.resize(data_len);
        }
        return true;
    }

    // Legacy single-frame: struct + bytes tail. A structurally broken frame
    // here means the peer violated framing — caller drops the connection.
    if (data_len > MAX_NETWORK_PAYLOAD ||
        header_size + data_len > cap.payload.size()) {
        err.clear();
        return false;
    }
    if (cap.ahead != nullptr) {
        input_out.clear();
        return true;
    }
    input_out.assign(cap.payload.begin() + static_cast<std::ptrdiff_t>(header_size),
                     cap.payload.end());
    return true;
}

// Session task pump (see coordinator.hpp for the full contract).
bool Coordinator::pump_session_submits(
    WorkerConnection& conn, std::stop_token& st,
    CapturedSubmit&& first) {
    std::deque<CapturedSubmit> captures;
    captures.push_back(std::move(first));
    // Declared BEFORE inflight so every worker jthread joins before wake is
    // destroyed, even on early return or exception unwind.
    WakeSignal wake;
    const bool use_event_wait = wake.valid();
    if (use_event_wait) {
        conn.socket->set_recv_timeout(detail::SESSION_FRAME_TIMEOUT_MS);
    }
    std::vector<std::unique_ptr<LiveTask>> inflight;

    // Every exit path joins workers BEFORE returning — they reference conn.
    // Store cancel while holding send_order_m before notifying so a worker
    // evaluating ordered_send's predicate can never miss the update.
    const auto cancel_all_and_join = [&] {
        for (auto& t : inflight) {
            {
                std::lock_guard<std::mutex> lk(t->run->send_order_m);
                t->run->cancel.store(true, std::memory_order_release);
            }
            t->run->send_order_cv.notify_all();
        }
        inflight.clear();
    };

    // Reply helper for structurally invalid captures: per-task error, session
    // stays usable. Transport failures still drop the connection (send false
    // via send failure detection on the next poll).
    const auto reply_task_error = [&](const std::string& message) {
        ClientTaskResponse response{};
        response.success = 0;
        std::strncpy(response.error_message, message.c_str(),
                     sizeof(response.error_message) - 1);
        LOG_ERROR("Coordinator", "Client submit rejected: " + message);
        (void)send_encrypted(conn, MessageType::MSG_CLIENT_RESPONSE,
                             &response, sizeof(response));
    };

    bool transport_ok = true;

    // Open the socket-write gate for the oldest unfinished run. Idempotent;
    // called whenever the front may have changed (initial spawn, any reap).
    const auto grant_front_send = [&] {
        if (inflight.empty()) {
            return;
        }
        auto* r = inflight.front()->run.get();
        {
            std::lock_guard<std::mutex> lk(r->send_order_m);
            r->send_ready = true;
        }
        r->send_order_cv.notify_all();
    };

    for (;;) {
        // Drain BEFORE inspecting st.stop_requested(), run.done, and
        // run.progress_pct: any worker signal arriving after this drain re-arms
        // wake so wait_readable() cannot lose a wakeup.
        if (use_event_wait) {
            wake.drain();
        }
        // Shutdown must not orphan workers spinning on a dead socket: flip
        // cancel every iteration and bail out immediately on stop().
        if (st.stop_requested()) {
            cancel_all_and_join();
            return false;
        }

        // Reap finished tasks BEFORE spawning so freed worker slots are
        // immediately refilled from any ready capture without blocking again.
        for (auto it = inflight.begin(); it != inflight.end();) {
            if ((*it)->run->done.load(std::memory_order_acquire)) {
                it = inflight.erase(it);
            } else {
                ++it;
            }
        }

        // A head capture shorter than the submit struct can never become
        // servable — it is neither a chunked declaration (payload == struct)
        // nor a legacy inline frame (payload > struct) — so the waiting below
        // would poll for DATA chunks that can never complete it and wedge the
        // session forever. Treat it as the framing violation it is.
        if (!captures.empty() &&
            captures.front().payload.size() < kLegacyClientTaskSubmitSize) {
            LOG_WARNING("Coordinator",
                        "Peer {} sent a CLIENT_SUBMIT shorter than the submit "
                        "struct ({} bytes); dropping",
                        conn.device_id, captures.front().payload.size());
            cancel_all_and_join();
            return false;
        }

        // Spawn new workers from complete head captures while slots last.
        while (!captures.empty() && inflight.size() < kMaxInflightTasks &&
               capture_input_complete(captures.front())) {
            CapturedSubmit cap = std::move(captures.front());
            captures.pop_front();

            ClientTaskSubmit task{};
            std::vector<uint8_t> input;
            std::string err;
            if (!assemble_capture(cap, task, input, err)) {
                if (!err.empty()) {
                    reply_task_error(err);
                    continue;  // malformed sizes: answered, keep serving
                }
                cancel_all_and_join();
                return false;  // broken legacy framing: drop the connection
            }
            LOG_INFO("Coordinator", "Serving staged submit: {} ({})",
                     detail::format_bytes(task.input_data_length),
                     (cap.payload.size() == sizeof(ClientTaskSubmit) ||
                      cap.payload.size() == kLegacyClientTaskSubmitSize)
                         ? "chunked" : "inline");

            auto live = std::make_unique<LiveTask>();
            live->run->wake_signal = use_event_wait ? &wake : nullptr;
            auto predecoded = std::move(cap.ahead);
            auto* run_ptr = live->run.get();
            const int codec_threads =
                detail::plan_coordinator_codec_thread_budgets(std::thread::hardware_concurrency(), kMaxInflightTasks)
                    .worker_codec_threads;
            live->thread = std::jthread([this, &conn, task = std::move(task), input = std::move(input), run_ptr,
                                         codec_threads, p = std::move(predecoded)](std::stop_token) mutable {
                const ScopedCodecThreadBudget codec_budget(codec_threads);
                run_client_task(conn, task, std::move(input), *run_ptr, std::move(p));
            });
            inflight.push_back(std::move(live));
        }

        // If another complete capture was promoted to the queue head while all
        // worker slots are occupied, start its prefetch decode immediately.
        maybe_launch_head_prefetch(captures);

        grant_front_send();
        if (inflight.empty() && captures.empty()) {
            // Batch lull: hand control back to the session loop's blocking
            // read; a fresh submit re-enters the pump within microseconds.
            conn.socket->set_timeout(detail::SESSION_FRAME_TIMEOUT_MS);
            return transport_ok;
        }

        // Progress frames are sent for the OLDEST unfinished run only —
        // TaskProgress has no task id, and the phone keys percent/ETA on the
        // task it is currently awaiting (service order = arrival order).
        if (transport_ok && !inflight.empty()) {
            const int pending_pct =
                inflight.front()->run->progress_pct.exchange(
                    -1, std::memory_order_acq_rel);
            if (pending_pct >= 0) {
                const bool perf_timer = std::getenv("UPIX_PIPELINE_TIMER") != nullptr;
                TaskProgress msg{};
                msg.stage = 0;
                msg.percent = static_cast<uint32_t>(pending_pct);
                msg.eta_seconds = inflight.front()->run->progress_eta.load(
                    std::memory_order_relaxed);
                if (!send_encrypted(conn, MessageType::MSG_TASK_PROGRESS,
                                    &msg, sizeof(msg))) {
                    LOG_WARNING("Coordinator",
                                "Progress send failed (peer gone); canceling");
                    cancel_all_and_join();
                    return false;
                }
                if (perf_timer) {
                    LOG_INFO("Coordinator", "[PERF] progress send pct={}",
                             pending_pct);
                }
            }
        }

        std::optional<std::pair<MessageHeader, std::vector<uint8_t>>> frame;
        if (use_event_wait) {
            const auto wr = conn.socket->wait_readable(wake, -1);
            if (wr == TCPSocket::WaitResult::Wakeup ||
                wr == TCPSocket::WaitResult::Timeout) {
                continue;
            }
            if (wr == TCPSocket::WaitResult::Error) {
                LOG_WARNING("Coordinator",
                            "Connection lost while task(s) were running; canceling");
                cancel_all_and_join();
                return false;
            }
            if (st.stop_requested()) {
                cancel_all_and_join();
                return false;
            }
            frame = recv_encrypted(conn);
            if (!frame) {
                LOG_WARNING("Coordinator",
                            "Connection lost while task(s) were running; canceling");
                cancel_all_and_join();
                return false;
            }
        } else {
            const auto pf_t0 = std::chrono::steady_clock::now();
            const auto poll = recv_encrypted_poll(conn, detail::TASK_FRAME_POLL_MS, frame);
            if (std::getenv("UPIX_PIPELINE_TIMER") != nullptr &&
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - pf_t0).count() > 500) {
                LOG_INFO("Coordinator",
                         "[PERF] poll tick took {:.1f} ms",
                         std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - pf_t0).count());
            }
            if (poll == FramePoll::Timeout) {
                continue;
            }
            if (poll == FramePoll::Error) {
                LOG_WARNING("Coordinator",
                            "Connection lost while task(s) were running; canceling");
                cancel_all_and_join();
                return false;
            }
        }

        if (st.stop_requested()) {
            cancel_all_and_join();
            return false;
        }

        // ── Reassembly gate for an in-flight chunked upload ─────────────────
        // If the HEAD capture is a chunked submit whose bytes are still
        // trickling in, this frame must be its next MSG_CLIENT_DATA
        // continuation. That stays true even when nothing is running: a slow
        // phone may simply still be uploading task N+2 between waves of work.
        // Any other frame means that staging will never finish (version
        // mismatch / sender bug): answer a PER-TASK error and abandon only
        // that capture so the peer can fall back to a legacy single-frame
        // submit on this live session. Never drop the connection here.
        if (!captures.empty() && !captures.front().ahead) {
            const uint32_t want = declared_chunk_len(captures.front());
            const size_t have = captures.front().staged_data.size();
            if (want > 0 && have < want) {
                CapturedSubmit& head = captures.front();
                if (frame->first.type == MessageType::MSG_CLIENT_DATA &&
                    frame->second.size() <= want - have) {
                    stage_chunk_data(head, std::move(frame->second), want);
                    maybe_launch_head_prefetch(captures);
                    continue;
                }
                if (frame->first.type == MessageType::MSG_CLIENT_DATA) {
                    reply_task_error("chunked submit overflow");
                } else {
                    reply_task_error(
                        "chunked submit interrupted: expected CLIENT_DATA");
                }
                captures.pop_front();
                continue;
            }
        }

        if (frame->first.type == MessageType::MSG_TASK_CANCEL) {
            LOG_INFO("Coordinator", "Task cancel requested by peer " +
                     conn.device_id + " (canceling all in-flight tasks)");
            for (auto& t : inflight) {
                {
                    std::lock_guard<std::mutex> lk(t->run->send_order_m);
                    t->run->cancel.store(true, std::memory_order_release);
                }
                t->run->send_order_cv.notify_all();
            }
            continue;
        }

        if (frame->first.type == MessageType::MSG_CLIENT_SUBMIT) {
            if (captures.size() >= kMaxAheadCaptures) {
                LOG_WARNING("Coordinator",
                            "Peer {} exceeded the submit-ahead capture bound; "
                            "dropping",
                            conn.device_id);
                cancel_all_and_join();
                return false;
            }
            CapturedSubmit cap;
            cap.header = frame->first;
            cap.payload = std::move(frame->second);
            captures.push_back(std::move(cap));
            // An inline submit is complete the moment it lands — its whole
            // input can start decoding while the GPU keeps working.
            maybe_launch_head_prefetch(captures);
            continue;
        }

        if (frame->first.type == MessageType::MSG_CLIENT_DATA && !captures.empty() &&
            !captures.back().ahead) {
            const uint32_t want = declared_chunk_len(captures.back());
            if (want > 0 &&
                frame->second.size() <= want - captures.back().staged_data.size()) {
                stage_chunk_data(captures.back(), std::move(frame->second), want);
                // Tail entry fully staged while the GPU may still be busy: start
                // the prefetch decode now so its inference begins without paying
                // input prep. Only completions get one — deeper prefetches would
                // pin decoded frames in RAM for no latency gain.
                maybe_launch_head_prefetch(captures);
                continue;
            }
        }

        // A frame that cannot belong to any open capture slot (non-submit,
        // DATA past declared length, or DATA with nothing staged): protocol
        // violation. Cancel so no GPU time is burned for a peer that will
        // never read the result, and drop the connection.
        LOG_WARNING("Coordinator",
            "Peer {} sent an unexpected frame; dropping "
            "(type={} len={} queued={} inflight={})",
            conn.device_id,
            static_cast<unsigned>(frame->first.type), frame->second.size(),
            captures.size(), inflight.size());
        cancel_all_and_join();
        return false;
    }
}

// Worker body of one CLIENT_SUBMIT: decode → process_locally → terminal
// response (+DATA continuations). Every mid-task send happens on this thread,
// so the handler's polled reads never contend with a half-written frame.
void Coordinator::run_client_task(WorkerConnection& conn, ClientTaskSubmit task,
                                  std::vector<uint8_t> compressed_input,
                                  ClientTaskRun& run,
                                  std::shared_ptr<AheadDecode> predecoded) {
    const auto canceled = [&run] { return run.cancel.load(std::memory_order_acquire); };
    // Serialize this run's socket writes behind any still-unfinished earlier
    // task of the same session: the phone reads terminal responses FIFO in
    // submit order, so a task that finishes early must not transmit ahead of
    // its turn (see ClientTaskRun::send_ready). All writers of send_ready and
    // cancel mutate under send_order_m and notify send_order_cv, so the wait
    // is unconditional with zero periodic wakeups.
    const auto ordered_send = [&](MessageType type, const void* payload,
                                  size_t len) {
        {
            std::unique_lock<std::mutex> lk(run.send_order_m);
            run.send_order_cv.wait(lk, [&] { return run.send_ready || canceled(); });
        }
        return send_encrypted(conn, type, payload, len);
    };
    // Per-task error reply that keeps the session alive for the next submit.
    const auto reply_error = [&](const std::string& message) {
        ClientTaskResponse response{};
        response.success = 0;
        std::strncpy(response.error_message, message.c_str(),
                     sizeof(response.error_message) - 1);
        (void)ordered_send(MessageType::MSG_CLIENT_RESPONSE,
                           &response, sizeof(response));
        LOG_ERROR("Coordinator", "Client task failed: " + message);
    };
    // Ensure done is set even if anything below throws unexpectedly.
    struct DoneGuard {
        ClientTaskRun& run;
        ~DoneGuard() {
            run.done.store(true, std::memory_order_release);
            if (run.wake_signal != nullptr) {
                run.wake_signal->signal();
            }
        }
    } done_guard{run};

    // Declared after done_guard so it runs after try-scoped buffers
    // (image_data, process_result, resp_payload) are destroyed on success,
    // cancel, error, and exception paths, and before done_guard signals done.
    struct TrimGuard {
        std::vector<uint8_t>& compressed_input;
        std::shared_ptr<AheadDecode>& predecoded;
        ~TrimGuard() {
            compressed_input.clear();
            compressed_input.shrink_to_fit();
            predecoded.reset();
            trim_process_memory();
        }
    } trim_guard{compressed_input, predecoded};

    try {
        // Wire char[] fields are not guaranteed NUL-terminated; see
        // bounded_string.
        std::string model_name =
            detail::bounded_string(task.model_name, sizeof(task.model_name));
        std::string output_format =
            detail::bounded_string(task.output_format, sizeof(task.output_format));
        const bool output_format_was_empty = output_format.empty();
        if (output_format.empty()) output_format = "jpg";
        const int output_quality = task.output_quality == 0 ? 90
            : static_cast<int>(task.output_quality);
        const EncoderOptions encoder_opts = from_wire(task.encoder);

        // Cancel raced the upload/parse: don't even decode.
        if (canceled()) {
            reply_error("canceled");
            return;
        }
        // Input prep: either await the submit-ahead prefetch (a helper thread
        // decoded while the previous task still held the GPU) or do it inline
        // — prepare_task_input is the single shared implementation, so both
        // paths build byte-identical inputs and reply identical errors.
        int img_width = 0;
        int img_height = 0;
        int channels = 0;
        std::vector<uint8_t> image_data;
        ImageMetadata input_metadata;
        bool is_animated = false;
        int frame_count = 1;
        std::string animated_input_format;
        std::vector<uint8_t> animated_raw_bytes;
        if (predecoded) {
            if (!compressed_input.empty()) {
                compressed_input.clear();
                compressed_input.shrink_to_fit();
            }
            std::unique_lock<std::mutex> lk(predecoded->mtx);
            predecoded->cv.wait(lk, [&] { return predecoded->ready; });
            if (!predecoded->ok) {
                reply_error(predecoded->error);
                return;
            }
            image_data = std::move(predecoded->pixels);
            input_metadata = std::move(predecoded->metadata);
            img_width = predecoded->width;
            img_height = predecoded->height;
            channels = predecoded->channels;
            is_animated = predecoded->is_animated;
            frame_count = predecoded->frame_count;
            animated_input_format = std::move(predecoded->animated_input_format);
            animated_raw_bytes = std::move(predecoded->animated_raw_bytes);
        } else {
            const auto prep_error =
                prepare_task_input(task, compressed_input, image_data, img_width, img_height, channels, input_metadata,
                                   is_animated, frame_count, animated_input_format);
            if (is_animated) {
                animated_raw_bytes = std::move(compressed_input);
            } else {
                compressed_input.clear();
                compressed_input.shrink_to_fit();
            }
            if (prep_error) {
                reply_error(*prep_error);
                return;
            }
        }
        if (is_animated && output_format_was_empty) {
            output_format = is_animated_output_format(animated_input_format) ? animated_input_format : "webp";
        }

        LOG_INFO("Coordinator", "Received authenticated client task: {}x{} model={}{}", img_width, img_height,
                 model_name, is_animated ? std::format(" (animated {} frames)", frame_count) : "");

        ProcessingConfig config;
        config.tile_size = static_cast<int>(task.tile_size);
        config.tile_overlap = static_cast<int>(task.tile_overlap);
        config.output_scale = static_cast<double>(task.output_scale);
        config.output_width = static_cast<int>(task.output_width);
        config.output_height = static_cast<int>(task.output_height);
        config.resize_filter = std::string(from_wire_resize_filter(task.resize_filter));

        // Stream progress to the phone during the upscale (NAT keepalive +
        // real progress for the UI), throttled to whole-percent changes.
        // The callback runs on this worker thread, so last_sent_pct needs no
        // locking. A failed send means the peer is gone: flag cancel so the
        // remaining tiles are skipped — the PC must not keep computing for a
        // connection that cannot receive the result anymore.
        int last_sent_pct = -1;
        const auto task_start = std::chrono::steady_clock::now();
        auto progress_sink = [&last_sent_pct, &run, &task_start](float frac) {
            const int pct = static_cast<int>(
                std::clamp(frac, 0.0f, 1.0f) * 100.0f);
            if (pct == last_sent_pct) {
                return;
            }
            last_sent_pct = pct;
            // Publish only: the handler thread transmits progress frames
            // from its event loop. Direct sends here convoyed against the
            // polled reader on the shared io_mutex (~10 s per frame).
            // ETA math mirrors the CLI's linear projection.
            if (pct > 0 && pct < 100) {
                const double elapsed =
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - task_start).count();
                run.progress_eta.store(
                    static_cast<uint32_t>(elapsed / pct * (100 - pct)),
                    std::memory_order_relaxed);
            }
            run.progress_pct.store(pct, std::memory_order_release);
            if (run.wake_signal != nullptr) {
                run.wake_signal->signal();
            }
        };

        auto process_result =
            is_animated
                ? process_locally_animated(animated_input_format, animated_raw_bytes, model_name, config, output_format,
                                           output_quality, encoder_opts, progress_sink, &run.cancel)
                : process_locally(image_data, static_cast<int>(img_width), static_cast<int>(img_height),
                                  static_cast<int>(channels), model_name, config, output_format, output_quality,
                                  encoder_opts, progress_sink, &run.cancel, input_metadata);
        // Whatever the engine reported, a cancel-flagged task answers
        // "canceled" — that is the string the phone keys its cancel path on.
        if (!process_result.has_value() && canceled()) {
            process_result = std::unexpected(CoordinatorError{7, "canceled"});
            LOG_INFO("Coordinator", "Task aborted: inference stopped after cancel");
        }

        // Label the encode phase so the phone's UI can show
        // "encoding..." instead of a frozen 100%.
        if (process_result.has_value()) {
            TaskProgress enc{};
            enc.stage = 1;
            (void)ordered_send(MessageType::MSG_TASK_PROGRESS, &enc, sizeof(enc));
        }

        ClientTaskResponse response{};
        if (process_result.has_value()) {
            response.success = 1;
            response.result_data_length = static_cast<uint32_t>(process_result->size());
        } else {
            response.success = 0;
            response.result_data_length = 0;
            std::strncpy(response.error_message,
                         process_result.error().message.c_str(),
                         sizeof(response.error_message) - 1);
        }

        // Response header + result data go in one encrypted (boxed) frame,
        // matching the way the phone opens it (session.open verifies the MAC).
        // Encoded results above MAX_NETWORK_PAYLOAD stream as MSG_CLIENT_DATA
        // continuation frames instead; small results stay single-frame.
        constexpr size_t CLIENT_CHUNK_BYTES = CLIENT_DATA_CHUNK_BYTES;
        // A single RESPONSE frame is bounded by what the RECEIVER accepts on
        // the wire: it rejects any frame whose header payload_length exceeds
        // MAX_NETWORK_PAYLOAD, and sealing adds the nonce+MAC on top of the
        // plaintext. Leave room for both that overhead and the response
        // struct, or a result near the cap would be sent as a first frame the
        // phone rejects — exactly the case this chunked path exists for.
        // Everything past the leading slice streams as MSG_CLIENT_DATA.
        constexpr size_t kSealOverhead = 24 + 16;  // secretbox nonce + MAC
        constexpr size_t kMaxSingleFramePlaintext =
            MAX_NETWORK_PAYLOAD - sizeof(ClientTaskResponse) - kSealOverhead;
        // A reference, not value_or(): the latter would copy the whole encoded
        // result (tens of MB) just so a temporary could be bound.
        const std::vector<uint8_t> no_result;
        const std::vector<uint8_t>& result_bytes =
            process_result.has_value() ? *process_result : no_result;
        const size_t leading_bytes =
            std::min<size_t>(result_bytes.size(), kMaxSingleFramePlaintext);
        std::vector<uint8_t> resp_payload(sizeof(ClientTaskResponse) + leading_bytes);
        std::memcpy(resp_payload.data(), &response, sizeof(response));
        if (!result_bytes.empty()) {
            std::memcpy(resp_payload.data() + sizeof(ClientTaskResponse),
                        result_bytes.data(), leading_bytes);
        }
        const auto t_send_start = std::chrono::steady_clock::now();
        bool sent_ok = ordered_send(MessageType::MSG_CLIENT_RESPONSE,
                                    resp_payload.data(), resp_payload.size());
        for (size_t offset = resp_payload.size() - sizeof(ClientTaskResponse);
             sent_ok && offset < result_bytes.size();
             offset += CLIENT_CHUNK_BYTES) {
            const size_t n = std::min(CLIENT_CHUNK_BYTES, result_bytes.size() - offset);
            sent_ok = ordered_send(MessageType::MSG_CLIENT_DATA,
                                   result_bytes.data() + offset, n);
        }
        const auto t_send_end = std::chrono::steady_clock::now();
        if (!sent_ok) {
            LOG_ERROR("Coordinator", "Failed to send authenticated client response");
            return;
        }
        if (process_result.has_value()) {
            const double send_s =
                std::chrono::duration<double>(t_send_end - t_send_start).count();
            const size_t sent_bytes = process_result->size();
            LOG_INFO("Coordinator", "Task completed: sent " + detail::format_bytes(sent_bytes) +
                     " in " + detail::format_seconds(send_s));
        } else {
            LOG_ERROR("Coordinator", "Authenticated client task failed: " +
                     process_result.error().message);
        }
    } catch (const std::exception& e) {
        reply_error(std::string("internal task error: ") + e.what());
    } catch (...) {
        reply_error("internal task error: unknown");
    }
}

void Coordinator::handle_client(std::stop_token st,
                                std::unique_ptr<TCPSocket> socket,
                                ClientThread& entry) {
    WorkerConnection conn;
    conn.socket = std::move(socket);

    // Register this session's descriptor with the accept-loop record before
    // the first blocking read, so stop() can wake this handler out of any
    // socket call (a peer that never sends its first frame is parked here for
    // the whole 10 s handshake window, an idle authenticated peer for up to
    // SESSION_FRAME_TIMEOUT_MS). Declared AFTER conn: its destructor clears
    // the registration before conn closes the descriptor.
    SessionWakeRegistration wake(entry, conn.socket.get());

    // Shutdown raced with an accepted connection: drop it immediately.
    // Checked AFTER registering — stop() requests the stop token before it
    // wakes registered sessions, so a wake that ran before this registration
    // is always visible here, and a wake issued after it hits the descriptor.
    // No interleaving leaves the handler blocking on a peer that stop() has
    // already given up on.
    if (st.stop_requested()) {
        return;
    }

    // Bound the whole pre-session phase (first header + KEY_HELLO handshake +
    // CONNECT_REQUEST). Accepted sockets are created without SO_RCVTIMEO, so
    // without this a silent peer blocks this thread forever. (The session
    // paths below install their own, longer timeouts.)
    conn.socket->set_timeout(detail::HANDSHAKE_TIMEOUT_MS);

    // First, peek the very first header to decide which kind of client this is.
    //   - MSG_KEY_HELLO → encrypted ECDH+sig handshake, then pairing gate and
    //     an authenticated CLIENT_SUBMIT / model-library op.
    // Anything else is a protocol error → drop.
    std::vector<uint8_t> first_hdr(Protocol::HEADER_SIZE);
    auto first_recv = conn.socket->receive_all(first_hdr.data(), first_hdr.size());
    if (!first_recv.has_value()) {
        return;
    }
    auto first_parsed = Protocol::parse_header(first_hdr);
    if (!first_parsed) {
        return;
    }
    conn.device_id = crypto::generate_uuid().substr(0, 35);

    // ── Branch on the first frame ────────────────────────────────────────────
    if (first_parsed->type == MessageType::MSG_KEY_HELLO) {
        // ── Encrypted worker handshake path ──
        if (first_parsed->payload_length != sizeof(KeyHelloMessage)) {
            return;
        }
        if (!run_handshake(conn)) {
            return;
        }

        // Every peer must open the pairing gate before sending business frames.
        // Known identities still send CONNECT_REQUEST to negotiate capabilities.
        conn.socket->set_timeout(5000);
        auto second_frame = recv_encrypted(conn);
        if (!second_frame) {
            LOG_WARNING("Coordinator", "Peer " + conn.device_id +
                " did not send CONNECT_REQUEST within timeout");
        } else {
            auto [frame_hdr, frame_payload] = std::move(*second_frame);
            if (frame_hdr.type != MessageType::MSG_CLIENT_CONNECT_REQUEST ||
                st.stop_requested() || !running_) {
                LOG_WARNING("Coordinator", "Peer skipped CONNECT_REQUEST or server stopped");
                return;
            }

            // ── Mobile pairing request/allow gate ───────────────────────────
            // The only entry into the session dispatch loop is an approved gate.
            if (frame_hdr.type == MessageType::MSG_CLIENT_CONNECT_REQUEST) {
                if (frame_payload.size() < sizeof(ClientConnectRequest)) {
                    LOG_ERROR("Coordinator", "CONNECT_REQUEST payload too short");
                    return;
                }
                const ClientConnectRequest* creq =
                    reinterpret_cast<const ClientConnectRequest*>(frame_payload.data());
                std::string req_device_name(creq->device_name,
                    std::find(std::begin(creq->device_name), std::end(creq->device_name), '\0'));
                const std::string req_fingerprint = fingerprint(conn.peer_id_pub);

                // Auto-approve already-trusted peers; first-time peers block on
                // an interactive prompt served by the PC main loop.
                bool approved = false;
                if (conn.peer_trusted) {
                    approved = true;
                    LOG_INFO("Coordinator", "Auto-approved trusted peer " +
                             req_device_name + " (" + req_fingerprint + ")");
                } else {
                    PendingApproval pa;
                    pa.device_name = req_device_name;
                    pa.fingerprint = req_fingerprint;
                    pa.identity_pub = conn.peer_id_pub;
                    pa.verdict = std::make_shared<std::promise<uint8_t>>();
                    auto verdict = pa.verdict->get_future();
                    auto approval_wake = std::make_shared<WakeSignal>();
                    std::function<void()> approval_cb;
                    {
                        std::lock_guard<std::mutex> lock(approval_mtx_);
                        if (!running_ || st.stop_requested()) {
                            return;
                        }
                        pa.id = next_approval_id_++;
                        approval_futures_[pa.id] = PendingApprovalWaiter{pa.verdict, approval_wake};
                        pending_approvals_.push(pa);
                        approval_cb = on_pending_approval_;
                    }
                    if (approval_cb) {
                        approval_cb();
                    }
                    approval_cv_.notify_one();
                    LOG_INFO("Coordinator", "Pairing request queued from " +
                             req_device_name + " (" + req_fingerprint +
                             ") — waiting for PC approval");
                    // While the UI decides, block in wait_readable() with zero
                    // periodic polling: resolve_approval() / stop() signal
                    // approval_wake, while peer disconnect or premature traffic
                    // wakes the socket immediately.
                    if (approval_wake->valid()) {
                        for (;;) {
                            // Drain BEFORE checking verdict and stop state so
                            // no wakeup can be lost between check and wait.
                            approval_wake->drain();
                            if (verdict.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
                                break;
                            }
                            if (st.stop_requested() || !running_) {
                                resolve_approval(pa.id, false);
                                return;
                            }
                            const auto wr = conn.socket->wait_readable(*approval_wake, -1);
                            if (wr == TCPSocket::WaitResult::Wakeup || wr == TCPSocket::WaitResult::Timeout) {
                                continue;
                            }
                            // Readable (peer disconnected or sent premature
                            // traffic) or Error: abort pairing immediately.
                            resolve_approval(pa.id, false);
                            return;
                        }
                    } else {
                        conn.socket->set_recv_timeout(100);
                        while (verdict.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                            if (st.stop_requested() || !running_) {
                                resolve_approval(pa.id, false);
                                return;
                            }
                            uint8_t byte = 0;
                            auto received = conn.socket->receive(&byte, 1);
                            if (received || (received.error().code != EAGAIN && received.error().code != EWOULDBLOCK &&
                                             received.error().code != ETIMEDOUT)) {
                                resolve_approval(pa.id, false);
                                return;
                            }
                        }
                        conn.socket->set_recv_timeout(5000);
                    }
                    approved = verdict.get() != 0;
                }
                if (st.stop_requested() || !running_) {
                    return;
                }

                // Persist an affirmative approval BEFORE replying CONNECT_RESPONSE
                // so an immediate reconnect (or post-response assertion) never
                // races TrustStore persistence. Serialize with stop() so
                // shutdown cannot turn a canceled prompt into trust.
                if (approved && !conn.peer_trusted) {
                    std::lock_guard<std::mutex> approval_lock(approval_mtx_);
                    if (!running_ || st.stop_requested()) {
                        return;
                    }
                    std::lock_guard<std::mutex> trust_lock(trust_store_mtx_);
                    if (trust_store_) {
                        const auto now = std::time(nullptr);
                        std::tm tm_utc{};
#ifdef _WIN32
                        gmtime_s(&tm_utc, &now);
#else
                        gmtime_r(&now, &tm_utc);
#endif
                        char ts_buf[32]{};
                        std::strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
                        trust_store_->add(conn.peer_id_pub, req_device_name, ts_buf);
                        std::error_code save_ec;
                        if (!trust_store_->save(save_ec)) {
                            LOG_WARNING("Coordinator",
                                        "Failed to persist TrustStore {}: {}",
                                        trust_store_path_.string(), save_ec.message());
                        } else {
                            LOG_INFO("Coordinator", "Peer added to TrustStore: " + req_fingerprint);
                        }
                    }
                }

                ClientConnectResponse cresp{};
                cresp.approved = approved ? 1 : 0;
                cresp.trusted = conn.peer_trusted ? 1 : 0;
                // Cached dlopen probes: the phone gates AVIF input/output on
                // these instead of discovering it through task failures.
                cresp.avif_decode = avif_codec::avif_decode_available() ? 1 : 0;
                cresp.avif_encode = avif_codec::avif_encode_available() ? 1 : 0;
                // Submit-ahead depth this session tolerates: the in-task
                // frame loop keeps up to pipeline_depth+1 CLIENT_SUBMITs
                // alive at once (2 = one computing + one more fully staged;
                // the phone's upload window is keyed on this). The multi-
                // worker pump actually runs depth+1 concurrent tasks so task
                // N's encode/transfer overlaps with N+1's inference.
                cresp.pipeline_depth = 2;
                cresp.custom_sizing = 1;
                if (!send_encrypted(conn, MessageType::MSG_CLIENT_CONNECT_RESPONSE,
                                    &cresp, sizeof(cresp))) {
                    LOG_ERROR("Coordinator", "Failed to send CONNECT_RESPONSE");
                    return;
                }
                if (!approved) {
                    LOG_WARNING("Coordinator", "Pairing denied for " + req_device_name);
                    return;
                }

                // Now read the first session frame (third frame after the
                // request): the phone sends MSG_CLIENT_SUBMIT with the image
                // to upscale (or, historically, a model-library op).
                conn.socket->set_timeout(30000);
                auto role_frame = recv_encrypted(conn);
                if (!role_frame) {
                    LOG_WARNING("Coordinator", "Peer " + conn.device_id +
                        " closed after CONNECT_RESPONSE without a CLIENT_SUBMIT");
                    return;
                }
                frame_hdr = std::move(role_frame->first);
                frame_payload = std::move(role_frame->second);
            }

            // ── Session frame loop ────────────────────────────────────────────
            // CLIENT_SUBMIT keeps the connection open: the phone pipelines a
            // whole batch over one session (handshake/pairing once). The
            // multi-task pump owns everything from the first submit until
            // the batch goes quiet — while a task computes it stages further
            // submits and keeps up to kMaxInflightTasks workers alive so the
            // GPU never idles between images. Model-library ops stay one-shot
            // (handle + return). Legacy clients that close after the first
            // response end the loop on the next recv (EOF).
            for (;;) {
            if (frame_hdr.type == MessageType::MSG_CLIENT_SUBMIT) {
                CapturedSubmit incoming;
                incoming.header = frame_hdr;
                incoming.payload = std::move(frame_payload);
                if (!pump_session_submits(conn, st, std::move(incoming))) {
                    return;
                }
                conn.socket->set_timeout(detail::SESSION_FRAME_TIMEOUT_MS);
                auto next_frame = recv_encrypted(conn);
                if (!next_frame) {
                    return;  // clean close, idle timeout, or transport failure
                }
                frame_hdr = std::move(next_frame->first);
                frame_payload = std::move(next_frame->second);
                continue;
            } else if (frame_hdr.type == MessageType::MSG_TASK_CANCEL) {
                // A cancel whose task already completed (the response beat the
                // cancel to the phone, which then sent it anyway): no task is
                // running — ignore and keep the session usable.
                LOG_INFO("Coordinator", "Stray task cancel from peer " +
                         conn.device_id + " (no task running); ignored");
                conn.socket->set_timeout(detail::SESSION_FRAME_TIMEOUT_MS);
                auto next_frame = recv_encrypted(conn);
                if (!next_frame) {
                    return;
                }
                frame_hdr = std::move(next_frame->first);
                frame_payload = std::move(next_frame->second);
                continue;
            } else if (frame_hdr.type == MessageType::MSG_MODEL_LIST_REQUEST) {
                // These ops send a (possibly large) reply and then end the
                // session, so only the receive window is worth shortening:
                // set_timeout() here also shrank SO_SNDTIMEO to 120/300 ms,
                // which aborts a model transfer of tens of MB on any link
                // slower than ~330 MB/s.
                conn.socket->set_recv_timeout(120);
                handle_model_list(conn);
                return;
            } else if (frame_hdr.type == MessageType::MSG_MODEL_UPLOAD) {
                conn.socket->set_recv_timeout(300);
                handle_model_upload(conn, frame_hdr, frame_payload);
                return;
            } else if (frame_hdr.type == MessageType::MSG_MODEL_DOWNLOAD_REQUEST) {
                conn.socket->set_recv_timeout(300);
                handle_model_download(conn, frame_hdr, frame_payload);
                return;
            } else {
                LOG_WARNING("Coordinator", "Peer " + conn.device_id +
                    " sent an unexpected session frame (type " +
                    std::to_string(static_cast<unsigned>(frame_hdr.type)) +
                    "); dropping");
                return;
            }
            }  // session frame loop
        }
    }
    // Any other first message (no handshake, no recognized type) → drop silently.
}

} // namespace upix
