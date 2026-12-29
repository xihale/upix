#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "utils/encoder_options.hpp"

namespace upix {

// Wire protocol for the 1:1 phone↔PC model. The phone is a submitter (not a
// compute worker): it handshakes, pairs, then sends CLIENT_SUBMIT frames
// carrying an image; the PC upscales each one on its own engine and replies
// with CLIENT_RESPONSE. The multi-worker dispatch messages (DEVICE_PROFILE,
// MODEL_*, TASK_*, TILES_BATCH) have been removed along with mDNS discovery.
enum class MessageType : uint16_t {
    // Encrypted handshake. KEY_HELLO is plaintext (carries ephemeral + identity
    // pubkeys + S→C sig); AUTH_PROOF and everything after travel inside
    // EncryptedSession.
    MSG_KEY_HELLO = 0x0007,
    MSG_AUTH_PROOF = 0x0008,
    MSG_AUTH_RESPONSE = 0x0004,

    // One-shot image submit (phone→PC, inside EncryptedSession after pairing).
    // The phone ships compressed input file bytes; the PC decodes, upscales,
    // encodes, and streams the result back.
    MSG_CLIENT_SUBMIT = 0x0500,
    MSG_CLIENT_RESPONSE = 0x0501,
    // PC→phone streamed progress while a CLIENT_SUBMIT is being processed
    // (TaskProgress payload). Keeps traffic flowing during the (potentially
    // minutes-long) upscale so NAT/stateful firewalls cannot evict an idle
    // connection, and lets the phone show real progress with its own ETA.
    // The terminal result is still MSG_CLIENT_RESPONSE.
    MSG_TASK_PROGRESS = 0x0502,
    // PC→phone: continuation result bytes after a MSG_CLIENT_RESPONSE whose
    // encoded result exceeds MAX_NETWORK_PAYLOAD. Results at or below the cap
    // stay in the single RESPONSE frame. Reused in the opposite direction
    // (phone→PC) as the input continuation frames of a chunked CLIENT_SUBMIT
    // (see ClientTaskSubmit).
    MSG_CLIENT_DATA = 0x0503,
    // phone→PC, empty payload: abort the task that is currently running on
    // this session. Valid only while a CLIENT_SUBMIT is being processed (a
    // stray cancel after the response was sent is tolerated and ignored).
    // The PC stops inference at the next tile boundary and answers the task
    // with success=0 / error "canceled"; the session itself stays usable.
    MSG_TASK_CANCEL = 0x0504,

    // Pairing: phone→PC request immediately after the ECDH handshake; PC→phone
    // reply (gated on interactive approval the first time, auto-approved once
    // trusted). Sent inside EncryptedSession, before any CLIENT_SUBMIT.
    MSG_CLIENT_CONNECT_REQUEST = 0x0700,
    MSG_CLIENT_CONNECT_RESPONSE = 0x0701,

    // Shared model library (phone↔PC), one op per connection, same one-shot
    // pattern as CLIENT_SUBMIT: handshake → CONNECT_REQUEST → op frame → reply.
    MSG_MODEL_LIST_REQUEST     = 0x0510,  // phone→PC, empty payload
    MSG_MODEL_LIST_RESPONSE    = 0x0511,  // PC→phone: count + entries
    MSG_MODEL_UPLOAD           = 0x0512,  // phone→PC: header + param + bin
    MSG_MODEL_UPLOAD_RESPONSE  = 0x0513,  // PC→phone: ModelOpResponse
    MSG_MODEL_DOWNLOAD_REQUEST = 0x0514,  // phone→PC: name
    MSG_MODEL_DOWNLOAD_RESPONSE= 0x0515,  // PC→phone: header + param + bin

    // Local serve daemon (Unix domain socket). Separate range so the daemon's
    // protocol can evolve independently of the TCP protocol.
    MSG_SERVE_REQUEST = 0x0601,   // client→daemon: upscale request
    MSG_SERVE_RESPONSE = 0x0602,  // daemon→client: [ServeResponse][leading bytes]
    MSG_SERVE_DATA = 0x0603,      // daemon→client: continuation image bytes
    // daemon→client: tile progress while a request is being processed, so the
    // client can render the same live progress line the inline path shows.
    // Sent between MSG_SERVE_REQUEST and MSG_SERVE_RESPONSE.
    MSG_SERVE_PROGRESS = 0x0604,
};

struct MessageHeader {
    uint32_t magic = 0x53534358;
    MessageType type;
    uint32_t payload_length;
    uint32_t checksum;
};

// First handshake message (plaintext). Sent by both client (sig zeroed) and
// server (sig = Ed25519 detached over the transcript c_eph||c_id||s_eph||s_id).
struct KeyHelloMessage {
    uint8_t eph_pub[32];
    uint8_t id_pub[32];
    uint8_t sig[64];
};

// Second handshake message (encrypted, inside EncryptedSession).
// Client's Ed25519 detached signature over the same transcript.
struct AuthProofMessage {
    uint8_t sig[64];
};

struct AuthResponse {
    uint8_t authenticated;
    char device_id[36];
    uint8_t trusted;  // 0 = first-time (TOFU pending), 1 = already in TrustStore
};

// Fixed-layout mirror of upix::EncoderOptions that rides ClientTaskSubmit
// and ServeRequest. Natural 4-byte alignment, identical on Android arm64 and
// desktop x86_64 (same convention as the structs embedding it).
struct EncoderOptionsWire {
    int32_t png_level = -1;         // -1 = auto (derive from output_quality)
    int32_t jpeg_subsampling = 420;
    int32_t webp_method = -1;       // -1 = auto (libwebp default)
    uint8_t webp_lossless = 0;
    uint8_t bit_depth = 0;          // 0 = Auto, 8 = Bit8, 16 = Bit16
    uint8_t reserved[2] = {0, 0};
    int32_t avif_speed = 6;
    int32_t avif_subsampling = 420;
    int32_t avif_threads = 0;       // 0 = auto (hardware concurrency)
};
static_assert(sizeof(EncoderOptionsWire) == 28);

inline auto to_wire(const EncoderOptions& opts) -> EncoderOptionsWire {
    EncoderOptionsWire w;
    w.png_level = opts.png_level;
    w.jpeg_subsampling = opts.jpeg_subsampling;
    w.webp_method = opts.webp_method;
    w.webp_lossless = opts.webp_lossless ? 1 : 0;
    w.bit_depth = static_cast<uint8_t>(opts.bit_depth);
    w.avif_speed = opts.avif_speed;
    w.avif_subsampling = opts.avif_subsampling;
    w.avif_threads = opts.avif_threads;
    return w;
}

inline auto from_wire(const EncoderOptionsWire& w) -> EncoderOptions {
    EncoderOptions opts;
    opts.png_level = w.png_level;
    opts.jpeg_subsampling = w.jpeg_subsampling;
    opts.webp_method = w.webp_method;
    opts.webp_lossless = w.webp_lossless != 0;
    if (w.bit_depth == 8) {
        opts.bit_depth = BitDepth::Bit8;
    } else if (w.bit_depth == 16) {
        opts.bit_depth = BitDepth::Bit16;
    } else {
        opts.bit_depth = BitDepth::Auto;
    }
    opts.avif_speed = w.avif_speed;
    opts.avif_subsampling = w.avif_subsampling;
    opts.avif_threads = w.avif_threads;
    return opts;
}

// One-shot image submit (phone→PC). Two wire formats, distinguished by the
// submit frame's payload length:
//
//   legacy single frame — payload = sizeof(ClientTaskSubmit) + input bytes
//   chunked (preferred for inputs > ~4MB) — the submit frame carries ONLY
//     the struct (payload == sizeof(ClientTaskSubmit), input_data_length =
//     total input size); the input bytes follow as N MSG_CLIENT_DATA frames
//     (each ≤ CLIENT_DATA_CHUNK_BYTES plaintext, independently AEAD-sealed).
//     The receiver pre-allocates input_data_length and reassembles chunk by
//     chunk, so neither side ever materializes a full plaintext+wire copy
//     of a large input. Old PCs answer a chunked submit with a per-task
//     "truncated"-style error (or drop the connection); the phone then
//     falls back to the legacy single frame.
//
// The phone ships compressed input file bytes; the PC decodes them, so raw
// pixels never cross the radio. output_format/quality tell the PC how to
// encode the upscaled result; `encoder` carries the per-format advanced knobs.
//
// The encoder fields were appended to ClientTaskSubmit/ServeRequest after the
// initial release. Both structs only ever grow at the tail, and receivers
// validate exact frame sizes (payload_length / paths_bytes checks), so a
// version-mismatched pair fails loudly instead of misparsing.
// Fixed-width wire representation of upix::ResizeFilter for ClientTaskSubmit.
enum class ResizeFilterWire : uint32_t {
    Lanczos3 = 0,
    Bicubic = 1,
};

inline auto to_wire_resize_filter(std::string_view name) noexcept -> uint32_t {
    if (name == "bicubic" || name == "Bicubic" || name == "BICUBIC") {
        return static_cast<uint32_t>(ResizeFilterWire::Bicubic);
    }
    return static_cast<uint32_t>(ResizeFilterWire::Lanczos3);
}

inline auto from_wire_resize_filter(uint32_t wire) noexcept -> std::string_view {
    if (wire == static_cast<uint32_t>(ResizeFilterWire::Bicubic)) {
        return "bicubic";
    }
    return "lanczos";
}

struct ClientTaskSubmit {
    char model_name[64];      // empty = PC's first available model
    char input_format[16];    // "jpg"/"png"/"webp"/"avif" (from source mime/name)
    char output_format[16];   // empty -> PC defaults to jpg
    uint32_t tile_size;       // 0 = auto: PC picks via TileSizeOptimizer (cached per model), see coordinator.cpp
    uint32_t tile_overlap;
    uint32_t output_quality;  // 0 -> PC defaults to 90
    uint32_t input_data_length;  // total input bytes (inline OR across DATA chunks)
    EncoderOptionsWire encoder;
    // Tail-appended custom output sizing fields (present when the peer
    // advertises ClientConnectResponse::custom_sizing != 0). Natural 4-byte
    // alignment on arm64 and x86_64. Older peers use the 140-byte prefix
    // (kLegacyClientTaskSubmitSize) with native model scale.
    float output_scale;       // 0.0f = native model scale, or (0, 16]
    uint32_t output_width;    // 0 = auto, or 1..16384
    uint32_t output_height;   // 0 = auto, or 1..16384
    uint32_t resize_filter;   // ResizeFilterWire (0 = lanczos3, 1 = bicubic)
};
inline constexpr size_t kLegacyClientTaskSubmitSize =
    offsetof(ClientTaskSubmit, output_scale);
static_assert(kLegacyClientTaskSubmitSize == 140);
static_assert(sizeof(ClientTaskSubmit) == 156);

// Chunk size for MSG_CLIENT_DATA continuation frames, both directions:
// chunked CLIENT_SUBMIT uploads (phone→PC) and >MAX_NETWORK_PAYLOAD result
// streams (PC→phone). Small enough to bound seal/open working memory at
// ~2x8MB per frame, large enough to amortize the per-frame AEAD + TCP cost.
inline constexpr uint32_t CLIENT_DATA_CHUNK_BYTES = 8u * 1024u * 1024u;

struct ClientTaskResponse {
    uint8_t success;
    char error_message[128];
    uint32_t result_data_length;
};

// Streamed upscale progress (PC→phone). Sent inside the EncryptedSession as
// MSG_TASK_PROGRESS frames between CLIENT_SUBMIT and CLIENT_RESPONSE.
// stage 0 = inference tiles, percent/eta_seconds valid; stage 1 = inference
// done, the PC is encoding the result (percent/eta meaningless). The PC
// computes the ETA from observed tile rate, so the phone gets a real time
// estimate without needing tile internals. The phone drains these (and may
// surface them to the UI) until the terminal CLIENT_RESPONSE.
struct TaskProgress {
    uint32_t stage;           // 0 = tiles, 1 = encoding result
    uint32_t percent;         // 0..100 (stage 0)
    uint32_t eta_seconds;     // estimated seconds remaining (stage 0), else 0
};

// Pairing request: phone→PC immediately after the ECDH handshake succeeds.
// Carries the device's human-readable name and its own fingerprint (so the PC
// can show "Xiaomi ... ABCD1234" in the approval prompt). All frames are
// always encrypted by EncryptedSession; there is no separate stream mode.
struct ClientConnectRequest {
    char device_name[64];
    char fingerprint[17];          // 16 hex chars + NUL
};

// Pairing response: PC→phone.
//   approved  0 = PC denied (phone must disconnect), 1 = allowed
//   trusted   0 = first-time (just approved this session), 1 = already
//             in TrustStore (auto-approved, no prompt shown on PC)
//   avif_*    PC-side AVIF codec availability, probed via the system libavif
//             when the coordinator accepts the connection. The phone gates
//             AVIF input/output on these instead of assuming PC support.
//   pipeline_depth  submit-ahead depth the session tolerates (tail-grown
//             field): d = while task N computes, the handler stages up to
//             d more CLIENT_SUBMITs incl. their MSG_CLIENT_DATA
//             continuations and keeps up to d+1 workers alive, so the phone
//             may keep d tasks uploaded-but-unreceived. 2 = task N's output
//             encode/transfer overlaps with N+1's inference (the GPU no
//             longer idles between images). Receivers use a legacy size
//             floor of 4 bytes; older PCs omit the byte (= no pipelining).
//   custom_sizing  1 = coordinator supports the tail-appended sizing fields
//             in ClientTaskSubmit (output_scale/output_width/output_height/
//             resize_filter). Older PCs omit this byte; the phone falls back
//             to sending kLegacyClientTaskSubmitSize (140 bytes).
struct ClientConnectResponse {
    uint8_t approved;
    uint8_t trusted;
    uint8_t avif_decode;
    uint8_t avif_encode;
    uint8_t pipeline_depth;
    uint8_t custom_sizing;
};
static_assert(sizeof(ClientConnectResponse) == 6);

// ── Shared model library messages ───────────────────────────────────────────
// All structs use natural alignment with fixed-width fields, so the layouts
// match on Android arm64 and desktop x86_64. Variable-size data (file bytes,
// entry arrays) follows the struct contiguously inside the same frame.

// One PC-side model in a MODEL_LIST_RESPONSE.
struct ModelLibraryEntry {
    char name[64];
    uint32_t scale_factor;
    uint64_t total_size;   // param + bin bytes
};

// MODEL_LIST_RESPONSE payload: [ModelListResponse][count * ModelLibraryEntry].
struct ModelListResponse {
    uint32_t count;
};

// MODEL_UPLOAD payload: [ModelUploadRequest][param bytes][bin bytes].
// Files are written flat into the PC models dir as <name>.param / <name>.bin
// so ModelManager derives the model name from the stem alone.
struct ModelUploadRequest {
    char name[64];
    uint32_t scale_factor;
    uint64_t param_size;
    uint64_t bin_size;
};

// Generic op ack (MODEL_UPLOAD_RESPONSE).
struct ModelOpResponse {
    uint8_t success;
    char error[128];
};

// MODEL_DOWNLOAD_REQUEST payload.
struct ModelDownloadRequest {
    char name[64];
};

// MODEL_DOWNLOAD_RESPONSE payload: [ModelDownloadResponse][param][bin].
struct ModelDownloadResponse {
    uint8_t success;
    uint32_t scale_factor;
    uint64_t total_size;
    uint64_t param_size;
    uint64_t bin_size;
    char error[128];
};

// ── Local serve daemon messages ─────────────────────────────────────────────
// The daemon is the whole pipeline: read file → decode → upscale → encode →
// write file. The client sends PATHS plus parameters (both sides run on the
// same host/user — that is what the local unix socket guarantees), and gets
// progress frames + the output path back. No image bytes cross the socket at
// all, so the client's own footprint stays near zero.
struct ServeRequest {
    char model_name[64];     // empty = use daemon's current model; non-empty & different -> lazy reload
    char output_format[16];  // encoder for the result; empty = derive from paths
    int32_t tile_size;       // 0 = auto: daemon substitutes its engine's recommended size
                             // (the same rule the inline CLI path applies), so both paths
                             // produce identical pixels; >0 = use exactly this size
    int32_t tile_overlap;
    int32_t output_quality;  // encoder quality (ProcessingConfig::output_quality)
    uint32_t input_path_length;   // bytes of input path following this struct
    uint32_t output_path_length;  // bytes of output path following this struct; 0 = daemon derives
    EncoderOptionsWire encoder;   // per-format advanced knobs (same fields as ClientTaskSubmit)
    // SR-marker enforcement (docs/SPEC-frontends.md §1 S4): the skip is a core
    // invariant executed by the daemon, not a CLI courtesy. Tail fields per the
    // §4 evolution rule: append-only, daemon zero-fills a missing tail from a
    // same-repo older client (frame is sizeof - 8).
    uint8_t force;           // 1 = re-process SR-marked inputs (CLI --force)
    uint8_t reserved[7];     // keep zero on send
    // payload: [input_path bytes][output_path bytes] — no NUL terminators.
};
static_assert(sizeof(ServeRequest) - offsetof(ServeRequest, force) == 8,
              "legacy-tail tolerance in daemon.cpp assumes an 8-byte tail");

struct ServeResponse {
    int32_t ok;              // 1 = success, 0 = error
    int32_t width;
    int32_t height;
    int32_t channels;
    uint32_t out_path_length;  // bytes of output path following this struct
    char error[128];
    char model_name[64];     // model actually used (daemon's choice when request
                             // named none) — reflected in the derived output name
    // §4 tail: a same-repo older daemon omits these 8 bytes (its frame is
    // sizeof - 8 + path bytes); clients zero-fill. skipped=1 means the input
    // carried an SR marker and force was not set — success, no output written.
    int32_t skipped;
    int32_t reserved0;
    // payload on success: [output path bytes]
};
static_assert(sizeof(ServeResponse) - offsetof(ServeResponse, skipped) == 8,
              "legacy-tail tolerance in clients assumes an 8-byte tail");

// MSG_SERVE_PROGRESS payload. stage 0: tile progress (the counters mirror
// ProcessingProgress so the client can rebuild its usual "42% (7/169, ETA)"
// line). stage 1: inference done, the daemon is encoding — lets the client
// label the post-100% wait instead of going silent.
struct ServeProgress {
    uint32_t completed_tiles;
    uint32_t total_tiles;
    uint32_t stage;          // 0 = tiles, 1 = encoding
};

class Protocol {
public:
    static constexpr uint32_t MAGIC = 0x53534358;
    // magic[4] type[2] payload_length[4] checksum[4], little-endian.
    static constexpr size_t HEADER_SIZE = 14;

    static auto serialize(const MessageHeader& header, const void* payload)
        -> std::vector<uint8_t>;

    static auto parse_header(std::span<const uint8_t> data)
        -> std::optional<MessageHeader>;

    // Integrity contract, inverse of serialize(): CRC32 over the whole
    // plaintext frame — the 14-byte header with the checksum slot zeroed,
    // followed by the payload — compared against the slot value. Enforced on
    // the serve daemon path (plaintext AF_UNIX frames). Encrypted frames
    // carry checksum 0 and MUST NOT be verified here: a plaintext CRC over
    // ciphertext would leak bytes, and Poly1305 already covers integrity.
    static auto verify_frame(const uint8_t* header /* HEADER_SIZE bytes */,
                             const void* payload, size_t payload_size) -> bool;

    static auto compute_checksum(const void* data, size_t size) -> uint32_t;
};

}
