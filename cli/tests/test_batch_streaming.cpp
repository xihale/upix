// Batch-core streaming fusion — run_batch must save exactly what the
// single-image streaming path saves.
//
// Contract under test:
//   a. The same input pushed through run_batch (directory batch core) and
//      through the single-image streaming composition (resolve path → open
//      StreamingImageEncoder → process_image_u8 with a row-band sink →
//      finish) produces byte-identical PNG output once the embed-creation
//      timestamp inside the XMP marker is discounted; both carry the SR
//      marker, and both decode to the same pixels as a whole-frame run.
//   b. WebP output keeps the whole-frame fallback (StreamingImageEncoder
//      does not ship a WebP row encoder) and still produces a correct,
//      marked output.
//   c. RGBA input into a 3-channel model (the alpha-bypass combination)
//      streams too — the bicubic alpha is merged into each output band — and
//      matches the whole-frame reference.
//   g. The same decision at the infer_prepared_task level (stub engine, no
//      model): the streaming encoder is opened for a 4-channel input, no
//      whole-frame image is held, and the saved pixels equal the whole-frame
//      alpha-bypass run.
//   d. overwrite_original + backup_original backs the original up into
//      <parent>/upix_orig/ BEFORE the streaming encoder opens on the input
//      path (the backup must hold the true original, not a truncated or
//      upscaled file), and the output correctly overwrites the input.
//   e. StreamingImageEncoder::open failure (unwritable output directory)
//      falls back to the whole-frame path instead of failing the image.
//   f. Inference failing mid-run after the encoder opened leaves no staged
//      file behind (the encoder destructor is the cleanup path).
//   h. Mixed-format directory batch with empty config.output_format preserves
//      per-file extensions (even when a larger .jpg sorts before a smaller
//      same-stem RGBA .png); an explicit config.output_format still converts
//      formats and catches same-stem output collisions.
//
// Sections a–d, h need a real model and SKIP loudly without one (same protocol
// as test_gpu_band_pipeline: UPIX_TEST_MODELS_DIR, default ./models, and
// UPIX_TEST_MODEL). Sections e–g drive BatchRunner with a stub engine and
// always run.
//
// Built as `test_batch_streaming`.
#include "core/batch.hpp"
#include "core/batch_internal.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/engine_setup.hpp"
#include "core/model_manager.hpp"
#include "core/tile_processor.hpp"
#include "utils/image.hpp"
#include "utils/sr_marker.hpp"
#include "utils/streaming_encoder.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <print>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include <expected>

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

int skip(const std::string& reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

std::string env_or(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? std::string(value) : std::string(fallback);
}

// Deterministic pattern image (gradient + stripes): an upscaler must not
// return it constant, and every byte is exercised.
Image make_pattern_image(int width, int height, int channels) {
    Image img(width, height, channels);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(width) +
                           static_cast<size_t>(x)) *
                              static_cast<size_t>(channels);
            for (int c = 0; c < channels; ++c) {
                px[c] = static_cast<uint8_t>((x * 11 + y * 7 + c * 61 +
                                              ((y / 3) % 2) * 40) % 256);
            }
        }
    }
    return img;
}

bool write_image_png(const fs::path& path, const Image& img) {
    fs::create_directories(path.parent_path());
    return img.save(path, 90).has_value();
}

std::string read_file_bytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    CHECK(in.is_open());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// PNG chunk walk that drops the XMP iTXt chunk (key "XML:com.adobe.xmp").
// The only byte difference between two correct encodes of the same pixels is
// the marker's creation timestamp, which lives in that chunk.
std::string strip_png_xmp(const std::string& bytes) {
    static constexpr const char* kSig = "\x89PNG\r\n\x1a\n";
    static constexpr std::string_view kKey = "XML:com.adobe.xmp";
    if (bytes.size() < 8 || bytes.compare(0, 8, kSig, 8) != 0) {
        return bytes;  // not a PNG: nothing to strip
    }
    std::string out(kSig, 8);
    size_t off = 8;
    while (off + 8 <= bytes.size()) {
        uint32_t len = 0;
        for (size_t i = 0; i < 4; ++i) {
            len = (len << 8) | static_cast<uint8_t>(bytes[off + i]);
        }
        const std::string type = bytes.substr(off + 4, 4);
        const size_t data_off = off + 8;
        if (data_off + len + 4 > bytes.size()) {
            return bytes;  // malformed: give up and compare raw
        }
        const std::string& data = bytes;
        const bool drop = type == "iTXt" && data.size() >= data_off + kKey.size() + 1 &&
                          data.compare(data_off, kKey.size(), kKey) == 0 &&
                          data[data_off + kKey.size()] == '\0';
        if (!drop) {
            out.append(bytes, off, 8 + static_cast<size_t>(len) + 4);
        }
        off = data_off + len + 4;
        if (type == "IEND") break;
    }
    return out;
}

size_t entry_count(const fs::path& dir) {
    size_t n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; it != end && !ec; it.increment(ec)) {
        ++n;
    }
    return n;
}

// Counting callback bundle shared by the run_batch sections.
struct Events {
    std::vector<std::string> saved;
    std::vector<std::string> errors;
    BatchCallbacks callbacks() {
        BatchCallbacks cb;
        cb.on_saved = [this](const std::string& p, const SavedTaskInfo&) { saved.push_back(p); };
        cb.on_error = [this](const std::string& p, const std::string& r) {
            (void)p;
            errors.push_back(r);
        };
        return cb;
    }
};

// The single-image streaming composition (mirror of cli/src/cmd_process.cpp's
// streaming branch) — the oracle section (a) compares the batch output
// against.
void single_file_streaming_composition(
    Engine& engine, const Image& input, const fs::path& requested_out,
    const ProcessingConfig& cfg, const std::string& model_name, int scale) {
    ProcessingConfig resolved_cfg = cfg;
    resolved_cfg.output_format = "png";
    const fs::path final_path = resolve_output_path(requested_out, resolved_cfg);
    fs::create_directories(final_path.parent_path());
    const auto xmp = sr_marker::build_xmp(
        model_name, scale, static_cast<int64_t>(std::time(nullptr)));
    auto enc = StreamingImageEncoder::open(
        final_path, "png", input.width() * scale, input.height() * scale,
        input.channels(), cfg.output_quality, xmp, cfg.encoder);
    CHECK(enc != nullptr);
    TileProcessor processor;
    TileConfig tile_config{cfg.tile_size, cfg.tile_overlap, cfg.batch_size};
    const std::atomic<bool> cancel{false};
    auto result = processor.process_image_u8(
        input.data(), /*output_data=*/nullptr, input.width(), input.height(),
        input.channels(), engine, tile_config, {}, cancel,
        /*enable_alpha_bicubic=*/true,
        /*row_band_sink=*/[enc_ptr = enc.get()](int y0, int rows, const uint8_t* data) {
            enc_ptr->write_rows(y0, rows, data);
        });
    CHECK(result.has_value());
    if (!result.has_value()) {
        std::println(stderr, "  composition error: {}",
                     result.error().message);
    }
    auto finished = enc->finish();
    CHECK(finished.has_value());
    if (!finished.has_value()) {
        std::println(stderr, "  composition finish error: {}",
                     finished.error().message);
    }
}

Image whole_frame_reference(Engine& engine, const Image& input,
                            const ProcessingConfig& cfg, int scale) {
    Image output(input.width() * scale, input.height() * scale, input.channels());
    TileProcessor processor;
    TileConfig tile_config{cfg.tile_size, cfg.tile_overlap, cfg.batch_size};
    const std::atomic<bool> cancel{false};
    auto result = processor.process_image_u8(
        input.data(), output.data(), input.width(), input.height(),
        input.channels(), engine, tile_config, {}, cancel,
        /*enable_alpha_bicubic=*/true);
    CHECK(result.has_value());
    return output;
}

// Stub engine plumbing (same oracle shape as test_streaming_encode):
// out[i] = in[i % in_count] * 2 + 0.25f, exact in binary floating point.
class StubEngine final : public Engine {
public:
    StubEngine(int scale_factor, int model_input_channels)
        : scale_factor_(scale_factor), model_input_channels_(model_input_channels) {}

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        if (on_process_enter_) {
            if (!on_process_enter_()) {
                return std::unexpected(EngineError{3, "Processing cancelled"});
            }
        }
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        ++process_calls_;
        if (fail_after_ > 0 && process_calls_ > fail_after_) {
            return std::unexpected(EngineError{5, "stub engine exploded mid-image"});
        }
        const size_t in_count =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(channels);
        const size_t out_count = in_count *
            static_cast<size_t>(scale_factor_) * static_cast<size_t>(scale_factor_);
        for (size_t i = 0; i < out_count; ++i) {
            output[i] = input[i % in_count] * 2.0f + 0.25f;
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_input_channels_; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override {
        return {1u << 20, 1u << 20};
    }

    int process_calls_ = 0;
    int fail_after_ = 0;  // > 0: fail every process() call after this many
    std::function<bool()> on_process_enter_;  // returns false to simulate cancel

private:
    int scale_factor_ = 2;
    int model_input_channels_ = 3;
};

// BatchRunner wired to a stub engine over a small prepared task — the shared
// setup for sections e/f, which exercise the new streaming decision code in
// infer_prepared_task without a model.
struct RunnerHarness {
    ProcessingConfig cfg;
    std::atomic<bool> cancel{false};
    std::string model_name{"stub-model"};
    int error_count = 0;
    std::string last_error;
    BatchCallbacks callbacks;

    RunnerHarness() {
        cfg.tile_size = 16;
        cfg.min_tile_size = 16;  // validate(): tile_size >= min_tile_size
        cfg.tile_overlap = 4;
        cfg.batch_size = 1;
        cfg.output_quality = 90;
        cfg.output_format = "png";
        cfg.use_gpu = false;
        callbacks.on_error = [this](const std::string&, const std::string& reason) {
            ++error_count;
            last_error = reason;
        };
    }

    upix::detail::BatchRunner runner() {
        return upix::detail::BatchRunner{
            .config = cfg,
            .callbacks = callbacks,
            .cancel = cancel,
            .model_name_used = model_name,
            .model_total_size = 1u << 20,
            .model_input_channels = 3,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
        };
    }

    upix::detail::PreparedTask prepared(const fs::path& in, const fs::path& out,
                                        int channels,
                                        int width = 12, int height = 10) {
        Image img = make_pattern_image(width, height, channels);
        upix::detail::PreparedTask task;
        task.in_path = in.string();
        task.out_path = out.string();
        task.input_image = std::move(img);
        task.width = width;
        task.height = height;
        task.channels = channels;
        task.pixel_bytes = task.input_image.size();
        return task;
    }
};

// ── e. Encoder-open failure falls back to the whole-frame path ──────────────
void test_open_failure_falls_back(const fs::path& tmp) {
    const fs::path out_dir = tmp / "e_out";
    fs::create_directories(out_dir);
    const fs::path in_png = tmp / "e_in" / "in.png";
    CHECK(write_image_png(in_png, make_pattern_image(12, 10, 3)));

    // Trigger: the staged temp file lives next to the final output, so a
    // directory without write permission makes the encoder's open() fail
    // (fopen of the staged file). Verify the trigger actually fires —
    // under a privileged user the chmod would not block, and the section
    // must skip instead of silently testing nothing.
    fs::permissions(out_dir, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    {
        auto probe = StreamingImageEncoder::open(out_dir / "probe.png", "png",
                                                 4, 4, 3, 90, {}, {});
        if (probe != nullptr) {
            fs::permissions(out_dir, fs::perms::owner_all, fs::perm_options::replace);
            std::println("SKIP: e. directory write-permissions do not block "
                         "staged-file creation (privileged user?)");
            return;
        }
    }

    RunnerHarness h;
    auto runner = h.runner();
    StubEngine engine(2, 3);
    auto processed = runner.infer_prepared_task(
        h.prepared(in_png, out_dir / "out.png", 3), engine);

    // Permissions restored before anything else can write there.
    fs::permissions(out_dir, fs::perms::owner_all, fs::perm_options::replace);

    CHECK(processed.has_value());  // open failure must not fail the image
    if (!processed.has_value()) {
        std::println(stderr, "  fallback infer failed: {}",
                     h.last_error);
    }
    CHECK(processed->stream_encoder == nullptr);  // whole-frame path engaged
    CHECK(processed->output_image.size() > 0);    // full frame was produced
    CHECK(processed->output_image.width() == 24 && processed->output_image.height() == 20);

    // The fallback task saves exactly like a classic whole-frame task.
    CHECK(runner.save_processed_task(std::move(*processed)));
    CHECK(h.error_count == 0);
    auto saved = Image::load(out_dir / "out.png");
    CHECK(saved.has_value());
    CHECK(saved->width() == 24 && saved->height() == 20);
    std::println("e. encoder-open failure fell back to whole-frame and saved");
}

// ── f. Mid-inference failure leaves no staged file ──────────────────────────
void test_mid_inference_failure_cleans_staged_file(const fs::path& tmp) {
    const fs::path out_dir = tmp / "f_out";
    fs::create_directories(out_dir);
    const fs::path in_png = tmp / "f_in" / "in.png";
    // 12x32 at scale 2 → out 24x64; tile_size 16 + overlap 4 → 3 tiles
    // (rows 0..16, 12..28, 24..32) and 3 output bands (band_rows 24).
    CHECK(write_image_png(in_png, make_pattern_image(12, 32, 3)));

    RunnerHarness h;
    h.cfg.tile_size = 16;     // validate(): tile_size >= kTileSizeMin
    h.cfg.tile_overlap = 4;   // multiple tiles: the engine fails after tile #1
    auto runner = h.runner();
    StubEngine engine(2, 3);
    engine.fail_after_ = 1;  // first tile succeeds (bands may flush), then boom

    const fs::path final_path = out_dir / "out.png";
    auto processed = runner.infer_prepared_task(
        h.prepared(in_png, final_path, 3, 12, 32), engine);

    CHECK(!processed.has_value());   // failure surfaced to the caller
    CHECK(h.error_count == 1);       // on_error behavior unchanged
    CHECK(!fs::exists(final_path));  // nothing was ever published
    // The staged file was created next to final_path when the encoder opened,
    // before the engine failed — the destructor must have removed it.
    CHECK(entry_count(out_dir) == 0);
    std::println("f. mid-inference failure left no staged file behind");
}

// ── g. RGBA input + 3-channel model streams (alpha merged per band) ────────
// The alpha-bypass combination used to keep the whole-frame path because the
// host bicubic alpha was merged into the frame buffer as a post-pass. It is
// now merged into each output band in flush order, so the batch layer streams
// it exactly like RGB — no whole-frame image is allocated — while the pixels
// still match the whole-frame run byte for byte.
void test_alpha_split_streams(const fs::path& tmp) {
    const fs::path out_dir = tmp / "g_out";
    fs::create_directories(out_dir);
    const fs::path in_png = tmp / "g_in" / "rgba.png";
    // 12x32 at scale 2 → out 24x64 with 3 tiles / 3 bands, like section f.
    CHECK(write_image_png(in_png, make_pattern_image(12, 32, 4)));

    RunnerHarness h;
    // Several bands: out = 24x64, band_rows = 2 * (16 - 4) = 24.
    h.cfg.tile_size = 16;
    h.cfg.min_tile_size = 16;
    h.cfg.tile_overlap = 4;
    auto runner = h.runner();
    StubEngine engine(2, 3);  // scale 2, 3-channel model

    upix::detail::PreparedTask task;
    task.in_path = in_png.string();
    task.out_path = (out_dir / "out.png").string();
    task.input_image = make_pattern_image(12, 32, 4);
    task.width = 12;
    task.height = 32;
    task.channels = 4;
    task.pixel_bytes = task.input_image.size();

    auto processed = runner.infer_prepared_task(std::move(task), engine);
    CHECK(processed.has_value());
    if (!processed.has_value()) {
        std::println(stderr, "  g.infer failed: {}", h.last_error);
    }
    // The whole point: the encoder opened, so no whole-frame buffer exists.
    CHECK(processed->stream_encoder != nullptr);
    CHECK(processed->pixel_bytes == 0);
    CHECK(processed->output_image.size() == 0);
    CHECK(h.error_count == 0);

    CHECK(runner.save_processed_task(std::move(*processed)));
    CHECK(h.error_count == 0);
    CHECK(entry_count(out_dir) == 1);  // the png, no staged leftovers

    auto saved = Image::load(out_dir / "out.png");
    CHECK(saved.has_value());
    CHECK(saved->channels() == 4);

    // Oracle: the same input through the whole-frame alpha-bypass path (the
    // only path this combination had before), same stub engine.
    Image reference(12 * 2, 32 * 2, 4);
    const Image pattern = make_pattern_image(12, 32, 4);
    TileProcessor processor;
    const std::atomic<bool> cancel{false};
    auto ref = processor.process_image_u8(
        pattern.data(), reference.data(), 12, 32, 4, engine,
        TileConfig{h.cfg.tile_size, h.cfg.tile_overlap, h.cfg.batch_size}, {}, cancel,
        /*enable_alpha_bicubic=*/true);
    CHECK(ref.has_value());
    CHECK(saved->width() == reference.width());
    CHECK(saved->height() == reference.height());
    CHECK(std::memcmp(saved->data(), reference.data(), reference.size()) == 0);
    std::println("g. RGBA + 3-channel model streamed through the encoder, "
                 "pixels == whole-frame alpha-bypass run");
}

// ── i. run_gpu_pipeline cancellation via std::stop_token and legacy atomic ──
void test_gpu_pipeline_cancellation(const fs::path& tmp) {
    const fs::path in_dir = tmp / "i_in";
    const fs::path out_dir = tmp / "i_out";
    fs::create_directories(in_dir);
    fs::create_directories(out_dir);

    // Create enough tasks (> prepared_queue_limit <= 12) so prepare workers
    // fill prepared_queue and block on prepared_cv while save workers block
    // on processed_cv.
    std::vector<std::pair<std::string, std::string>> tasks;
    const Image tiny = make_pattern_image(8, 8, 3);
    for (int i = 0; i < 20; ++i) {
        const fs::path in_p = in_dir / ("img_" + std::to_string(i) + ".png");
        const fs::path out_p = out_dir / ("img_" + std::to_string(i) + ".png");
        CHECK(write_image_png(in_p, tiny));
        tasks.emplace_back(in_p.string(), out_p.string());
    }

    // 1. std::stop_token cancellation (cancel atomic remains false).
    {
        RunnerHarness h;
        std::stop_source stop_source;
        auto runner = h.runner();
        runner.stop_token = stop_source.get_token();

        std::mutex gate_mtx;
        std::condition_variable_any gate_cv;
        bool engine_entered = false;

        StubEngine engine(2, 3);
        engine.on_process_enter_ = [&]() -> bool {
            std::unique_lock<std::mutex> lock(gate_mtx);
            engine_entered = true;
            gate_cv.notify_all();
            gate_cv.wait(lock, stop_source.get_token(), [&]() {
                return stop_source.stop_requested();
            });
            return false;
        };

        std::jthread canceller([&]() {
            {
                std::unique_lock<std::mutex> lock(gate_mtx);
                gate_cv.wait(lock, [&]() { return engine_entered; });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            stop_source.request_stop();
        });

        Engine* engines[] = {&engine};
        const auto t0 = std::chrono::steady_clock::now();
        const size_t saved = upix::detail::run_gpu_pipeline(runner, tasks, engines);
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        canceller.join();

        CHECK(saved == 0);
        CHECK(elapsed < std::chrono::seconds(2));
    }

    // 2. Legacy std::atomic<bool> fallback (default empty stop_token).
    {
        RunnerHarness h;
        auto runner = h.runner();
        CHECK(!runner.stop_token.stop_possible());

        std::mutex gate_mtx;
        std::condition_variable gate_cv;
        bool engine_entered = false;

        StubEngine engine(2, 3);
        engine.on_process_enter_ = [&]() -> bool {
            std::unique_lock<std::mutex> lock(gate_mtx);
            engine_entered = true;
            gate_cv.notify_all();
            gate_cv.wait(lock, [&]() { return h.cancel.load(); });
            return false;
        };

        std::jthread canceller([&]() {
            {
                std::unique_lock<std::mutex> lock(gate_mtx);
                gate_cv.wait(lock, [&]() { return engine_entered; });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            h.cancel.store(true);
            gate_cv.notify_all();
        });

        Engine* engines[] = {&engine};
        const auto t0 = std::chrono::steady_clock::now();
        const size_t saved = upix::detail::run_gpu_pipeline(runner, tasks, engines);
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        canceller.join();

        CHECK(saved == 0);
        CHECK(elapsed < std::chrono::seconds(2));
    }

    std::println("i. run_gpu_pipeline unblocked promptly on stop_token and legacy cancel");
}

// ── j. RGBA + 3-channel model coalesces in GPU u8 queue batch ───────────────
void test_rgba_batch_coalesce_parity(const fs::path& tmp) {
    class QueueStubEngine final : public Engine {
    public:
        int queue_calls = 0;
        size_t last_batch_size = 0;
        int last_channels = 0;
        int last_input_channels = 0;
        int last_output_channels = 0;

        auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
        auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
        auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override {
            return {};
        }
        auto process(const float*, float*, int, int, int,
                     const std::atomic<bool>&) -> std::expected<void, EngineError> override {
            return std::unexpected(EngineError{1, "unexpected host process"});
        }
        auto benchmark(int) -> float override { return 1.0f; }
        void unload_model() override {}
        auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
        bool is_initialized() const override { return true; }
        std::string model_name() const override { return "queue-stub"; }
        int get_scale_factor() const override { return 2; }
        int model_input_channels() const override { return 3; }
        auto get_memory_info() const -> std::pair<size_t, size_t> override { return {1u << 30, 1u << 30}; }
        bool supports_gpu_tile_pipeline_u8() const override { return true; }
        bool supports_gpu_tile_pipeline_u8_queue() const override { return true; }

        auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                        const std::atomic<bool>&) -> std::expected<void, EngineError> override {
            ++queue_calls;
            last_batch_size = tasks.size();
            for (const auto& t : tasks) {
                last_channels = t.channels;
                last_input_channels = t.input_channels;
                last_output_channels = t.output_channels;
                const int in_ch = t.input_channels > 0 ? t.input_channels : t.channels;
                const int out_ch = t.output_channels > 0 ? t.output_channels : t.channels;
                const int ow = t.input_width * 2;
                const int oh = t.input_height * 2;
                std::vector<uint8_t> out(
                    static_cast<size_t>(ow) * static_cast<size_t>(oh) * static_cast<size_t>(out_ch), 0);
                for (int y = 0; y < oh; ++y) {
                    const int sy = y / 2;
                    for (int x = 0; x < ow; ++x) {
                        const int sx = x / 2;
                        const size_t sp =
                            (static_cast<size_t>(sy) * static_cast<size_t>(t.input_width) + static_cast<size_t>(sx)) *
                            static_cast<size_t>(in_ch);
                        const size_t dp = (static_cast<size_t>(y) * static_cast<size_t>(ow) + static_cast<size_t>(x)) *
                                          static_cast<size_t>(out_ch);
                        for (int c = 0; c < t.channels; ++c) {
                            out[dp + static_cast<size_t>(c)] = t.input_data[sp + static_cast<size_t>(c)];
                        }
                    }
                }
                if (t.row_band_sink) {
                    const int b0 = std::max(1, oh / 2);
                    t.row_band_sink(0, b0, out.data());
                    if (oh > b0) {
                        t.row_band_sink(b0, oh - b0,
                                        out.data() + static_cast<size_t>(b0) * static_cast<size_t>(ow) *
                                                         static_cast<size_t>(out_ch));
                    }
                } else if (t.output_data != nullptr) {
                    std::memcpy(t.output_data, out.data(), out.size());
                }
            }
            return {};
        }
    };

    const fs::path out_dir = tmp / "j_out";
    fs::create_directories(out_dir);

    RunnerHarness h;
    h.cfg.tile_size = 16;
    h.cfg.min_tile_size = 16;
    h.cfg.tile_overlap = 4;
    h.cfg.use_gpu = true;
    auto runner = h.runner();
    QueueStubEngine engine;

    std::vector<upix::detail::PreparedTask> batch;
    const std::pair<int, int> dims[2] = {{11, 13}, {14, 9}};
    for (int i = 0; i < 2; ++i) {
        const fs::path in_p = tmp / "j_in" / ("rgba_" + std::to_string(i) + ".png");
        const fs::path out_p = out_dir / ("rgba_" + std::to_string(i) + ".png");
        CHECK(write_image_png(in_p, make_pattern_image(dims[i].first, dims[i].second, 4)));
        auto task = h.prepared(in_p, out_p, 4, dims[i].first, dims[i].second);
        CHECK(runner.can_coalesce_u8_queue_task(task, engine));
        batch.push_back(std::move(task));
    }

    auto results = runner.infer_prepared_batch(std::move(batch), engine);
    CHECK(results.size() == 2u);
    CHECK(engine.queue_calls == 1);
    CHECK(engine.last_batch_size == 2u);
    CHECK(engine.last_channels == 3);
    CHECK(engine.last_input_channels == 4);
    CHECK(engine.last_output_channels == 4);

    for (size_t i = 0; i < results.size(); ++i) {
        CHECK(results[i].processed.has_value());
        CHECK(results[i].processed->stream_encoder != nullptr);
        CHECK(runner.save_processed_task(std::move(*results[i].processed)));

        const fs::path out_p = out_dir / ("rgba_" + std::to_string(i) + ".png");
        auto saved = Image::load(out_p);
        CHECK(saved.has_value());
        CHECK(saved->channels() == 4);

        const Image pattern = make_pattern_image(dims[i].first, dims[i].second, 4);
        Image ref(dims[i].first * 2, dims[i].second * 2, 4);
        TileProcessor processor;
        const std::atomic<bool> cancel{false};
        auto ref_res =
            processor.process_image_u8(pattern.data(), ref.data(), pattern.width(), pattern.height(), 4, engine,
                                       TileConfig{h.cfg.tile_size, h.cfg.tile_overlap, h.cfg.batch_size}, {}, cancel,
                                       /*enable_alpha_bicubic=*/true);
        CHECK(ref_res.has_value());
        CHECK(saved->width() == ref.width() && saved->height() == ref.height());
        CHECK(std::memcmp(saved->data(), ref.data(), ref.size()) == 0);
    }
    std::println("j. RGBA + 3-channel model coalesces in GPU batch queue and matches single-image output");
}

// ── k. Batch TIFF and BMP streaming (pixel_bytes == 0 + failure cleanup) ────
void test_tiff_bmp_batch_streaming(const fs::path& tmp) {
    auto run_format = [&](const std::string& fmt, int channels) {
        const fs::path out_dir = tmp / ("k_out_" + fmt + "_c" + std::to_string(channels));
        fs::create_directories(out_dir);
        const fs::path in_png = tmp / ("k_in_" + fmt + "_c" + std::to_string(channels) + ".png");
        CHECK(write_image_png(in_png, make_pattern_image(13, 32, channels)));

        RunnerHarness h;
        h.cfg.tile_size = 16;
        h.cfg.min_tile_size = 16;
        h.cfg.tile_overlap = 4;
        h.cfg.output_format = fmt;
        auto runner = h.runner();
        StubEngine engine(2, 3);

        const fs::path out_path = out_dir / ("out." + fmt);
        auto processed = runner.infer_prepared_task(
            h.prepared(in_png, out_path, channels, 13, 32), engine);
        CHECK(processed.has_value());
        CHECK(processed->stream_encoder != nullptr);
        CHECK(processed->pixel_bytes == 0);
        CHECK(processed->output_image.size() == 0);
        CHECK(h.error_count == 0);

        const fs::path final_path = processed->final_out_path;
        CHECK(runner.save_processed_task(std::move(*processed)));
        CHECK(h.error_count == 0);
        CHECK(entry_count(out_dir) == 1);

        auto saved = Image::load(final_path);
        CHECK(saved.has_value());
        CHECK(saved->width() == 26 && saved->height() == 64 && saved->channels() == channels);

        // Compare pixel-for-pixel against whole-frame reference.
        const Image pattern = make_pattern_image(13, 32, channels);
        Image reference(26, 64, channels);
        TileProcessor processor;
        const std::atomic<bool> cancel{false};
        auto ref = processor.process_image_u8(
            pattern.data(), reference.data(), 13, 32, channels, engine,
            TileConfig{h.cfg.tile_size, h.cfg.tile_overlap, h.cfg.batch_size}, {}, cancel,
            /*enable_alpha_bicubic=*/true);
        CHECK(ref.has_value());
        CHECK(std::memcmp(saved->data(), reference.data(), reference.size()) == 0);
    };

    auto run_mid_failure = [&](const std::string& fmt) {
        const fs::path out_dir = tmp / ("k_fail_" + fmt);
        fs::create_directories(out_dir);
        const fs::path in_png = tmp / ("k_fail_in_" + fmt + ".png");
        CHECK(write_image_png(in_png, make_pattern_image(12, 32, 3)));

        RunnerHarness h;
        h.cfg.tile_size = 16;
        h.cfg.min_tile_size = 16;
        h.cfg.tile_overlap = 4;
        h.cfg.output_format = fmt;
        auto runner = h.runner();
        StubEngine engine(2, 3);
        engine.fail_after_ = 1;

        const fs::path final_path = out_dir / ("out." + fmt);
        auto processed = runner.infer_prepared_task(
            h.prepared(in_png, final_path, 3, 12, 32), engine);
        CHECK(!processed.has_value());
        CHECK(h.error_count == 1);
        CHECK(!fs::exists(final_path));
        CHECK(entry_count(out_dir) == 0);
    };

    run_format("bmp", 3);
    run_format("bmp", 4);
    run_mid_failure("bmp");
#ifdef UPIX_WITH_TIFF
    run_format("tiff", 3);
    run_format("tif", 4);
    run_mid_failure("tiff");
#endif
    std::println("k. batch TIFF and BMP stream with pixel_bytes==0 and clean staged files on failure");
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "upix-batch-streaming-test";
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    // ── e/f/g/i/j first: stub-driven, no model needed ───────────────────────
    test_open_failure_falls_back(tmp);
    test_mid_inference_failure_cleans_staged_file(tmp);
    test_alpha_split_streams(tmp);
    test_gpu_pipeline_cancellation(tmp);
    test_rgba_batch_coalesce_parity(tmp);
    test_tiff_bmp_batch_streaming(tmp);

    // ── model discovery (sections a–d) ──────────────────────────────────────
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string model_name = env_or("UPIX_TEST_MODEL", "");
    auto setup = setup_engine(SetupDevice::CPU, models_dir, model_name);
    if (!setup.has_value()) {
        return skip("CPU engine + model setup failed: " + setup.error());
    }
    if (setup->selected == nullptr) {
        return skip("no model selected by setup_engine");
    }
    Engine& engine = *setup->engine;
    const std::string model_used = setup->selected->name;
    const int scale = engine.get_scale_factor();
    const int model_channels = setup->selected->input_channels;
    std::println("model={} scale={}x input_channels={}",
                 model_used, scale, model_channels);

    Events ev;
    ProcessingConfig cfg;
    auto reset_events = [&ev]() {
        ev.saved.clear();
        ev.errors.clear();
    };
    cfg.tile_size = 16;
    cfg.min_tile_size = 16;     // validate(): tile_size >= min_tile_size
    cfg.tile_overlap = 4;
    cfg.batch_size = 1;
    cfg.output_quality = 90;
    cfg.output_format.clear();  // infer from output extension, like a real run
    cfg.use_gpu = false;        // CPU engines here and in the references

    const Image input = make_pattern_image(20, 14, 3);
    const fs::path in_png = tmp / "in" / "photo.png";
    CHECK(write_image_png(in_png, input));

    // ── a. batch (directory core) vs single-file streaming composition ──────
    {
        reset_events();
        const fs::path out_a = tmp / "a_out";
        std::atomic<bool> cancel{false};
        BatchRequest req;
        req.tasks = {{in_png.string(), (out_a / "photo.png").string()}};
        req.models_dir = models_dir;
        req.model_name = model_used;
        req.config = cfg;
        req.force = true;
        req.use_gpu = false;
        req.jobs = 1;
        req.jobs_explicit = true;
        auto stats = run_batch(req, ev.callbacks(), cancel);
        CHECK(stats.has_value());
        CHECK(stats->succeeded == 1 && stats->failed() == 0);
        CHECK(ev.errors.empty());
        CHECK(ev.saved.size() == 1);

        const fs::path batch_png = out_a / "photo.png";
        CHECK(fs::exists(batch_png));

        const fs::path single_png = tmp / "single_out" / "photo.png";
        single_file_streaming_composition(engine, input, single_png,
                                          cfg, model_used, scale);
        CHECK(fs::exists(single_png));

        // Decisive check: byte-identical modulo the XMP timestamp chunk.
        const std::string batch_stripped = strip_png_xmp(read_file_bytes(batch_png));
        const std::string single_stripped = strip_png_xmp(read_file_bytes(single_png));
        if (batch_stripped != single_stripped) {
            std::println(stderr,
                         "  batch png {} bytes (xmp-stripped) vs single {}",
                         batch_stripped.size(), single_stripped.size());
        }
        CHECK(batch_stripped == single_stripped);

        // Both carry the SR marker (the batch embeds build_xmp, too).
        const auto batch_bytes = read_file_bytes(batch_png);
        CHECK(sr_marker::probe(reinterpret_cast<const uint8_t*>(batch_bytes.data()),
                               batch_bytes.size()) != std::nullopt);

        // And both decode to the whole-frame reference pixels.
        const Image reference = whole_frame_reference(engine, input, cfg, scale);
        auto batch_img = Image::load(batch_png);
        CHECK(batch_img.has_value());
        CHECK(batch_img->width() == reference.width());
        CHECK(batch_img->height() == reference.height());
        CHECK(batch_img->channels() == reference.channels());
        CHECK(std::memcmp(batch_img->data(), reference.data(), reference.size()) == 0);
        std::println("a. batch PNG == single-file streaming PNG (xmp-stripped), "
                     "== whole-frame pixels");
    }

    // ── b. WebP output keeps the whole-frame fallback ────────────────────────
    {
        reset_events();
        const fs::path out_w = tmp / "w_out";
        std::atomic<bool> cancel{false};
        BatchRequest req;
        req.tasks = {{in_png.string(), (out_w / "photo.webp").string()}};
        req.models_dir = models_dir;
        req.model_name = model_used;
        req.config = cfg;
        req.force = true;
        req.use_gpu = false;
        req.jobs = 1;
        req.jobs_explicit = true;
        auto stats = run_batch(req, ev.callbacks(), cancel);
        CHECK(stats.has_value());
        CHECK(stats->succeeded == 1 && stats->failed() == 0);
        CHECK(ev.errors.empty());
        // Exactly one file in the output directory: the webp itself, no
        // staged leftovers.
        CHECK(entry_count(out_w) == 1);
        auto webp = Image::load(out_w / "photo.webp");
        CHECK(webp.has_value());
        CHECK(webp->width() == input.width() * scale);
        CHECK(webp->height() == input.height() * scale);
        const auto webp_bytes = read_file_bytes(out_w / "photo.webp");
        CHECK(sr_marker::probe(reinterpret_cast<const uint8_t*>(webp_bytes.data()),
                               webp_bytes.size()) != std::nullopt);
        std::println("b. webp output written through the whole-frame fallback");
    }

    // ── c. RGBA input + 3-channel model → alpha-bypass whole-frame fallback ──
    if (model_channels == 3) {
        reset_events();
        std::atomic<bool> cancel{false};
        const Image rgba_input = make_pattern_image(16, 12, 4);
        const fs::path in_rgba = tmp / "in" / "rgba.png";
        CHECK(write_image_png(in_rgba, rgba_input));
        const fs::path out_c = tmp / "c_out";
        BatchRequest req;
        req.tasks = {{in_rgba.string(), (out_c / "rgba.png").string()}};
        req.models_dir = models_dir;
        req.model_name = model_used;
        req.config = cfg;
        req.force = true;
        req.use_gpu = false;
        req.jobs = 1;
        req.jobs_explicit = true;
        auto stats = run_batch(req, ev.callbacks(), cancel);
        CHECK(stats.has_value());
        CHECK(stats->succeeded == 1 && stats->failed() == 0);
        CHECK(ev.errors.empty());

        auto out_img = Image::load(out_c / "rgba.png");
        CHECK(out_img.has_value());
        CHECK(out_img->channels() == 4);  // alpha carried through
        const Image reference = whole_frame_reference(engine, rgba_input, cfg, scale);
        CHECK(out_img->width() == reference.width());
        CHECK(out_img->height() == reference.height());
        CHECK(std::memcmp(out_img->data(), reference.data(), reference.size()) == 0);
        std::println("c. RGBA + 3-channel model streamed, pixels match the "
                     "whole-frame reference");
    } else {
        std::println("SKIP: c. model input_channels={}, alpha-bypass case needs 3",
                     model_channels);
    }

    // ── d. overwrite_original + backup_original ordering ─────────────────────
    {
        reset_events();
        std::atomic<bool> cancel{false};
        const fs::path src = tmp / "d_src" / "holiday.png";
        CHECK(write_image_png(src, input));
        const auto original_bytes = read_file_bytes(src);

        BatchRequest req;
        req.tasks = {{src.string(), src.string()}};  // overwrite writes in place
        req.models_dir = models_dir;
        req.model_name = model_used;
        req.config = cfg;
        req.force = true;
        req.use_gpu = false;
        req.jobs = 1;
        req.jobs_explicit = true;
        req.overwrite_original = true;
        req.backup_original = true;
        auto stats = run_batch(req, ev.callbacks(), cancel);
        CHECK(stats.has_value());
        CHECK(stats->succeeded == 1 && stats->failed() == 0);
        CHECK(ev.errors.empty());

        // The backup holds the TRUE original: if the encoder had opened on
        // the input path before the backup, the backup would hold truncated
        // or upscaled bytes instead.
        const fs::path backup = src.parent_path() / "upix_orig" / "holiday.png";
        CHECK(fs::exists(backup));
        auto backup_img = Image::load(backup);
        CHECK(backup_img.has_value());
        CHECK(backup_img->width() == input.width());
        CHECK(backup_img->height() == input.height());
        CHECK(std::memcmp(backup_img->data(), input.data(), input.size()) == 0);

        // The output overwrote the input at upscaled dimensions.
        auto out_img = Image::load(src);
        CHECK(out_img.has_value());
        CHECK(out_img->width() == input.width() * scale);
        CHECK(out_img->height() == input.height() * scale);
        (void)original_bytes;
        std::println("d. overwrite_original backed up the true original and "
                     "overwrote in place");
    }

    // ── h. Mixed-format batch preserves per-file extensions; explicit override
    //       still converts formats and catches same-stem collisions ───────────
    {
        const fs::path h_in = tmp / "h_in";
        fs::create_directories(h_in);

        const Image large_rgb = make_pattern_image(48, 36, 3);
        const fs::path in_jpg = h_in / "same.jpg";
        CHECK(large_rgb.save(in_jpg, 100).has_value());

        Image small_rgba(8, 6, 4);
        for (size_t i = 0; i < small_rgba.size(); i += 4) {
            small_rgba.data()[i + 0] = 40;
            small_rgba.data()[i + 1] = 120;
            small_rgba.data()[i + 2] = 200;
            small_rgba.data()[i + 3] = 128;
        }
        const fs::path in_rgba_png = h_in / "same.png";
        CHECK(write_image_png(in_rgba_png, small_rgba));
        // Ensure LPT sorting places same.jpg at tasks[0] ahead of same.png.
        CHECK(fs::file_size(in_jpg) > fs::file_size(in_rgba_png));

        if (model_channels == 3) {
            reset_events();
            const fs::path out_mixed = tmp / "h_mixed_out";
            std::atomic<bool> cancel{false};
            BatchRequest req;
            req.tasks = {
                {in_rgba_png.string(), (out_mixed / "same.png").string()},
                {in_jpg.string(), (out_mixed / "same.jpg").string()},
            };
            req.models_dir = models_dir;
            req.model_name = model_used;
            req.config = cfg;  // output_format is empty
            req.force = true;
            req.use_gpu = false;
            req.jobs = 1;
            req.jobs_explicit = true;
            auto stats = run_batch(req, ev.callbacks(), cancel);
            CHECK(stats.has_value());
            CHECK(stats->succeeded == 2 && stats->failed() == 0);
            CHECK(ev.errors.empty());
            CHECK(ev.saved.size() == 2);

            const fs::path out_jpg = out_mixed / "same.jpg";
            const fs::path out_png = out_mixed / "same.png";
            CHECK(fs::exists(out_jpg));
            CHECK(fs::exists(out_png));
            CHECK(entry_count(out_mixed) == 2);

            auto saved_jpg = Image::load(out_jpg);
            CHECK(saved_jpg.has_value());
            CHECK(saved_jpg->width() == large_rgb.width() * scale);
            CHECK(saved_jpg->height() == large_rgb.height() * scale);
            CHECK(saved_jpg->channels() == 3);

            auto saved_png = Image::load(out_png);
            CHECK(saved_png.has_value());
            CHECK(saved_png->width() == small_rgba.width() * scale);
            CHECK(saved_png->height() == small_rgba.height() * scale);
            CHECK(saved_png->channels() == 4);
        } else {
            std::println("SKIP: h (mixed .jpg + RGBA .png) needs 3-channel model, "
                         "got {}", model_channels);
        }

        // Explicit config.output_format still converts formats...
        {
            reset_events();
            const fs::path out_conv = tmp / "h_conv_out";
            std::atomic<bool> cancel{false};
            ProcessingConfig explicit_cfg = cfg;
            explicit_cfg.output_format = "png";
            BatchRequest req;
            req.tasks = {{in_jpg.string(), (out_conv / "same.jpg").string()}};
            req.models_dir = models_dir;
            req.model_name = model_used;
            req.config = explicit_cfg;
            req.force = true;
            req.use_gpu = false;
            req.jobs = 1;
            req.jobs_explicit = true;
            auto stats = run_batch(req, ev.callbacks(), cancel);
            CHECK(stats.has_value());
            CHECK(stats->succeeded == 1 && stats->failed() == 0);
            CHECK(ev.errors.empty());
            CHECK(fs::exists(out_conv / "same.png"));
            CHECK(!fs::exists(out_conv / "same.jpg"));
            auto converted = Image::load(out_conv / "same.png");
            CHECK(converted.has_value());
            CHECK(converted->width() == large_rgb.width() * scale);
            CHECK(converted->height() == large_rgb.height() * scale);
        }

        // ...and still catches same-stem output collisions.
        {
            reset_events();
            const fs::path out_coll = tmp / "h_coll_out";
            std::atomic<bool> cancel{false};
            ProcessingConfig explicit_cfg = cfg;
            explicit_cfg.output_format = "png";
            BatchRequest req;
            req.tasks = {
                {in_jpg.string(), (out_coll / "same.jpg").string()},
                {in_rgba_png.string(), (out_coll / "same.png").string()},
            };
            req.models_dir = models_dir;
            req.model_name = model_used;
            req.config = explicit_cfg;
            req.force = true;
            req.use_gpu = false;
            req.jobs = 1;
            req.jobs_explicit = true;
            auto stats = run_batch(req, ev.callbacks(), cancel);
            CHECK(!stats.has_value());
            CHECK(stats.error().kind == BatchSetupErrorKind::OutputCollision);
        }

        std::println("h. mixed-format batch preserved per-file extensions, and "
                     "explicit output_format still converts and detects collisions");
    }

    fs::remove_all(tmp);
    std::println("test_batch_streaming: all OK");
    return 0;
}
