#include "core/serve/daemon.hpp"
#include "utils/platform.hpp"

#include "core/engine.hpp"
#include "core/config.hpp"
#include "core/engine_setup.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/model_manager.hpp"
#include "core/tile_processor.hpp"
#include "core/tile_types.hpp"
#include "core/distributed/protocol.hpp"
#include "utils/image.hpp"
#include "utils/exif.hpp"
#include "utils/logger.hpp"
#include "utils/local_socket.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
#include <optional>
#ifndef _WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>
#include <expected>

#include "utils/sr_marker.hpp"

namespace upix {

namespace {

// Path length cap for the path-driven request (client sends absolute paths).
constexpr uint32_t MAX_SERVE_PATH_BYTES = 4096u;

// Payload can never legitimately exceed the fixed struct plus both capped
// paths. Without this bound, a corrupt or hostile client declares a ~4 GB
// payload_length and the vector below either OOMs the daemon or throws an
// uncaught bad_alloc inside the connection thread (→ terminate).
constexpr uint32_t MAX_SERVE_PAYLOAD_BYTES =
    static_cast<uint32_t>(sizeof(ServeRequest)) + 2u * MAX_SERVE_PATH_BYTES;

// Fixed-width wire fields are not guaranteed NUL-terminated; std::string
// construction from a bare char* would read past the struct. Copy with an
// explicit bound instead (portable across glibc/macOS/Windows without ::strnlen).
auto bounded_string(const char* src, size_t capacity) -> std::string {
    const void* nul = std::memchr(src, '\0', capacity);
    const size_t len = nul ? static_cast<size_t>(static_cast<const char*>(nul) - src)
                           : capacity;
    return {src, len};
}

// Write a framed message (header + payload) over a LocalSocket. serialize()
// computes the whole-frame checksum itself; anything set on h.checksum here
// would be overwritten.
auto send_via(LocalSocket& sock, MessageType type, const void* payload, size_t len)
    -> bool {
    MessageHeader h{};
    h.magic = Protocol::MAGIC;
    h.type = type;
    h.payload_length = static_cast<uint32_t>(len);
    auto buf = Protocol::serialize(h, payload);
    return sock.send_all(buf.data(), buf.size()).has_value();
}

// Send a simple error response for serve requests
auto send_serve_error(LocalSocket& sock, const char* message) -> void {
    ServeResponse r{};
    r.ok = 0;
    std::strncpy(r.error, message, sizeof(r.error) - 1);
    send_via(sock, MessageType::MSG_SERVE_RESPONSE, &r, sizeof(r));
}

// SR-marked input and force not set (docs/SPEC-frontends.md §1 S4): success
// with no output — the caller treats it like the CLI's marker skip (exit 0,
// no file written).
auto send_serve_skipped(LocalSocket& sock) -> void {
    ServeResponse r{};
    r.ok = 1;
    r.skipped = 1;
    send_via(sock, MessageType::MSG_SERVE_RESPONSE, &r, sizeof(r));
}

// Steady-clock ms — shared clock for the idle-timeout bookkeeping.
auto steady_now_ms() -> int64_t {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// RAII: one live connection. Refreshes last_active_ms_, decrements
// active_conns_, and wakes the accept loop when active_conns_ drops to zero
// so ServeDaemon::run() switches from infinite wait to the idle-exit deadline.
struct ConnGuard {
    std::atomic<int>& conns;
    std::atomic<int64_t>& last_active;
    LocalServer* server;
    ~ConnGuard() {
        last_active.store(steady_now_ms());
        if (conns.fetch_sub(1) == 1 && server != nullptr) {
            server->wake();
        }
    }
};

// Accessor subclass: StreamSocket keeps its handle protected with no public
// getter, but teardown needs it to wake a connection whose thread is blocked
// in recv()/ReadFile(). (Calling close() from another thread would deadlock on
// the rx lock, which receive_all holds across the blocking read.) Legal C++:
// a derived class may read protected base members through its own objects.
class ConnSock : public LocalSocket {
public:
    explicit ConnSock(LocalSocket&& s) : LocalSocket(std::move(s)) {}
    [[nodiscard]] auto handle() const -> intptr_t { return LocalSocket::handle(); }
};

// Scoped per-request progress pump: inference publishes latest tile counters
// through lock-free atomics (matching Coordinator::ClientTaskRun) while a
// dedicated jthread sends MSG_SERVE_PROGRESS frames independently of
// engine_mutex_. Declared outside the engine_mutex_ lock guard so the lock is
// always released before joining the pump, and joined before stage-1 / error /
// terminal ServeResponse frames to preserve strict wire ordering.
class ProgressPump {
public:
    ProgressPump(LocalSocket& sock, const std::atomic<bool>& cancel)
        : sock_(sock), cancel_(cancel) {
        thread_ = std::jthread([this]() { run(); });
    }

    ~ProgressPump() { stop_and_join(); }

    ProgressPump(const ProgressPump&) = delete;
    ProgressPump& operator=(const ProgressPump&) = delete;

    void publish(uint32_t completed, uint32_t total) noexcept {
        completed_tiles_.store(completed, std::memory_order_relaxed);
        total_tiles_.store(total, std::memory_order_relaxed);
        progress_seq_.fetch_add(1, std::memory_order_release);
        wake_seq_.fetch_add(1, std::memory_order_release);
        wake_seq_.notify_one();
    }

    void stop_and_join() noexcept {
        if (!thread_.joinable()) return;
        done_.store(true, std::memory_order_release);
        wake_seq_.fetch_add(1, std::memory_order_release);
        wake_seq_.notify_one();
        thread_.join();
    }

private:
    void run() {
        uint64_t sent_pseq = 0;
        uint64_t seen_wake = 0;
        while (true) {
            uint64_t cur_wake = wake_seq_.load(std::memory_order_acquire);
            while (cur_wake == seen_wake &&
                   progress_seq_.load(std::memory_order_acquire) == sent_pseq &&
                   !done_.load(std::memory_order_acquire) &&
                   !cancel_.load(std::memory_order_acquire)) {
                wake_seq_.wait(cur_wake, std::memory_order_acquire);
                cur_wake = wake_seq_.load(std::memory_order_acquire);
            }
            seen_wake = cur_wake;

            if (cancel_.load(std::memory_order_acquire)) {
                break;
            }

            const uint64_t cur_pseq = progress_seq_.load(std::memory_order_acquire);
            if (cur_pseq != sent_pseq) {
                sent_pseq = cur_pseq;
                ServeProgress msg{};
                msg.completed_tiles =
                    completed_tiles_.load(std::memory_order_relaxed);
                msg.total_tiles =
                    total_tiles_.load(std::memory_order_relaxed);
                msg.stage = 0;
                if (!send_via(sock_, MessageType::MSG_SERVE_PROGRESS,
                              &msg, sizeof(msg))) {
                    // Socket write failed (timeout, peer closed, or shutdown
                    // wake): stop pumping further progress frames.
                    break;
                }
                continue;
            }

            if (done_.load(std::memory_order_acquire)) {
                break;
            }
        }
    }

    LocalSocket& sock_;
    const std::atomic<bool>& cancel_;
    std::atomic<uint32_t> completed_tiles_{0};
    std::atomic<uint32_t> total_tiles_{0};
    std::atomic<uint64_t> progress_seq_{0};
    std::atomic<uint64_t> wake_seq_{0};
    std::atomic<bool> done_{false};
    std::jthread thread_;
};

} // namespace

ServeDaemon::ServeDaemon()
    : engine_slot_(
          []() { return initialize_engine(SetupDevice::GPU); },
          EngineIdlePolicy(EngineIdlePolicy::idle_timeout_from_env())) {}

ServeDaemon::~ServeDaemon() {
    stop();
    if (server_) server_->stop();
    // Join connection threads before engine_slot_/processor_ (members below)
    // are destroyed, so no thread can touch them after teardown.
    drain_connections();
    gpu_reaper_handle_.reset();
}

void ServeDaemon::set_engine_idle_timeout(std::chrono::seconds idle_timeout) {
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        engine_slot_.set_policy(EngineIdlePolicy(idle_timeout));
    }
    if (idle_timeout.count() > 0) {
        LOG_INFO("Daemon", "Engine idle release enabled ({}s of inactivity)",
                 idle_timeout.count());
    } else {
        LOG_INFO("Daemon",
                 "Engine idle release disabled: the local engine stays warm for "
                 "the daemon lifetime");
    }
}

auto ServeDaemon::engine_idle_timeout() const -> std::chrono::seconds {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    return engine_slot_.policy().idle_timeout();
}

void ServeDaemon::set_engine_factory(IdleEngineSlot::Factory factory) {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    engine_slot_.set_factory(std::move(factory));
    custom_engine_factory_ = true;
}

bool ServeDaemon::has_engine() const {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    return engine_slot_.has_engine();
}

bool ServeDaemon::release_engine_if_idle() {
    std::lock_guard<std::mutex> lk(engine_mutex_);
    if (active_conns_.load() != 0) {
        return false;
    }
    if (!engine_slot_.release_if_idle(std::chrono::steady_clock::now())) {
        return false;
    }
    const std::string previous_model = loaded_model_name_;
    loaded_model_name_.clear();
    processor_.reset();
    trim_process_memory();
    LOG_INFO("Daemon",
             "Released idle local engine: model '{}' unloaded after {}s without a "
             "request ({} instantiation(s) so far); the next request re-creates it",
             previous_model.empty() ? "(none)" : previous_model,
             engine_slot_.policy().idle_timeout().count(), engine_slot_.created());
    return true;
}

auto ServeDaemon::start(const std::string& socket_path,
                        const std::string& models_dir,
                        const std::string& model_name,
                        ServeDevice device,
                        std::string* err_out,
                        int gpu_id) -> int {
    if (err_out) err_out->clear();
    device_ = device;
    gpu_id_ = (device == ServeDevice::GPU && gpu_id >= 0) ? gpu_id : -1;
    socket_path_ = socket_path;

    // ── Model scan + selection before engine init ───────────────────────────
    const std::string resolved_models_dir =
        models_dir.empty() ? std::string("./models") : models_dir;
    auto models = std::make_unique<ModelManager>();
    models->set_models_directory(resolved_models_dir);
    auto scan = models->scan_models();
    if (!scan) {
        const std::string err = "model scan failed: " + scan.error().message;
        LOG_ERROR("Daemon", "{}", err);
        if (err_out) *err_out = err;
        return 2;
    }
    if (scan->empty()) {
        const std::string err = "no models found in: " + resolved_models_dir;
        LOG_ERROR("Daemon", "{}", err);
        if (err_out) *err_out = err;
        return 2;
    }
    const auto& scanned = models->available_models();
    const ModelInfo* selected = nullptr;
    if (model_name.empty()) {
        selected = &scanned.front();
    } else {
        selected = ModelManager::find_model(scanned, model_name);
        if (!selected) {
            const std::string err = "model not found: " + model_name;
            LOG_ERROR("Daemon", "{}", err);
            if (err_out) *err_out = err;
            return 2;
        }
    }

    // ── Engine init + initial model load via IdleEngineSlot ─────────────────
    const SetupDevice setup_dev =
        device == ServeDevice::GPU ? SetupDevice::GPU : SetupDevice::CPU;
    const int target_gpu_id = gpu_id_;
    int initial_scale = 0;
    {
        std::lock_guard<std::mutex> lk(engine_mutex_);
        if (!custom_engine_factory_) {
            engine_slot_.set_factory([setup_dev, target_gpu_id]() {
                return initialize_engine(setup_dev, target_gpu_id);
            });
        }
        auto acquired = engine_slot_.acquire(std::chrono::steady_clock::now());
        if (!acquired) {
            LOG_ERROR("Daemon", "{}", acquired.error());
            if (err_out) *err_out = acquired.error();
            return 2;
        }
        Engine& engine = **acquired;
        auto load = engine.load_model(
            selected->param_path.string(),
            selected->bin_path.string()
        );
        if (!load) {
            const std::string err = "model load failed: " + load.error().message;
            LOG_ERROR("Daemon", "{}", err);
            engine_slot_.reset();
            if (err_out) *err_out = err;
            return 2;
        }
        loaded_model_name_ = selected->name;
        models_ = std::move(models);
        processor_ = std::make_unique<TileProcessor>();
        initial_scale = engine.get_scale_factor();
        {
            std::lock_guard<std::mutex> meta_lk(model_meta_mutex_);
            cached_model_name_ = loaded_model_name_;
            cached_model_scale_ = initial_scale;
        }
        note_gpu_activity();
    }

    // ── Bind the socket ─────────────────────────────────────────────────────
    // Create the parent directory first (e.g. ~/.cache/upix/); LocalServer
    // only creates/unlinks the socket file itself.
    {
        std::error_code ec;
        std::filesystem::path p(socket_path_);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path(), ec);
        }
    }
    server_ = std::make_unique<LocalServer>();
    auto listen_res = server_->listen(socket_path_);
    if (!listen_res) {
        {
            std::lock_guard<std::mutex> lk(engine_mutex_);
            engine_slot_.reset();
            processor_.reset();
            loaded_model_name_.clear();
        }
        const std::string listen_err =
            "socket listen failed at " + socket_path_ + ": " + listen_res.error().message;
        LOG_ERROR("Daemon", "{}", listen_err);
        if (err_out) *err_out = listen_err;
        return 7;
    }

    gpu_reaper_handle_ = GpuDeepIdleReaper::acquire();

    LOG_INFO("Daemon", "daemon ready: socket={} model={} scale={} device={} gpu_id={} pid={}",
             socket_path_, loaded_model_name_, initial_scale,
             device == ServeDevice::GPU ? "GPU" : "CPU", gpu_id_, current_pid());
    LOG_INFO("Daemon", "`upix <image>` will now reuse this warm engine");
    return 0;
}

auto ServeDaemon::ensure_model_loaded(const std::string& model_name) -> int {
    // Caller already holds engine_mutex_.
    const bool had_engine = engine_slot_.has_engine();
    note_gpu_activity();
    auto acquired = engine_slot_.acquire(std::chrono::steady_clock::now());
    if (!acquired) {
        LOG_ERROR("Daemon", "{}", acquired.error());
        return 1;
    }
    Engine& engine = **acquired;
    if (!processor_) {
        processor_ = std::make_unique<TileProcessor>();
    }
    if (!had_engine) {
        LOG_INFO("Daemon", "Local engine ready on {}",
                 engine.current_device() == DeviceType::GPU_VULKAN ? "GPU" : "CPU");
    }
    std::string target = model_name;
    if (target.empty() && loaded_model_name_.empty()) {
        std::lock_guard<std::mutex> meta_lk(model_meta_mutex_);
        target = cached_model_name_;
    }
    if (!switch_model(engine, *models_, loaded_model_name_, target, "Daemon")) {
        return 1;
    }
    std::lock_guard<std::mutex> meta_lk(model_meta_mutex_);
    cached_model_name_ = loaded_model_name_;
    cached_model_scale_ = engine.get_scale_factor();
    return 0;
}

auto ServeDaemon::current_loaded_model_meta() const
    -> std::pair<std::string, int> {
    std::lock_guard<std::mutex> meta_lk(model_meta_mutex_);
    return {cached_model_name_, cached_model_scale_};
}

auto ServeDaemon::handle_client(std::unique_ptr<LocalSocket> sock,
                                const std::atomic<bool>& cancel) -> void {
    // sock owns the fd; closed exactly once on return. The guard keeps the
    // idle-timeout accounting truthful for this connection's whole lifetime.
    ConnGuard conn{active_conns_, last_active_ms_, server_.get()};
    try {
        handle_client_inner(sock, cancel);
    } catch (const std::exception& e) {
        LOG_ERROR("Daemon", "request failed with exception: {}", e.what());
        try {
            send_serve_error(*sock, "internal error (see daemon log)");
        } catch (...) {}  // the client may be gone; nothing left to do
    } catch (...) {
        try {
            send_serve_error(*sock, "internal error (see daemon log)");
        } catch (...) {}
    }
}

auto ServeDaemon::handle_client_inner(std::unique_ptr<LocalSocket>& sock,
                                      const std::atomic<bool>& cancel)
    -> void {
    // Bound every read AND write on this connection. Without this, a client
    // that connects and sends nothing parks its thread in receive_all()
    // forever (the idle timeout then never fires), and a client that stops
    // draining would park its per-connection progress pump / response write
    // indefinitely. 30 s is far beyond any legitimate request/response gap on
    // a local socket.
    constexpr int kServeIoTimeoutMs = 30 * 1000;
    sock->set_timeout(kServeIoTimeoutMs);

    // ── 1. Read request header ──────────────────────────────────────────────
    std::vector<uint8_t> hdr_buf(Protocol::HEADER_SIZE);
    if (!sock->receive_all(hdr_buf.data(), hdr_buf.size())) {
        LOG_DEBUG("Daemon", "conn: EOF/err before header");
        return;
    }
    auto parsed = Protocol::parse_header(hdr_buf);
    if (!parsed || parsed->type != MessageType::MSG_SERVE_REQUEST ||
        // §4 of docs/SPEC-frontends.md: a same-repo older client sends the
        // struct without the 8-byte force tail — accept it and zero-fill.
        parsed->payload_length < sizeof(ServeRequest) - 8 ||
        parsed->payload_length > MAX_SERVE_PAYLOAD_BYTES) {
        // Malformed: send a minimal error response and bail.
        LOG_DEBUG("Daemon", "conn: header rejected (type/plen)");
        send_serve_error(*sock, "expected MSG_SERVE_REQUEST");
        return;
    }
    LOG_DEBUG("Daemon", "conn: header ok plen={}", parsed->payload_length);

    // ── 2. Read payload = [ServeRequest][input path][output path] ───────────
    std::vector<uint8_t> req_buf(parsed->payload_length);
    if (!sock->receive_all(req_buf.data(), req_buf.size())) {
        LOG_DEBUG("Daemon", "conn: EOF/err before payload");
        return;
    }
    ServeRequest req{};
    const size_t req_bytes = std::min(req_buf.size(), sizeof(req));
    std::memcpy(&req, req_buf.data(), req_bytes);
    if (req_bytes < sizeof(req)) {
        req.force = 0;
        std::memset(req.reserved, 0, sizeof(req.reserved));
    }

    // Plaintext frames enforce the header checksum (encrypted frames carry 0
    // and rely on Poly1305 instead — they never appear on this socket).
    // Reject before touching the payload: a mismatch means corruption or a
    // non-upix writer on the socket path.
    if (!Protocol::verify_frame(hdr_buf.data(), req_buf.data(), req_buf.size())) {
        LOG_DEBUG("Daemon", "conn: frame checksum mismatch");
        send_serve_error(*sock, "frame checksum mismatch");
        return;
    }

    const size_t paths_bytes = static_cast<size_t>(req.input_path_length) +
                               req.output_path_length;
    if (paths_bytes != req_buf.size() - req_bytes ||
        req.input_path_length == 0 ||
        req.input_path_length > MAX_SERVE_PATH_BYTES ||
        req.output_path_length > MAX_SERVE_PATH_BYTES) {
        send_serve_error(*sock, "malformed request paths");
        return;
    }
    const char* base = reinterpret_cast<const char*>(req_buf.data() + req_bytes);
    const std::string input_path(base, req.input_path_length);
    const std::string output_path(base + req.input_path_length, req.output_path_length);
    req_buf.clear();
    req_buf.shrink_to_fit();

    // A client-named output format must be validated BEFORE the (possibly
    // minutes-long) inference: an unsupported value would otherwise burn a
    // full upscale and then die in the encoder. Empty = derive from paths.
    const std::string req_model = bounded_string(req.model_name,
                                                 sizeof(req.model_name));
    const std::string req_fmt = bounded_string(req.output_format,
                                               sizeof(req.output_format));
    if (!req_fmt.empty() &&
        !is_supported_output_format(normalize_output_format(req_fmt))) {
        send_serve_error(*sock,
                         ("unsupported output format: " + req_fmt).c_str());
        return;
    }

#ifndef _WIN32
    // FIFOs (and sockets) as input would block a connection thread inside
    // file I/O with no deadline — request_stop/::shutdown in teardown cannot
    // unblock it, so a single request could hang `daemon stop` forever.
    // Character devices (/dev/null, /dev/zero) read 0 bytes and fail cleanly,
    // so they stay allowed.
    {
        struct stat st{};
        if (::stat(input_path.c_str(), &st) == 0 &&
            (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))) {
            send_serve_error(*sock,
                             "load failed: refusing fifo/socket input");
            return;
        }
    }
#endif

    // ── 3. Full hot-path pipeline: read → decode → upscale → encode → write.
    // The client never touches image bytes; its own footprint stays near zero.
    // Bytes are read once and shared by the EXIF orientation sniff and the
    // decode (same split as Image::load): portrait JPEGs are baked upright
    // right after decode, matching the inline and remote paths.
    auto raw = Image::load_raw(input_path);
    if (!raw) {
        send_serve_error(*sock, ("load failed: " + raw.error().message).c_str());
        return;
    }
    // ── Already-super-resolved guard (docs/SPEC-frontends.md §1 S4) ─────────
    // The skip is a core invariant executed here, not a CLI courtesy: every
    // protocol client (desktop now, whatever next) gets the CLI's idempotent
    // re-run semantics. raw is already in hand — the check costs nothing.
    if (!req.force) {
        std::string target_model = req_model;
        if (target_model.empty()) {
            target_model = current_loaded_model_meta().first;
        }
        if (auto marker = sr_marker::probe(raw->data(), raw->size())) {
            if (sr_marker::matches_model(*marker, target_model)) {
                LOG_INFO("Daemon",
                         "Skipped (already super-resolved by this tool): {} "
                         "[model={} scale={}x ts={}]",
                         input_path, marker->model, marker->scale, marker->ts);
                send_serve_skipped(*sock);
                return;
            }
            LOG_INFO("Daemon",
                     "Re-processing with {} (previously super-resolved with {}): {}",
                     target_model, marker->model, input_path);
        }
    }
    const int exif_orientation =
        exif::parse_jpeg_exif_orientation(raw->data(), raw->size());
    auto img_res = Image::load_from_memory(
        std::filesystem::path(input_path).extension().string(), *raw);
    raw->clear();
    raw->shrink_to_fit();
    if (!img_res) {
        send_serve_error(*sock, ("load failed: " + img_res.error().message).c_str());
        return;
    }
    Image& image = img_res.value();
    if (image.size() == 0) {
        send_serve_error(*sock, "decoded image is empty");
        return;
    }
    if (exif_orientation != 1 &&
        exif::autorotate_image(image, exif_orientation)) {
        LOG_INFO("Daemon", "applied EXIF orientation {}", exif_orientation);
    }
    ImageMetadata input_metadata = std::move(image.metadata());

    const int in_w = image.width();
    const int in_h = image.height();
    const int in_ch = image.channels();
    const EncoderOptions req_encoder = from_wire(req.encoder);
    bool use_u16_pipeline = image.is_16bit();
    int out_w = 0, out_h = 0;
    int used_scale = 0;
    std::string used_model;
    std::filesystem::path final_path;
    std::string sr_xmp;
    std::unique_ptr<StreamingImageEncoder> stream_encoder;
    Image out_image;

    // Resolve output path, create directories, build XMP, and open the
    // streaming encoder (or allocate the fallback Image) outside engine_mutex_
    // so disk I/O and buffer allocation never block waiting clients.
    ProcessingConfig out_cfg;
    out_cfg.output_format = req_fmt;
    std::string prepared_model;
    int prepared_scale = 0;

    auto prepare_output = [&](const std::string& model_name, int scale) -> std::string {
        const std::filesystem::path eff_out = [&]() -> std::filesystem::path {
            if (!output_path.empty()) return output_path;
            std::filesystem::path in(input_path);
            std::string ext = in.extension().string();
            if (!is_supported_output_format(normalize_output_format(
                    ext.empty() ? "" : ext.substr(1)))) {
                ext = ".png";
            }
            return in.parent_path() /
                   (in.stem().string() + "_" +
                    sanitize_model_for_filename(model_name) + ext);
        }();
        final_path = resolve_output_path(eff_out, out_cfg);
        const std::string out_format =
            infer_format_from_extension(final_path.string());
        use_u16_pipeline =
            image.is_16bit() ||
            (req_encoder.bit_depth == BitDepth::Bit16 &&
             format_supports_16bit(out_format));

        // 64-bit math, then range-check before narrowing: an overflowed int
        // would size the output Image from a bogus (often negative → huge)
        // value. Mirrors the coordinator's/CLI's guard on the same product.
        const int64_t out_w64 = static_cast<int64_t>(in_w) * scale;
        const int64_t out_h64 = static_cast<int64_t>(in_h) * scale;
        const uint64_t bytes_per_pixel =
            static_cast<uint64_t>(std::max(1, in_ch)) *
            static_cast<uint64_t>(use_u16_pipeline ? 2 : 1);
        const bool size_overflow =
            out_w64 > 0 && out_h64 > 0 &&
            static_cast<uint64_t>(out_w64) >
                std::numeric_limits<size_t>::max() /
                    (static_cast<uint64_t>(out_h64) * bytes_per_pixel);
        if (out_w64 <= 0 || out_h64 <= 0 ||
            out_w64 > std::numeric_limits<int>::max() ||
            out_h64 > std::numeric_limits<int>::max() || size_overflow) {
            LOG_ERROR("Daemon", "Upscaled output out of range: {}x{} at {}x",
                      in_w, in_h, scale);
            return "upscaled output out of range";
        }
        out_w = static_cast<int>(out_w64);
        out_h = static_cast<int>(out_h64);

        if (!final_path.parent_path().empty()) {
            std::error_code ec;
            std::filesystem::create_directories(final_path.parent_path(), ec);
        }
        sr_xmp = sr_marker::build_xmp(
            model_name, scale, static_cast<int64_t>(std::time(nullptr)));

        stream_encoder.reset();
        out_image = Image{};
        const bool skip_stream_for_bit_depth =
            (req_encoder.bit_depth == BitDepth::Bit16 &&
             !format_supports_16bit(out_format)) ||
            (use_u16_pipeline && req_encoder.bit_depth == BitDepth::Bit8);
        const bool can_stream_format =
            use_u16_pipeline
                ? (out_format == "png")
                : (out_format == "png" || out_format == "jpg" || out_format == "jpeg");
        if (!skip_stream_for_bit_depth && can_stream_format) {
            stream_encoder = StreamingImageEncoder::open(
                final_path, out_format, out_w, out_h, in_ch,
                static_cast<int>(req.output_quality), sr_xmp,
                req_encoder, input_metadata,
                use_u16_pipeline ? 16 : 8);
        }
        if (!stream_encoder) {
            out_image = Image(out_w, out_h, in_ch, use_u16_pipeline ? 16 : 8);
        }
        prepared_model = model_name;
        prepared_scale = scale;
        return {};
    };

    std::string predicted_model;
    int predicted_scale = 0;
    if (!req_model.empty()) {
        if (auto info = models_->get_model(req_model)) {
            predicted_model = req_model;
            predicted_scale = info->scale_factor;
        }
    } else {
        std::tie(predicted_model, predicted_scale) = current_loaded_model_meta();
    }
    if (!predicted_model.empty() && predicted_scale > 0) {
        std::string prep_err = prepare_output(predicted_model, predicted_scale);
        if (!prep_err.empty()) {
            send_serve_error(*sock, prep_err.c_str());
            return;
        }
    }

    std::string engine_error;
    // Declared outside engine_mutex_ so inference releases the lock before the
    // connection thread signals and joins the progress pump.
    ProgressPump progress_pump(*sock, cancel);
    {
        std::unique_lock<std::mutex> lk(engine_mutex_);
        std::string target_req_model = req_model;
        while (true) {
            if (ensure_model_loaded(target_req_model) != 0) {
                engine_error = "model load failed";
                break;
            }
            Engine* engine = engine_slot_.engine();
            used_scale = engine->get_scale_factor();
            used_model = loaded_model_name_;
            if (used_model == prepared_model && used_scale == prepared_scale) {
                break;
            }
            // A concurrent model switch changed the loaded model/scale (or
            // pre-lock metadata was unavailable): unlock before running disk
            // setup / encoder open, then re-lock and verify.
            const std::string needed_model = used_model;
            const int needed_scale = used_scale;
            lk.unlock();
            std::string prep_err = prepare_output(needed_model, needed_scale);
            if (!prep_err.empty()) {
                engine_error = std::move(prep_err);
                break;
            }
            target_req_model = needed_model;
            lk.lock();
        }

        if (engine_error.empty()) {
            Engine& engine = *engine_slot_.engine();
            TileConfig tc;
            // Wire tile/overlap are clamped to the same envelope ProcessingConfig
            //::validate enforces on CLI configs (tile ≤ 2048, overlap ≤ tile/2).
            // A hostile overlap ≥ tile would degenerate the grid to step=1 — tens
            // of thousands of full-size tiles on one request (hours of engine
            // time); a huge tile turns a large input into a single giant forward.
            if (req.tile_size > 0) {
                tc.tile_size = std::clamp(req.tile_size, 1, 2048);
            } else {
                // tile_size 0 = "auto": the client didn't pin a size, so apply the
                // same engine recommendation the inline path uses (cmd_process's
                // `!tile_size_explicit && !auto_tile` branch) — keeps daemon-delegated
                // and inline output byte-identical without the client needing its own
                // engine to ask.
                tc.tile_size = engine.get_recommended_tile_size();
            }
            tc.overlap = std::clamp(
                static_cast<int32_t>(req.tile_overlap), 0, tc.tile_size / 2);
            tc.batch_size = 1;

            // Publish whole-percent tile progress through lock-free atomics;
            // progress_pump writes MSG_SERVE_PROGRESS off the engine lock so a
            // stalled reader cannot block waiting clients.
            int last_published_pct = -1;
            auto progress_sink = [&](const ProcessingProgress& prog) {
                const int pct = static_cast<int>(prog.percentage());
                if (pct == last_published_pct) return;
                last_published_pct = pct;
                progress_pump.publish(
                    static_cast<uint32_t>(prog.completed_tiles),
                    static_cast<uint32_t>(prog.total_tiles));
            };
            std::expected<void, TileProcessorError> res;
            if (use_u16_pipeline) {
                RowBandSinkU16 row_band_sink;
                if (stream_encoder) {
                    row_band_sink = [enc = stream_encoder.get()](int y0, int rows, const uint16_t* data) {
                        enc->write_rows_u16(y0, rows, data);
                    };
                }
                res = processor_->process_image_u16_multipass(
                    image, out_image, engine, tc, /*double_upscale=*/false,
                    progress_sink, cancel, std::move(row_band_sink));
            } else {
                RowBandSink row_band_sink;
                if (stream_encoder) {
                    row_band_sink = [enc = stream_encoder.get()](int y0, int rows, const uint8_t* data) {
                        enc->write_rows(y0, rows, data);
                    };
                }
                res = processor_->process_image_u8(
                    image.data(), stream_encoder ? nullptr : out_image.data(),
                    in_w, in_h, in_ch,
                    engine, tc, progress_sink, cancel, /*enable_alpha_bicubic=*/true,
                    std::move(row_band_sink));
            }
            engine_slot_.touch(std::chrono::steady_clock::now());
            note_gpu_activity();
            if (!res) {
                engine_error = "inference failed: " + res.error().message;
            }
        }
    }
    // Join the progress pump after releasing engine_mutex_ and before sending
    // any error, stage-1 progress, or terminal ServeResponse frame.
    progress_pump.stop_and_join();

    if (!engine_error.empty()) {
        send_serve_error(*sock, engine_error.c_str());
        return;
    }
    // Release decoded input frame before waiting on tail encode / publish.
    image = Image{};

    // Tell the client inference is over and the encode (which can take a
    // couple of seconds for avif) is starting, so it can label the wait.
    ServeProgress enc_msg{};
    enc_msg.completed_tiles = 0;
    enc_msg.total_tiles = 0;
    enc_msg.stage = 1;
    (void)send_via(*sock, MessageType::MSG_SERVE_PROGRESS, &enc_msg, sizeof(enc_msg));

    // ── 4. Finalize / encode + write (outside engine_mutex_).
    std::expected<void, ImageError> save_res;
    if (stream_encoder) {
        save_res = stream_encoder->finish();
        stream_encoder.reset();
    } else {
        save_res = out_image.save(final_path,
                                  static_cast<int>(req.output_quality), sr_xmp,
                                  req_encoder, input_metadata);
    }
    if (!save_res) {
        send_serve_error(*sock, ("save failed: " + save_res.error().message).c_str());
        return;
    }
    LOG_INFO("Daemon", "served {}x{} -> {}x{} => {}",
             in_w, in_h, out_w, out_h, final_path.string());

    // ── 5. Response: [ServeResponse][output path]. No image bytes follow —
    // the daemon already wrote the file.
    ServeResponse resp{};
    resp.ok = 1;
    resp.width = out_w;
    resp.height = out_h;
    resp.channels = in_ch;
    const std::string out_str = final_path.string();
    resp.out_path_length = static_cast<uint32_t>(out_str.size());
    // Report the model actually used — see used_model above.
    std::strncpy(resp.model_name, used_model.c_str(), sizeof(resp.model_name) - 1);
    std::vector<uint8_t> head(sizeof(resp) + out_str.size());
    std::memcpy(head.data(), &resp, sizeof(resp));
    std::memcpy(head.data() + sizeof(resp), out_str.data(), out_str.size());
    send_via(*sock, MessageType::MSG_SERVE_RESPONSE, head.data(), head.size());
}

auto ServeDaemon::reap_finished_connections() -> void {
    // conn_threads_ is touched only by run()/the destructor; this runs on the
    // accept thread. join() on a done thread returns immediately.
    for (auto it = conn_threads_.begin(); it != conn_threads_.end();) {
        if (!it->get()->done.load()) {
            ++it;
            continue;
        }
        if (it->get()->thread.joinable()) it->get()->thread.join();
        if (it->get()->watch_fd >= 0) {
            watch_close(it->get()->watch_fd);
            it->get()->watch_fd = -1;
        }
        it = conn_threads_.erase(it);
    }
}

auto ServeDaemon::drain_connections() -> void {
    // Cancel first: a request already inside inference stops at the next tile
    // boundary instead of running to completion (minutes) before the joins
    // below can return.
    for (auto& ct : conn_threads_) ct->cancel.store(true);
    // Interrupt readers before joining: a client that connected but never sent
    // bytes would block recv() forever and hang the joins below. ::shutdown on
    // the dup'd watch fd wakes the blocked recv() with an error; the watch fd
    // itself is closed immediately (the connection's real fd belongs to the
    // thread's LocalSocket).
    for (auto& ct : conn_threads_) ct->thread.request_stop();
    for (auto& ct : conn_threads_) {
        if (ct->watch_fd >= 0) {
            watch_kill(ct->watch_fd);
            ct->watch_fd = -1;
        }
    }
    for (auto& ct : conn_threads_) {
        if (ct->thread.joinable()) ct->thread.join();
    }
    conn_threads_.clear();
}

auto ServeDaemon::run() -> void {
    const std::stop_token st = stop_src_.get_token();
    last_active_ms_.store(steady_now_ms());
    while (!st.stop_requested()) {
        reap_finished_connections();
        // Block until a connection, the daemon idle-exit deadline, or the
        // engine idle-release deadline (ConnGuard wakes accept() when
        // active_conns_ drops to zero). Both deadlines are exact, so the loop
        // never polls.
        int timeout_ms = -1;
        auto tighten = [&timeout_ms](int64_t ms) {
            if (ms < 0) ms = 0;
            const int clamped = static_cast<int>(
                std::min<int64_t>(ms, std::numeric_limits<int>::max()));
            timeout_ms = timeout_ms < 0 ? clamped : std::min(timeout_ms, clamped);
        };
        if (active_conns_.load() == 0) {
            if (idle_timeout_s_ > 0) {
                const int64_t idle_limit_ms = static_cast<int64_t>(idle_timeout_s_) * 1000;
                const int64_t idle_ms = steady_now_ms() - last_active_ms_.load();
                if (idle_ms >= idle_limit_ms) {
                    LOG_INFO("Daemon", "idle for {}s, exiting", idle_ms / 1000);
                    break;
                }
                tighten(idle_limit_ms - idle_ms);
            }
            // Engine idle release (UPIX_COORDINATOR_ENGINE_IDLE_SECS): drop the
            // engine weights after a quiet window while the socket stays open
            // (even when idle_timeout_s_ == 0). Bound the accept() sleep by the
            // remaining engine-idle deadline instead of polling; a connection
            // in flight (active_conns_ > 0) always suppresses both release and
            // daemon idle exit, and ConnGuard refreshes last_active_ms_ on
            // completion, so a long request never counts its own runtime as
            // idle time.
            if (!release_engine_if_idle()) {
                std::optional<std::chrono::milliseconds> engine_wait;
                {
                    std::lock_guard<std::mutex> lk(engine_mutex_);
                    if (engine_slot_.has_engine()) {
                        engine_wait = engine_slot_.policy().remaining(
                            std::chrono::steady_clock::now());
                    }
                }
                if (engine_wait) tighten(engine_wait->count());
            }
        }
        auto client = server_->accept(timeout_ms);
        if (!client) {
            const int code = client.error().code;
            if (code == EAGAIN || code == ECANCELED) {
                // Timeout at one of the deadlines above (or woken by stop):
                // loop back to re-evaluate idle exit and engine release.
                continue;
            }
            if (!st.stop_requested()) {
                LOG_WARNING("Daemon", "accept error: {}", client.error().message);
            }
            continue;
        }
        active_conns_.fetch_add(1);
        last_active_ms_.store(steady_now_ms());
        // Each connection runs on its own tracked jthread so a slow GPU
        // inference on one client doesn't block accept() for others; drain at
        // loop exit guarantees none outlives run()/the daemon. Engine access is
        // still serialized inside handle_client via engine_mutex_. The watch fd
        // lets drain_connections() unstick a reader blocked on this client.
        auto sock = std::make_unique<ConnSock>(std::move(**client));
        const intptr_t watch_fd = watch_dup(sock->handle());
        // Heap-held entry: the connection thread needs a stable pointer to
        // its own record (a growing vector<ConnThread> would invalidate one).
        // The record is handed to the vector BEFORE the thread starts: the
        // push_back can allocate, and a failure there must never leave a
        // running thread writing e->done through a freed pointer.
        auto entry = std::make_unique<ConnThread>();
        ConnThread* e = entry.get();
        e->watch_fd = watch_fd;
        conn_threads_.push_back(std::move(entry));
        try {
            e->thread = std::jthread(
                [this, e, c = std::move(sock)]() mutable {
                    handle_client(std::move(c), e->cancel);
                    // Return idle PNG scratch and freed heap arenas so RSS
                    // tracks live allocations, not the largest request served.
                    trim_process_memory();
                    e->done.store(true);  // reaper may now join us
                });
        } catch (const std::system_error& ex) {
            // Thread creation failed (EAGAIN): drop the record and give the
            // connection slot back so the idle timeout keeps working.
            LOG_ERROR("Daemon", "cannot start connection thread: {}", ex.what());
            conn_threads_.pop_back();
            active_conns_.fetch_sub(1);
        }
    }
    // Same teardown path for stop(), fatal error, and idle exit.
    drain_connections();
    gpu_reaper_handle_.reset();
}

auto ServeDaemon::stop() -> void {
    stop_src_.request_stop();
    if (server_) {
        server_->wake();
    }
}

auto ServeDaemon::set_idle_timeout(int seconds) -> void {
    idle_timeout_s_ = seconds > 0 ? seconds : 0;
}

} // namespace upix
