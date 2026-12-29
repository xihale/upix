// Host tile-pipeline band-merging regression tests.
//
// Drives TileProcessor::process_image / process_image_u8 with a stub Engine
// whose per-tile transform is deterministic and cheap, then compares the
// pipeline output BYTE-FOR-BYTE against a full-image float accumulation that
// uses the REAL TileProcessor::blend_tile over the whole output (the unwindowed
// blend, dst_row0 = 0 / dst_rows = output_height) plus the pipeline's
// normalize/rounding. The banded pipeline must produce bit-identical results
// whether it holds full-image accumulators or per-row-band working sets, and
// the reference deliberately does not re-implement the blend ramps: the
// production blend is the oracle, so the windowing/clip math the bands add is
// what the comparison actually exercises.
//
// Also pins the host-memory preflight contract: plentiful memory never
// rejects, and a host that cannot hold the band working set plus the final
// output buffer is refused up front with the out-of-host-memory error
// (kErrOutOfMemory) instead of dying in std::bad_alloc mid-run.
//
// Built as `test_tile_band_pipeline`.
#include "core/tile_processor.hpp"
#include "core/engine.hpp"
#include "core/band_geometry.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <print>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <expected>

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

// Deterministic stub engine: out[i] = in[i % in_count] * 2 + 0.25f. Every
// arithmetic step is exact in binary floating point, so the host pipeline and
// the test-side reference both evaluate identical values with no rounding
// ambiguity, while still being sensitive to wrong pixels/weights.
class StubEngine final : public Engine {
public:
    StubEngine(int scale_factor, int model_input_channels)
        : scale_factor_(scale_factor), model_input_channels_(model_input_channels) {}

    auto initialize(DeviceType /*preferred*/, int /*gpu_id*/ = -1) -> std::expected<void, EngineError> override {
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        const size_t in_count =
            static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
        const size_t out_count =
            static_cast<size_t>(width) * static_cast<size_t>(height) *
            static_cast<size_t>(scale_factor_) * static_cast<size_t>(scale_factor_) *
            static_cast<size_t>(channels);
        process_calls++;
        for (size_t i = 0; i < out_count; ++i) {
            output[i] = input[i % in_count] * 2.0f + 0.25f;
        }
        return {};
    }

    auto benchmark(int /*test_tile_size*/) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::CPU; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_input_channels_; }

    // Memory info control for the preflight tests (0 avail = unknown, skips check).
    auto get_memory_info() const -> std::pair<size_t, size_t> override {
        return {total_mb_, avail_mb_};
    }
    void set_memory_info(size_t total_mb, size_t avail_mb) {
        total_mb_ = total_mb;
        avail_mb_ = avail_mb;
    }

    std::atomic<int> process_calls{0};

private:
    int scale_factor_ = 2;
    int model_input_channels_ = 3;
    size_t total_mb_ = 0;
    size_t avail_mb_ = 0;
};

// Full-image reference: accumulate every tile in region order into whole-image
// acc/weight buffers via the real TileProcessor::blend_tile, then normalize
// once at the end. Using the production blend (instead of a copy of its ramp
// formula) keeps the reference honest: it pins "banded == unwindowed" without
// duplicating the ramp arithmetic, so the band windowing/clipping is the only
// thing under comparison.
class ReferenceMixer {
public:
    ReferenceMixer(int out_width, int out_height, int model_channels)
        : out_width_(out_width), out_height_(out_height), model_channels_(model_channels),
          acc_(static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
                   static_cast<size_t>(model_channels),
               0.0f),
          weight_(static_cast<size_t>(out_width) * static_cast<size_t>(out_height), 0.0f) {}

    void blend(const std::vector<float>& tile_out, const TileRegion& region,
               int scale_factor, int overlap) {
        processor_.blend_tile(tile_out.data(), acc_.data(), weight_.data(),
                              out_width_, out_height_, model_channels_, region,
                              scale_factor, overlap);
    }

    // Normalize a row range [row0, row0+rows) onto the caller's output with the
    // exact math the float path finalize uses.
    void normalize_rows_float(float* output_data, int caller_channels,
                              int row0, int rows) const {
        for (int y = row0; y < row0 + rows; ++y) {
            for (int x = 0; x < out_width_; ++x) {
                const size_t p = static_cast<size_t>(y) * static_cast<size_t>(out_width_) +
                                 static_cast<size_t>(x);
                const float w = weight_[p];
                for (int c = 0; c < model_channels_; ++c) {
                    output_data[p * static_cast<size_t>(caller_channels) +
                                static_cast<size_t>(c)] =
                        w > 1e-6f ? acc_[p * static_cast<size_t>(model_channels_) +
                                         static_cast<size_t>(c)] / w
                                  : 0.0f;
                }
            }
        }
    }

    // Same, but the u8 path math (clamp+quantize, unweighted left untouched).
    void normalize_rows_u8(uint8_t* output_data, int caller_channels,
                           int row0, int rows) const {
        for (int y = row0; y < row0 + rows; ++y) {
            for (int x = 0; x < out_width_; ++x) {
                const size_t p = static_cast<size_t>(y) * static_cast<size_t>(out_width_) +
                                 static_cast<size_t>(x);
                const float w = weight_[p];
                if (w <= 1e-6f) {
                    continue;
                }
                for (int c = 0; c < model_channels_; ++c) {
                    const float v = std::clamp(
                        (acc_[p * static_cast<size_t>(model_channels_) +
                              static_cast<size_t>(c)] / w) * 255.0f, 0.0f, 255.0f);
                    output_data[p * static_cast<size_t>(caller_channels) +
                                static_cast<size_t>(c)] = static_cast<uint8_t>(v);
                }
            }
        }
    }

private:
    int out_width_;
    int out_height_;
    int model_channels_;
    TileProcessor processor_;  // for the real full-image blend_tile
    std::vector<float> acc_;
    std::vector<float> weight_;
};

struct CaseConfig {
    int width = 10;
    int height = 7;
    int channels = 3;
    int tile_size = 4;
    int overlap = 1;
    int batch_size = 1;
    int scale = 2;
    int model_channels = 3;
};

std::vector<TileRegion> reference_regions(const CaseConfig& cfg) {
    return TileProcessor{}.compute_tile_layout(cfg.width, cfg.height,
        TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size});
}

void run_float_case(const CaseConfig& cfg, bool expect_cancel_midway = false) {
    StubEngine engine(cfg.scale, cfg.model_channels);
    engine.set_memory_info(1u << 20, 1u << 20);  // plentiful: 1GB

    const int out_width = cfg.width * cfg.scale;
    const int out_height = cfg.height * cfg.scale;
    const bool alpha_split = cfg.channels == 4 && cfg.model_channels == 3;

    // Deterministic input in [0, 1] with exact float representation.
    std::vector<float> input(static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) *
                             static_cast<size_t>(cfg.channels));
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<float>(static_cast<int>(i % 251)) / 256.0f;
    }
    std::vector<float> output(static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
                                  static_cast<size_t>(cfg.channels),
                              -1.0f);

    std::atomic<bool> cancel{false};
    int completions_at_cancel = -1;
    std::function<void(const ProcessingProgress&)> progress = {};
    if (expect_cancel_midway) {
        progress = [&](const ProcessingProgress& p) {
            if (completions_at_cancel < 0 && p.completed_tiles >= 2) {
                completions_at_cancel = p.completed_tiles;
                cancel.store(true, std::memory_order_relaxed);
            }
        };
    }

    TileProcessor processor;
    auto result = processor.process_image(input.data(), output.data(), cfg.width, cfg.height,
                                          cfg.channels, engine,
                                          TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size},
                                          progress, cancel);
    if (expect_cancel_midway) {
        // Cancelling from the progress callback races the producer stage: the
        // failure surfaces either as the pipeline's own "Processing cancelled"
        // or as a batch failure wrapping the stub's cancel error. Both carry
        // "cancelled"; the deterministic contract is: the call fails, and the
        // callback saw at least two tiles before cancelling.
        CHECK(!result.has_value());
        if (!result.has_value()) {
            std::println(stderr, "  cancel error (expected): code={} {}",
                         result.error().code, result.error().message);
        }
        CHECK(result.error().message.find("cancelled") != std::string::npos);
        CHECK(completions_at_cancel >= 2);
        return;
    }

    CHECK(result.has_value());
    if (!result.has_value()) {
        std::println(stderr, "  engine error: {}", result.error().message);
    }

    // Reference: extract every region exactly like the pipeline does, apply the
    // stub transform, accumulate, normalize once.
    auto regions = reference_regions(cfg);
    CHECK(!regions.empty());
    const int model_channels = alpha_split ? 3 : cfg.channels;
    ReferenceMixer mixer(out_width, out_height, model_channels);
    for (const auto& region : regions) {
        auto tile = TileProcessor::extract_tile(input.data(), cfg.width, cfg.channels,
                                                model_channels, region);
        const size_t in_count =
            static_cast<size_t>(region.width) * region.height * static_cast<size_t>(model_channels);
        const size_t out_count =
            in_count * static_cast<size_t>(cfg.scale) * static_cast<size_t>(cfg.scale);
        // Separate output buffer: the stub reads pristine tile input; an
        // in-place transform would cascade tile[i % in_count] through the
        // values it already wrote.
        std::vector<float> tile_out(out_count);
        for (size_t i = 0; i < out_count; ++i) {
            tile_out[i] = tile[i % in_count] * 2.0f + 0.25f;
        }
        mixer.blend(tile_out, region, cfg.scale, cfg.overlap);
    }

    std::vector<float> expected_output(output.size(), 0.0f);
    mixer.normalize_rows_float(expected_output.data(), cfg.channels, 0, out_height);
    if (alpha_split) {
        std::vector<float> alpha_in(
            static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height));
        for (size_t i = 0; i < alpha_in.size(); ++i) {
            alpha_in[i] = input[i * static_cast<size_t>(cfg.channels) + 3];
        }
        std::vector<float> alpha_out(
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height));
        TileProcessor::bicubic_scale_f32(alpha_in.data(),
                                         static_cast<uint32_t>(cfg.width),
                                         static_cast<uint32_t>(cfg.height),
                                         alpha_out.data(),
                                         static_cast<uint32_t>(out_width),
                                         static_cast<uint32_t>(out_height));
        for (size_t p = 0; p < alpha_out.size(); ++p) {
            expected_output[p * static_cast<size_t>(cfg.channels) + 3] = alpha_out[p];
        }
    }

    {
        size_t bad = SIZE_MAX;
        for (size_t i = 0; i < output.size(); ++i) {
            if (std::memcmp(output.data() + i, expected_output.data() + i, sizeof(float)) != 0) {
                bad = i;
                break;
            }
        }
        if (bad != SIZE_MAX) {
            const size_t px = bad / static_cast<size_t>(cfg.channels);
            std::println(stderr,
                         "DIFF case {}x{} c={} tile={} ovl={} batch={} scale={} mc={}: "
                         "first bad value idx={} (px x={} y={} c={}): got {:.9g} want {:.9g}",
                         cfg.width, cfg.height, cfg.channels, cfg.tile_size, cfg.overlap,
                         cfg.batch_size, cfg.scale, cfg.model_channels, bad,
                         px % static_cast<size_t>(out_width), px / static_cast<size_t>(out_width),
                         bad % static_cast<size_t>(cfg.channels), output[bad], expected_output[bad]);
        }
    }
    CHECK(std::memcmp(output.data(), expected_output.data(), output.size() * sizeof(float)) == 0);
}

void run_u8_case(const CaseConfig& cfg, bool alpha_bicubic = true) {
    StubEngine engine(cfg.scale, cfg.model_channels);
    engine.set_memory_info(1u << 20, 1u << 20);

    const int out_width = cfg.width * cfg.scale;
    const int out_height = cfg.height * cfg.scale;
    const bool alpha_split = cfg.channels == 4 && alpha_bicubic && cfg.model_channels == 3;

    std::vector<uint8_t> input(static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) *
                               static_cast<size_t>(cfg.channels));
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<uint8_t>((i * 31 + 7) % 256);
    }
    std::vector<uint8_t> output(static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
                                    static_cast<size_t>(cfg.channels),
                                0xAB);

    std::atomic<bool> cancel{false};
    TileProcessor processor;
    auto result = processor.process_image_u8(input.data(), output.data(), cfg.width, cfg.height,
                                             cfg.channels, engine,
                                             TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size},
                                             {}, cancel, alpha_bicubic);
    CHECK(result.has_value());
    if (!result.has_value()) {
        std::println(stderr, "  engine error: {}", result.error().message);
    }

    auto regions = reference_regions(cfg);
    const int model_channels = alpha_split ? 3 : cfg.channels;
    ReferenceMixer mixer(out_width, out_height, model_channels);
    for (const auto& region : regions) {
        auto tile = TileProcessor::extract_tile_u8(input.data(), cfg.width, cfg.channels,
                                                   model_channels, region);
        const size_t in_count =
            static_cast<size_t>(region.width) * region.height * static_cast<size_t>(model_channels);
        const size_t out_count =
            in_count * static_cast<size_t>(cfg.scale) * static_cast<size_t>(cfg.scale);
        std::vector<float> tile_out(out_count);
        for (size_t i = 0; i < out_count; ++i) {
            tile_out[i] = tile[i % in_count] * 2.0f + 0.25f;
        }
        mixer.blend(tile_out, region, cfg.scale, cfg.overlap);
    }

    // Unweighted pixels stay untouched: reference starts from the sentinel
    // fill exactly like the pipeline's caller buffer.
    std::vector<uint8_t> expected_output(output.size(), 0xAB);
    mixer.normalize_rows_u8(expected_output.data(), cfg.channels, 0, out_height);
    if (alpha_split) {
        std::vector<uint8_t> alpha_in(
            static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height));
        for (size_t i = 0; i < alpha_in.size(); ++i) {
            alpha_in[i] = input[i * static_cast<size_t>(cfg.channels) + 3];
        }
        std::vector<uint8_t> alpha_out(
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height));
        TileProcessor::bicubic_scale_u8(alpha_in.data(),
                                        static_cast<uint32_t>(cfg.width),
                                        static_cast<uint32_t>(cfg.height),
                                        alpha_out.data(),
                                        static_cast<uint32_t>(out_width),
                                        static_cast<uint32_t>(out_height));
        for (size_t p = 0; p < alpha_out.size(); ++p) {
            expected_output[p * static_cast<size_t>(cfg.channels) + 3] = alpha_out[p];
        }
    }

    CHECK(std::memcmp(output.data(), expected_output.data(), output.size()) == 0);
}

struct BatchCallRecord {
    size_t batch_size = 0;
    int width = 0;
    int height = 0;
};

struct GpuU8Attempt {
    int tile_size = 0;
    int overlap = 0;
    int batch_size = 0;
};

// Configurable Vulkan-like stub engine for exercising GPU OOM fallback paths:
// supports batch-size OOM, tile-size OOM, mid-run OOM after N tiles,
// submit_stalled errors, and the GPU u8 queue OOM ladder.
class OomStubEngine final : public Engine {
public:
    OomStubEngine(int scale_factor, int model_input_channels)
        : scale_factor_(scale_factor), model_input_channels_(model_input_channels) {}

    size_t max_batch_size = 2;
    int max_tile_dim = 1024;
    int fail_after_tiles = -1;  // if >= 0, fail with OOM once successful_tiles >= fail_after_tiles
    bool fail_with_stalled = false;
    bool gpu_u8_tier = false;
    bool fail_gpu_u8 = false;

    std::vector<BatchCallRecord> batch_calls;
    std::vector<GpuU8Attempt> gpu_u8_attempts;
    int successful_tiles = 0;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        const size_t in_count =
            static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
        const size_t out_count =
            in_count * static_cast<size_t>(scale_factor_) * static_cast<size_t>(scale_factor_);
        for (size_t i = 0; i < out_count; ++i) {
            output[i] = input[i % in_count] * 2.0f + 0.25f;
        }
        return {};
    }

    auto process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs, int width,
                       int height, int channels,
                       const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        batch_calls.push_back(BatchCallRecord{inputs.size(), width, height});
        if (fail_with_stalled) {
            return std::unexpected(
                EngineError{kErrOutOfMemory, "Vulkan submit stalled", false, true});
        }
        if (inputs.size() > max_batch_size || width > max_tile_dim || height > max_tile_dim) {
            return std::unexpected(
                EngineError{kErrOutOfMemory, "Vulkan output empty (out of GPU memory)", true, false});
        }
        if (fail_after_tiles >= 0 && successful_tiles >= fail_after_tiles) {
            return std::unexpected(
                EngineError{kErrOutOfMemory, "Vulkan output empty (out of GPU memory)", true, false});
        }
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (fail_after_tiles >= 0 && successful_tiles >= fail_after_tiles) {
                return std::unexpected(
                    EngineError{kErrOutOfMemory, "Vulkan output empty (out of GPU memory)", true, false});
            }
            auto r = process(inputs[i], outputs[i], width, height, channels, cancel_flag);
            if (!r.has_value()) {
                return r;
            }
            ++successful_tiles;
        }
        return {};
    }

    bool supports_gpu_tile_pipeline_u8() const override { return gpu_u8_tier; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return gpu_u8_tier; }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        if (!tasks.empty()) {
            const auto& t = tasks.front();
            gpu_u8_attempts.push_back(
                GpuU8Attempt{t.config.tile_size, t.config.overlap, t.config.batch_size});
        }
        if (fail_gpu_u8) {
            return std::unexpected(
                EngineError{kErrOutOfMemory, "Vulkan output empty (out of GPU memory)", true, false});
        }
        return {};
    }

    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "oom-stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_input_channels_; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

private:
    int scale_factor_ = 2;
    int model_input_channels_ = 3;
};

std::vector<float> build_expected_float(const std::vector<float>& input, const CaseConfig& cfg) {
    const int out_width = cfg.width * cfg.scale;
    const int out_height = cfg.height * cfg.scale;
    const bool alpha_split = cfg.channels == 4 && cfg.model_channels == 3;
    auto regions = reference_regions(cfg);
    CHECK(!regions.empty());
    const int model_channels = alpha_split ? 3 : cfg.channels;
    ReferenceMixer mixer(out_width, out_height, model_channels);
    for (const auto& region : regions) {
        auto tile = TileProcessor::extract_tile(input.data(), cfg.width, cfg.channels,
                                                model_channels, region);
        const size_t in_count =
            static_cast<size_t>(region.width) * region.height * static_cast<size_t>(model_channels);
        const size_t out_count =
            in_count * static_cast<size_t>(cfg.scale) * static_cast<size_t>(cfg.scale);
        std::vector<float> tile_out(out_count);
        for (size_t i = 0; i < out_count; ++i) {
            tile_out[i] = tile[i % in_count] * 2.0f + 0.25f;
        }
        mixer.blend(tile_out, region, cfg.scale, cfg.overlap);
    }

    std::vector<float> expected_output(
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(cfg.channels),
        0.0f);
    mixer.normalize_rows_float(expected_output.data(), cfg.channels, 0, out_height);
    if (alpha_split) {
        std::vector<float> alpha_in(
            static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height));
        for (size_t i = 0; i < alpha_in.size(); ++i) {
            alpha_in[i] = input[i * static_cast<size_t>(cfg.channels) + 3];
        }
        std::vector<float> alpha_out(
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height));
        TileProcessor::bicubic_scale_f32(alpha_in.data(),
                                         static_cast<uint32_t>(cfg.width),
                                         static_cast<uint32_t>(cfg.height),
                                         alpha_out.data(),
                                         static_cast<uint32_t>(out_width),
                                         static_cast<uint32_t>(out_height));
        for (size_t p = 0; p < alpha_out.size(); ++p) {
            expected_output[p * static_cast<size_t>(cfg.channels) + 3] = alpha_out[p];
        }
    }
    return expected_output;
}

std::vector<uint8_t> build_expected_u8(const std::vector<uint8_t>& input, const CaseConfig& cfg,
                                       bool alpha_bicubic, uint8_t sentinel = 0xAB) {
    const int out_width = cfg.width * cfg.scale;
    const int out_height = cfg.height * cfg.scale;
    const bool alpha_split = cfg.channels == 4 && alpha_bicubic && cfg.model_channels == 3;
    auto regions = reference_regions(cfg);
    const int model_channels = alpha_split ? 3 : cfg.channels;
    ReferenceMixer mixer(out_width, out_height, model_channels);
    for (const auto& region : regions) {
        auto tile = TileProcessor::extract_tile_u8(input.data(), cfg.width, cfg.channels,
                                                   model_channels, region);
        const size_t in_count =
            static_cast<size_t>(region.width) * region.height * static_cast<size_t>(model_channels);
        const size_t out_count =
            in_count * static_cast<size_t>(cfg.scale) * static_cast<size_t>(cfg.scale);
        std::vector<float> tile_out(out_count);
        for (size_t i = 0; i < out_count; ++i) {
            tile_out[i] = tile[i % in_count] * 2.0f + 0.25f;
        }
        mixer.blend(tile_out, region, cfg.scale, cfg.overlap);
    }

    std::vector<uint8_t> expected_output(
        static_cast<size_t>(out_width) * static_cast<size_t>(out_height) *
            static_cast<size_t>(cfg.channels),
        sentinel);
    mixer.normalize_rows_u8(expected_output.data(), cfg.channels, 0, out_height);
    if (alpha_split) {
        std::vector<uint8_t> alpha_in(
            static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height));
        for (size_t i = 0; i < alpha_in.size(); ++i) {
            alpha_in[i] = input[i * static_cast<size_t>(cfg.channels) + 3];
        }
        std::vector<uint8_t> alpha_out(
            static_cast<size_t>(out_width) * static_cast<size_t>(out_height));
        TileProcessor::bicubic_scale_u8(alpha_in.data(),
                                        static_cast<uint32_t>(cfg.width),
                                        static_cast<uint32_t>(cfg.height),
                                        alpha_out.data(),
                                        static_cast<uint32_t>(out_width),
                                        static_cast<uint32_t>(out_height));
        for (size_t p = 0; p < alpha_out.size(); ++p) {
            expected_output[p * static_cast<size_t>(cfg.channels) + 3] = alpha_out[p];
        }
    }
    return expected_output;
}

} // namespace

int main() {
    // 0. BicubicWorkerPool must start with 0 background threads before first use.
    {
        const auto st = detail::bicubic_worker_pool_stats();
        CHECK(st.live_workers == 0);
        CHECK(st.running_threads == 0);
    }

    // 1. Single tile: image fits in one tile, no neighbors, plain identity-ish
    //    blending with a single weight of 1.
    {
        CaseConfig cfg;
        cfg.width = 3;
        cfg.height = 2;
        cfg.tile_size = 8;
        cfg.overlap = 1;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 2. Multi-tile with overlap: tiles smaller than the image, ramps on all
    //    interior borders, row-band merging must cut through tile interiors.
    {
        CaseConfig cfg;
        cfg.width = 10;
        cfg.height = 7;
        cfg.tile_size = 4;
        cfg.overlap = 1;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 3. Edges not filling tiles: dimensions are not multiples of the layout
    //    step, so the last row/column of tiles is clipped.
    {
        CaseConfig cfg;
        cfg.width = 11;
        cfg.height = 9;
        cfg.tile_size = 4;
        cfg.overlap = 2;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 4. batch_size > 1: batching groups same-sized tiles; the blend order and
    //    result must be unchanged.
    {
        CaseConfig cfg;
        cfg.width = 12;
        cfg.height = 8;
        cfg.tile_size = 4;
        cfg.overlap = 1;
        cfg.batch_size = 4;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 5. RGBA -> RGB alpha split (float path only): net sees 3 channels, the
    //    4th output channel comes from the host bicubic.
    {
        CaseConfig cfg;
        cfg.width = 7;
        cfg.height = 5;
        cfg.channels = 4;
        cfg.tile_size = 4;
        cfg.overlap = 1;
        cfg.model_channels = 3;
        run_float_case(cfg);
        // u8 path: alpha bicubic bypass
        run_u8_case(cfg, /*alpha_bicubic=*/true);
    }

    // 6. Scale factor 4 (the memory-heavy default target).
    {
        CaseConfig cfg;
        cfg.width = 6;
        cfg.height = 5;
        cfg.tile_size = 4;
        cfg.overlap = 1;
        cfg.scale = 4;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 7. Zero overlap: every tile writes with weight 1; bands flush per row.
    {
        CaseConfig cfg;
        cfg.width = 9;
        cfg.height = 6;
        cfg.tile_size = 4;
        cfg.overlap = 0;
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 8. Ring cycling: enough output rows that band_count exceeds ring_slots,
    //    so the accumulator ring is reused several times inside one run. The
    //    original review found the missing geometry case (band_count vs
    //    ring_slots) was what let a ring bug slip through, so the geometry is
    //    asserted here as well as the byte-for-byte output.
    {
        CaseConfig cfg;
        cfg.width = 20;
        cfg.height = 20;
        cfg.tile_size = 8;
        cfg.overlap = 2;
        const auto regions = reference_regions(cfg);
        const auto geo = band_geometry::compute(
            regions, cfg.scale, TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size},
            cfg.height * cfg.scale);
        CHECK(geo.band_count == 4);
        CHECK(geo.ring_slots == 3);
        CHECK(static_cast<size_t>(geo.band_count) > geo.ring_slots);
        run_float_case(cfg);
        run_u8_case(cfg);

        // Same shape at scale 4 (the memory-heavy default target).
        cfg.scale = 4;
        const auto geo4 = band_geometry::compute(
            reference_regions(cfg), cfg.scale,
            TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, cfg.height * cfg.scale);
        CHECK(static_cast<size_t>(geo4.band_count) > geo4.ring_slots);
        run_float_case(cfg);
        run_u8_case(cfg);
    }

    // 10. Cancel midway: the pipeline reports "Processing cancelled" after at
    //    least two tiles completed.
    {
        CaseConfig cfg;
        cfg.width = 12;
        cfg.height = 8;
        cfg.tile_size = 4;
        cfg.overlap = 1;
        run_float_case(cfg, /*expect_cancel_midway=*/true);
    }

    // 11. Host-memory preflight: plentiful memory must not reject.
    {
        StubEngine engine(4, 3);
        engine.set_memory_info(65536, 1u << 20);  // 1GB available
        const int w = 128, h = 128;
        std::vector<float> input(static_cast<size_t>(w) * h * 3, 0.5f);
        std::vector<float> output(static_cast<size_t>(w) * h * 16 * 3, 0.0f);
        std::atomic<bool> cancel{false};
        TileProcessor processor;
        auto result = processor.process_image(input.data(), output.data(), w, h, 3, engine,
                                              TileConfig{64, 16, 1}, {}, cancel);
        CHECK(result.has_value());
        if (!result.has_value()) {
            std::println(stderr, "  engine error: {}", result.error().message);
        }
    }

    // 12. Host-memory preflight: a host that cannot hold the band working set
    //     plus the final output buffer is refused up front with the
    //     out-of-host-memory error, not std::bad_alloc mid-run.
    {
        StubEngine engine(4, 3);
        // Out = 512x512, 3ch. Band working set + final output ~ tens of MB.
        engine.set_memory_info(65536, 4);  // 4MB: holds the old full-image
        // acc+weight estimate exactly but not the band set + output buffer
        const int w = 128, h = 128;
        std::vector<float> input(static_cast<size_t>(w) * h * 3, 0.5f);
        std::vector<float> output(static_cast<size_t>(w) * h * 16 * 3, 0.0f);
        std::atomic<bool> cancel{false};
        TileProcessor processor;
        auto result = processor.process_image(input.data(), output.data(), w, h, 3, engine,
                                              TileConfig{64, 16, 1}, {}, cancel);
        CHECK(!result.has_value());
        if (!result.has_value()) {
            std::println(stderr, "  preflight error (expected): code={} {}",
                         result.error().code, result.error().message);
        }
        CHECK(result.error().code == kErrOutOfMemory);
        CHECK(result.error().message.find("out of host memory") != std::string::npos);
        CHECK(engine.process_calls == 0);  // refused before any inference
    }

    // 13. Host-side OOM batch downgrade: GPU_VULKAN bumps batch_size 1 -> 2;
    //     when batch_size > 1 OOMs, run_tiled_cpu_pipeline splits the batch into
    //     individual tiles and drops effective_batch_size = 1 for the rest of the
    //     image (covered for both UseLoadThread=true float and UseLoadThread=false
    //     u8 RGBA alpha-bicubic paths).
    {
        CaseConfig cfg;
        cfg.width = 76;
        cfg.height = 52;
        cfg.channels = 4;
        cfg.tile_size = 32;
        cfg.overlap = 4;
        cfg.batch_size = 1;
        cfg.scale = 2;
        cfg.model_channels = 3;
        const int out_w = cfg.width * cfg.scale;
        const int out_h = cfg.height * cfg.scale;

        // Float path (UseLoadThread=true)
        {
            OomStubEngine engine(cfg.scale, cfg.model_channels);
            engine.max_batch_size = 1;
            std::vector<float> input(
                static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) *
                static_cast<size_t>(cfg.channels));
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<float>(static_cast<int>(i % 251)) / 256.0f;
            }
            std::vector<float> output(
                static_cast<size_t>(out_w) * static_cast<size_t>(out_h) *
                static_cast<size_t>(cfg.channels), -1.0f);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image(
                input.data(), output.data(), cfg.width, cfg.height, cfg.channels, engine,
                TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, {}, cancel);
            CHECK(result.has_value());
            auto expected = build_expected_float(input, cfg);
            CHECK(std::memcmp(output.data(), expected.data(), output.size() * sizeof(float)) == 0);
            CHECK(!engine.batch_calls.empty());
            CHECK(engine.batch_calls.front().batch_size == 2);
            size_t multi_calls = 0;
            for (const auto& c : engine.batch_calls) {
                if (c.batch_size > 1) ++multi_calls;
            }
            CHECK(multi_calls == 1);  // downgraded to 1 for the rest of the image
        }

        // u8 RGBA alpha-bicubic path (UseLoadThread=false)
        {
            OomStubEngine engine(cfg.scale, cfg.model_channels);
            engine.max_batch_size = 1;
            std::vector<uint8_t> input(
                static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) *
                static_cast<size_t>(cfg.channels));
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<uint8_t>((i * 31 + 7) % 256);
            }
            std::vector<uint8_t> output(
                static_cast<size_t>(out_w) * static_cast<size_t>(out_h) *
                static_cast<size_t>(cfg.channels), 0xAB);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                input.data(), output.data(), cfg.width, cfg.height, cfg.channels, engine,
                TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, {}, cancel,
                /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            auto expected = build_expected_u8(input, cfg, /*alpha_bicubic=*/true);
            CHECK(std::memcmp(output.data(), expected.data(), output.size()) == 0);
            CHECK(!engine.batch_calls.empty());
            CHECK(engine.batch_calls.front().batch_size == 2);
            size_t multi_calls = 0;
            for (const auto& c : engine.batch_calls) {
                if (c.batch_size > 1) ++multi_calls;
            }
            CHECK(multi_calls == 1);
        }
    }

    // 14. Host-side OOM tile-size shrink & restart (128 -> 64 -> 32) with
    //     batch_size = 1, covering both float and u8 RowBandSink streaming.
    {
        CaseConfig init_cfg;
        init_cfg.width = 100;
        init_cfg.height = 80;
        init_cfg.channels = 4;
        init_cfg.tile_size = 128;
        init_cfg.overlap = 32;
        init_cfg.batch_size = 1;
        init_cfg.scale = 2;
        init_cfg.model_channels = 3;

        CaseConfig final_cfg = init_cfg;
        final_cfg.tile_size = 32;
        final_cfg.overlap = 8;

        const int out_w = init_cfg.width * init_cfg.scale;
        const int out_h = init_cfg.height * init_cfg.scale;

        // Float path restart
        {
            OomStubEngine engine(init_cfg.scale, init_cfg.model_channels);
            engine.max_batch_size = 1;
            engine.max_tile_dim = 32;
            std::vector<float> input(
                static_cast<size_t>(init_cfg.width) * static_cast<size_t>(init_cfg.height) *
                static_cast<size_t>(init_cfg.channels));
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<float>(static_cast<int>(i % 251)) / 256.0f;
            }
            std::vector<float> output(
                static_cast<size_t>(out_w) * static_cast<size_t>(out_h) *
                static_cast<size_t>(init_cfg.channels), -1.0f);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image(
                input.data(), output.data(), init_cfg.width, init_cfg.height, init_cfg.channels,
                engine, TileConfig{init_cfg.tile_size, init_cfg.overlap, init_cfg.batch_size},
                {}, cancel);
            CHECK(result.has_value());
            auto expected = build_expected_float(input, final_cfg);
            CHECK(std::memcmp(output.data(), expected.data(), output.size() * sizeof(float)) == 0);
            // At tile_size=32 after restart, batch_size stayed 1 (never re-bumped to 2).
            bool saw_32 = false;
            for (const auto& c : engine.batch_calls) {
                if (c.width <= 32 && c.height <= 32) {
                    saw_32 = true;
                    CHECK(c.batch_size == 1);
                }
            }
            CHECK(saw_32);
        }

        // u8 RGBA alpha-bicubic streaming RowBandSink restart (no duplicate rows)
        {
            OomStubEngine engine(init_cfg.scale, init_cfg.model_channels);
            engine.max_batch_size = 1;
            engine.max_tile_dim = 32;
            std::vector<uint8_t> input(
                static_cast<size_t>(init_cfg.width) * static_cast<size_t>(init_cfg.height) *
                static_cast<size_t>(init_cfg.channels));
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<uint8_t>((i * 31 + 7) % 256);
            }
            std::vector<uint8_t> streamed_output;
            int expected_next_row = 0;
            RowBandSink sink = [&](int row0, int rows, const uint8_t* rgba_rows) -> bool {
                CHECK(row0 == expected_next_row);
                expected_next_row += rows;
                const size_t bytes =
                    static_cast<size_t>(rows) * static_cast<size_t>(out_w) *
                    static_cast<size_t>(init_cfg.channels);
                streamed_output.insert(streamed_output.end(), rgba_rows, rgba_rows + bytes);
                return true;
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                input.data(), /*output_data=*/nullptr, init_cfg.width, init_cfg.height,
                init_cfg.channels, engine,
                TileConfig{init_cfg.tile_size, init_cfg.overlap, init_cfg.batch_size},
                {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(result.has_value());
            CHECK(expected_next_row == out_h);
            auto expected = build_expected_u8(input, final_cfg, /*alpha_bicubic=*/true, 0);
            CHECK(streamed_output.size() == expected.size());
            CHECK(std::memcmp(streamed_output.data(), expected.data(), expected.size()) == 0);
        }
    }

    // 15. Streaming sink guard (next_band_to_flush > 0 blocks restart) and
    //     recovery marker propagation (transient_gpu / submit_stalled).
    {
        // 15a. Once band 0 has been flushed to row_band_sink, a mid-run OOM
        //      must NOT restart with smaller tiles (which would emit duplicate
        //      rows), and must propagate transient_gpu cleanly.
        {
            OomStubEngine engine(2, 3);
            engine.max_batch_size = 1;
            // 100x100 with tile_size=64, overlap=16 -> 2x2=4 tiles.
            // Row 0 (tiles 0, 1) completes band 0 and flushes it; tile 2 OOMs.
            engine.fail_after_tiles = 2;
            std::vector<uint8_t> input(100u * 100u * 4u, 128);
            int rows_emitted = 0;
            RowBandSink sink = [&](int row0, int rows, const uint8_t*) -> bool {
                CHECK(row0 == rows_emitted);
                rows_emitted += rows;
                return true;
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                input.data(), nullptr, 100, 100, 4, engine, TileConfig{64, 16, 1},
                {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(!result.has_value());
            CHECK(rows_emitted > 0);
            CHECK(result.error().transient_gpu);
            CHECK(!result.error().submit_stalled);
            for (const auto& c : engine.batch_calls) {
                CHECK(c.width >= 36);  // never restarted at tile_size=32
            }
        }

        // 15b. submit_stalled is never retried (even on batch_size > 1) and
        //      propagates submit_stalled=true.
        {
            OomStubEngine engine(2, 3);
            engine.fail_with_stalled = true;
            std::vector<float> input(64u * 64u * 3u, 0.5f);
            std::vector<float> output(128u * 128u * 3u, 0.0f);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image(
                input.data(), output.data(), 64, 64, 3, engine, TileConfig{32, 4, 2},
                {}, cancel);
            CHECK(!result.has_value());
            CHECK(result.error().submit_stalled);
            CHECK(!result.error().transient_gpu);
            CHECK(engine.batch_calls.size() == 1);
        }

        // 15c. Unrecoverable OOM at tile_size=32 propagates transient_gpu=true.
        {
            OomStubEngine engine(2, 3);
            engine.max_tile_dim = 16;
            std::vector<float> input(64u * 64u * 3u, 0.5f);
            std::vector<float> output(128u * 128u * 3u, 0.0f);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image(
                input.data(), output.data(), 64, 64, 3, engine, TileConfig{32, 4, 1},
                {}, cancel);
            CHECK(!result.has_value());
            CHECK(result.error().transient_gpu);
            CHECK(!result.error().submit_stalled);
        }
    }

    // 16. process_image_u8 GPU u8 OOM ladder: drops batch_size to 1 at
    //     tile_size <= 64 and shrinks down to tile_size=32 before breaking to
    //     host-side blending.
    {
        CaseConfig init_cfg;
        init_cfg.width = 96;
        init_cfg.height = 72;
        init_cfg.channels = 3;
        init_cfg.tile_size = 128;
        init_cfg.overlap = 16;
        init_cfg.batch_size = 1;
        init_cfg.scale = 2;
        init_cfg.model_channels = 3;

        CaseConfig final_cfg = init_cfg;
        final_cfg.tile_size = 32;
        final_cfg.overlap = 8;

        OomStubEngine engine(init_cfg.scale, init_cfg.model_channels);
        engine.gpu_u8_tier = true;
        engine.fail_gpu_u8 = true;
        engine.max_batch_size = 1;
        engine.max_tile_dim = 32;

        std::vector<uint8_t> input(
            static_cast<size_t>(init_cfg.width) * static_cast<size_t>(init_cfg.height) *
            static_cast<size_t>(init_cfg.channels));
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<uint8_t>((i * 29 + 5) % 256);
        }
        std::vector<uint8_t> output(
            static_cast<size_t>(init_cfg.width * init_cfg.scale) *
                static_cast<size_t>(init_cfg.height * init_cfg.scale) *
                static_cast<size_t>(init_cfg.channels),
            0xAB);
        std::atomic<bool> cancel{false};
        TileProcessor processor;
        auto result = processor.process_image_u8(
            input.data(), output.data(), init_cfg.width, init_cfg.height, init_cfg.channels,
            engine, TileConfig{init_cfg.tile_size, init_cfg.overlap, init_cfg.batch_size},
            {}, cancel);
        CHECK(result.has_value());
        CHECK(engine.gpu_u8_attempts.size() == 4);
        CHECK(engine.gpu_u8_attempts[0].tile_size == 128 &&
              engine.gpu_u8_attempts[0].batch_size == 2);
        CHECK(engine.gpu_u8_attempts[1].tile_size == 64 &&
              engine.gpu_u8_attempts[1].batch_size == 2);
        CHECK(engine.gpu_u8_attempts[2].tile_size == 64 &&
              engine.gpu_u8_attempts[2].batch_size == 1);
        CHECK(engine.gpu_u8_attempts[3].tile_size == 32 &&
              engine.gpu_u8_attempts[3].batch_size == 1);
        auto expected = build_expected_u8(input, final_cfg, /*alpha_bicubic=*/true);
        CHECK(std::memcmp(output.data(), expected.data(), output.size()) == 0);
    }

    // 17. Multi-tile chunked band-ring scheduling + varying-edge-tile scratch
    //     hoist parity: replay chunked layout-order batching (chunk_cap = 4..16
    //     with band-conflict early break) over a multi-row grid, and verify
    //     varying-size edge tiles produce bit-identical output vs full-image
    //     reference blending.
    {
        CaseConfig cfg;
        cfg.width = 43;
        cfg.height = 37;
        cfg.channels = 3;
        cfg.tile_size = 16;
        cfg.overlap = 4;
        cfg.batch_size = 3;
        cfg.scale = 2;
        cfg.model_channels = 3;
        run_float_case(cfg);

        const auto regions = reference_regions(cfg);
        const int out_h = cfg.height * cfg.scale;
        const auto geo = band_geometry::compute(regions, cfg.scale,
            TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, out_h);
        for (size_t chunk_cap : {size_t{4}, size_t{7}, size_t{16}}) {
            std::vector<int> slot_band(geo.ring_slots, -1);
            int next_flush = 0;
            size_t cursor = 0;
            size_t chunks = 0;
            while (cursor < regions.size()) {
                size_t scheduled = 0;
                while (cursor < regions.size() && scheduled < chunk_cap) {
                    const int b0 = band_geometry::first_band(
                        regions[cursor].y, cfg.scale, geo.band_rows);
                    const int b1 = band_geometry::last_band(
                        regions[cursor].y, regions[cursor].height, cfg.scale, geo.band_rows);
                    bool conflict = false;
                    for (int b = b0; b <= b1; ++b) {
                        const int held = slot_band[band_geometry::slot_index(b, geo.ring_slots)];
                        if (held >= 0 && held != b) {
                            conflict = true;
                            break;
                        }
                    }
                    if (conflict) {
                        CHECK(scheduled > 0);
                        break;
                    }
                    for (int b = b0; b <= b1; ++b) {
                        slot_band[band_geometry::slot_index(b, geo.ring_slots)] = b;
                    }
                    ++cursor;
                    ++scheduled;
                }
                CHECK(scheduled > 0);
                while (next_flush < geo.band_count &&
                       band_geometry::is_final(geo.last_region, next_flush,
                                               static_cast<int>(cursor) - 1)) {
                    const size_t sidx = band_geometry::slot_index(next_flush, geo.ring_slots);
                    CHECK(slot_band[sidx] == next_flush);
                    slot_band[sidx] = -1;
                    ++next_flush;
                }
                ++chunks;
            }
            CHECK(next_flush == geo.band_count);
            CHECK(chunks < regions.size());
        }
    }

    // 18. Buffer recycle pool reuse across multi-tile batches (both float and u8)
    //     plus u8 mid-run cancellation and OOM tile-size restart.
    {
        class PointerTrackingEngine final : public Engine {
        public:
            explicit PointerTrackingEngine(int scale) : scale_(scale) {}
            auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
            auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
            auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override {
                return {};
            }
            auto process(const float* input, float* output, int width, int height, int channels,
                         const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
                if (cancel_flag.load(std::memory_order_relaxed)) {
                    return std::unexpected(EngineError{3, "Processing cancelled"});
                }
                const size_t in_count =
                    static_cast<size_t>(width) * static_cast<size_t>(height) *
                    static_cast<size_t>(channels);
                const size_t out_count =
                    in_count * static_cast<size_t>(scale_) * static_cast<size_t>(scale_);
                for (size_t i = 0; i < out_count; ++i) {
                    output[i] = input[i % in_count] * 2.0f + 0.25f;
                }
                return {};
            }
            auto process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs, int width,
                               int height, int channels,
                               const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
                if (width > max_tile_dim || height > max_tile_dim) {
                    return std::unexpected(EngineError{
                        kErrOutOfMemory, "Vulkan output empty (out of GPU memory)", true, false});
                }
                for (size_t i = 0; i < inputs.size(); ++i) {
                    ++total_tiles;
                    if (width == tracked_dim && height == tracked_dim) {
                        ++tracked_tiles;
                        unique_input_ptrs.insert(inputs[i]);
                        unique_output_ptrs.insert(outputs[i]);
                    }
                    auto r = process(inputs[i], outputs[i], width, height, channels, cancel_flag);
                    if (!r.has_value()) {
                        return r;
                    }
                }
                return {};
            }
            auto benchmark(int) -> float override { return 1.0f; }
            void unload_model() override {}
            auto current_device() const -> DeviceType override { return DeviceType::CPU; }
            bool is_initialized() const override { return true; }
            std::string model_name() const override { return "ptr-track"; }
            int get_scale_factor() const override { return scale_; }
            int model_input_channels() const override { return 3; }

            int max_tile_dim = 1024;
            int tracked_dim = 16;
            size_t total_tiles = 0;
            size_t tracked_tiles = 0;
            std::set<const float*> unique_input_ptrs;
            std::set<float*> unique_output_ptrs;
        private:
            int scale_ = 2;
        };

        // 18a. Multi-tile u8 run (6x6 = 36 full 16x16 tiles, batch_size=1):
        //      unique input/output storage addresses stay bounded (<= 6 batches)
        //      and output matches reference byte-for-byte.
        {
            CaseConfig cfg;
            cfg.width = 96;
            cfg.height = 96;
            cfg.channels = 3;
            cfg.tile_size = 16;
            cfg.overlap = 0;
            cfg.batch_size = 1;
            cfg.scale = 2;
            cfg.model_channels = 3;

            std::vector<uint8_t> input(
                static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) * 3u);
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<uint8_t>((i * 19 + 3) % 256);
            }
            std::vector<uint8_t> output(
                static_cast<size_t>(cfg.width * cfg.scale) *
                    static_cast<size_t>(cfg.height * cfg.scale) * 3u,
                0xAB);

            PointerTrackingEngine engine(cfg.scale);
            engine.tracked_dim = 16;
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto res = processor.process_image_u8(
                input.data(), output.data(), cfg.width, cfg.height, cfg.channels,
                engine, TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, {}, cancel);
            CHECK(res.has_value());
            CHECK(engine.tracked_tiles == 36);
            // ReadyQueueCapacity=1 -> at most 3 live input buffers and 6 live output buffers.
            CHECK(engine.unique_input_ptrs.size() <= 4);
            CHECK(engine.unique_output_ptrs.size() <= 6);
            CHECK(engine.unique_input_ptrs.size() < engine.tracked_tiles);
            CHECK(engine.unique_output_ptrs.size() < engine.tracked_tiles);
            auto expected = build_expected_u8(input, cfg, /*alpha_bicubic=*/true);
            CHECK(std::memcmp(output.data(), expected.data(), output.size()) == 0);
        }

        // 18b. Multi-tile float run (36 full 16x16 tiles, batch_size=1):
        //      unique input/output storage addresses stay bounded (<= 6 batches).
        {
            CaseConfig cfg;
            cfg.width = 96;
            cfg.height = 96;
            cfg.channels = 3;
            cfg.tile_size = 16;
            cfg.overlap = 0;
            cfg.batch_size = 1;
            cfg.scale = 2;
            cfg.model_channels = 3;

            std::vector<float> input(
                static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height) * 3u);
            for (size_t i = 0; i < input.size(); ++i) {
                input[i] = static_cast<float>(static_cast<int>(i % 251)) / 256.0f;
            }
            std::vector<float> output(
                static_cast<size_t>(cfg.width * cfg.scale) *
                    static_cast<size_t>(cfg.height * cfg.scale) * 3u,
                -1.0f);

            PointerTrackingEngine engine(cfg.scale);
            engine.tracked_dim = 16;
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto res = processor.process_image(
                input.data(), output.data(), cfg.width, cfg.height, cfg.channels,
                engine, TileConfig{cfg.tile_size, cfg.overlap, cfg.batch_size}, {}, cancel);
            CHECK(res.has_value());
            CHECK(engine.tracked_tiles == 36);
            // ReadyQueueCapacity=2 -> at most 4 live input buffers and 7 live output buffers.
            CHECK(engine.unique_input_ptrs.size() <= 5);
            CHECK(engine.unique_output_ptrs.size() <= 7);
            CHECK(engine.unique_input_ptrs.size() < engine.tracked_tiles);
            CHECK(engine.unique_output_ptrs.size() < engine.tracked_tiles);
            auto expected = build_expected_float(input, cfg);
            CHECK(std::memcmp(output.data(), expected.data(), output.size() * sizeof(float)) == 0);
        }

        // 18c. u8 mid-run cancellation with persistent load_stage + buffer pool.
        {
            std::vector<uint8_t> input(96u * 96u * 3u, 64);
            std::vector<uint8_t> output(192u * 192u * 3u, 0);
            PointerTrackingEngine engine(2);
            std::atomic<bool> cancel{false};
            int completed_at_cancel = -1;
            TileProcessor processor;
            auto res = processor.process_image_u8(
                input.data(), output.data(), 96, 96, 3, engine, TileConfig{16, 0, 1},
                [&](const ProcessingProgress& p) {
                    if (completed_at_cancel < 0 && p.completed_tiles >= 3) {
                        completed_at_cancel = p.completed_tiles;
                        cancel.store(true, std::memory_order_relaxed);
                    }
                },
                cancel);
            CHECK(!res.has_value());
            CHECK(res.error().message.find("cancelled") != std::string::npos);
            CHECK(completed_at_cancel >= 3);
        }

        // 18d. OOM tile-size restart (64 -> 32) drops stale buffers and reuses
        //      smaller buffers on the restarted pass.
        {
            std::vector<uint8_t> input(128u * 128u * 3u, 90);
            std::vector<uint8_t> output(256u * 256u * 3u, 0);
            PointerTrackingEngine engine(2);
            engine.max_tile_dim = 32;
            engine.tracked_dim = 32;
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto res = processor.process_image_u8(
                input.data(), output.data(), 128, 128, 3, engine, TileConfig{64, 0, 1}, {}, cancel);
            CHECK(res.has_value());
            CHECK(engine.tracked_tiles == 16);
            CHECK(engine.unique_input_ptrs.size() < engine.tracked_tiles);
            CHECK(engine.unique_output_ptrs.size() < engine.tracked_tiles);
        }
    }

    // 19. Persistent bicubic worker pool reuse (u8 + f32) and concurrent caller safety.
    {
        // Dimensions large enough to cross the parallel threshold (>= 256 KiB and >= 16 rows).
        constexpr uint32_t kSrcW = 512;
        constexpr uint32_t kSrcH = 160;
        constexpr uint32_t kDstW = 1024;
        constexpr uint32_t kDstH = 320;
        std::vector<uint8_t> src_u8(static_cast<size_t>(kSrcW) * kSrcH);
        std::vector<float> src_f32(static_cast<size_t>(kSrcW) * kSrcH);
        for (size_t i = 0; i < src_u8.size(); ++i) {
            src_u8[i] = static_cast<uint8_t>((i * 31u + 17u) & 0xFFu);
            src_f32[i] = static_cast<float>(src_u8[i]) / 255.0f;
        }

#ifdef __linux__
        auto snapshot_tids = []() -> std::set<std::string> {
            std::set<std::string> tids;
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task", ec)) {
                tids.insert(entry.path().filename().string());
            }
            return tids;
        };
        const auto tids_before_warmup = snapshot_tids();
#endif

        // Warm up the persistent worker pool once.
        std::vector<uint8_t> ref_u8(static_cast<size_t>(kDstW) * kDstH, 0);
        TileProcessor::bicubic_scale_u8(src_u8.data(), kSrcW, kSrcH, ref_u8.data(), kDstW, kDstH);
        std::vector<float> ref_f32(static_cast<size_t>(kDstW) * kDstH, 0.0f);
        TileProcessor::bicubic_scale_f32(src_f32.data(), kSrcW, kSrcH, ref_f32.data(), kDstW, kDstH);

#ifdef __linux__
        const auto tids_after_warmup = snapshot_tids();
        const unsigned hw = std::thread::hardware_concurrency();
        const size_t max_background_workers =
            static_cast<size_t>(std::clamp(hw == 0 ? 1u : hw, 1u, 8u)) - 1u;
        size_t new_workers = 0;
        for (const auto& tid : tids_after_warmup) {
            if (!tids_before_warmup.contains(tid)) {
                ++new_workers;
            }
        }
        CHECK(!tids_after_warmup.empty());
        CHECK(new_workers <= max_background_workers);
#endif

        // Subsequent u8 and f32 calls must reuse the exact same worker threads
        // and produce bit-identical output.
        std::vector<uint8_t> run_u8(ref_u8.size(), 0);
        std::vector<float> run_f32(ref_f32.size(), 0.0f);
        for (int iter = 0; iter < 4; ++iter) {
            TileProcessor::bicubic_scale_u8(src_u8.data(), kSrcW, kSrcH, run_u8.data(), kDstW, kDstH);
            CHECK(run_u8 == ref_u8);
            TileProcessor::bicubic_scale_f32(src_f32.data(), kSrcW, kSrcH, run_f32.data(), kDstW, kDstH);
            CHECK(std::memcmp(run_f32.data(), ref_f32.data(), ref_f32.size() * sizeof(float)) == 0);
#ifdef __linux__
            CHECK(snapshot_tids() == tids_after_warmup);
#endif
        }

        // Multi-band RGBA GPU queue upscale: each band is 1024x256 (>= 256 KiB, >= 16 rows)
        // and invokes BicubicRows<uint8_t>::scale_rows per band with zero new OS threads.
        class BandedBicubicGpuStub final : public Engine {
        public:
            auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
            auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
            auto load_model(const std::string&, const std::string&)
                -> std::expected<void, EngineError> override { return {}; }
            auto process(const float*, float*, int, int, int, const std::atomic<bool>&)
                -> std::expected<void, EngineError> override {
                return std::unexpected(EngineError{1, "unexpected host fallback"});
            }
            auto benchmark(int) -> float override { return 1.0f; }
            void unload_model() override {}
            auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
            bool is_initialized() const override { return true; }
            std::string model_name() const override { return "banded-bicubic-stub"; }
            int get_scale_factor() const override { return 2; }
            int model_input_channels() const override { return 3; }
            auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }
            bool supports_gpu_tile_pipeline_u8() const override { return true; }
            bool supports_gpu_tile_pipeline_u8_queue() const override { return true; }

            auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                            const std::atomic<bool>&)
                -> std::expected<void, EngineError> override {
                CHECK(tasks.size() == 1);
                const auto& task = tasks.front();
                CHECK(task.row_band_sink);
                const int out_w = task.input_width * 2;
                const int out_h = task.input_height * 2;
                const int out_ch = task.output_channels > 0 ? task.output_channels : task.channels;
                const int band_rows = 256;
                std::vector<uint8_t> rgb_band(
                    static_cast<size_t>(band_rows) * static_cast<size_t>(out_w) * static_cast<size_t>(out_ch), 42);
                for (int y0 = 0; y0 < out_h; y0 += band_rows) {
                    const int rows = std::min(band_rows, out_h - y0);
                    task.row_band_sink(y0, rows, rgb_band.data());
                    ++bands_emitted;
                }
                return {};
            }

            int bands_emitted = 0;
        };

        constexpr int kRgbaW = 512;
        constexpr int kRgbaH = 256;
        std::vector<uint8_t> rgba_in(static_cast<size_t>(kRgbaW) * kRgbaH * 4u, 0);
        std::vector<uint8_t> rgba_alpha_1x(static_cast<size_t>(kRgbaW) * kRgbaH, 0);
        for (size_t p = 0; p < rgba_alpha_1x.size(); ++p) {
            const uint8_t a = static_cast<uint8_t>((p * 13u + 7u) & 0xFFu);
            rgba_in[p * 4u + 0u] = 10;
            rgba_in[p * 4u + 1u] = 20;
            rgba_in[p * 4u + 2u] = 30;
            rgba_in[p * 4u + 3u] = a;
            rgba_alpha_1x[p] = a;
        }
        std::vector<uint8_t> rgba_out(static_cast<size_t>(kRgbaW * 2) * (kRgbaH * 2) * 4u, 0);
        BandedBicubicGpuStub gpu_stub;
        TileProcessor processor;
        std::atomic<bool> cancel{false};
        auto gpu_res = processor.process_image_u8(
            rgba_in.data(), rgba_out.data(), kRgbaW, kRgbaH, 4, gpu_stub,
            TileConfig{128, 0, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
        CHECK(gpu_res.has_value());
        CHECK(gpu_stub.bands_emitted == 2);
#ifdef __linux__
        CHECK(snapshot_tids() == tids_after_warmup);
#endif

        std::vector<uint8_t> expected_rgba_alpha(static_cast<size_t>(kRgbaW * 2) * (kRgbaH * 2), 0);
        TileProcessor::bicubic_scale_u8(
            rgba_alpha_1x.data(), static_cast<uint32_t>(kRgbaW), static_cast<uint32_t>(kRgbaH),
            expected_rgba_alpha.data(), static_cast<uint32_t>(kRgbaW * 2), static_cast<uint32_t>(kRgbaH * 2));
        for (size_t p = 0; p < expected_rgba_alpha.size(); ++p) {
            CHECK(rgba_out[p * 4u + 3u] == expected_rgba_alpha[p]);
        }

        // Concurrent callers: multiple threads calling bicubic_scale_u8 and bicubic_scale_f32
        // simultaneously must remain race-free and match the reference bit-for-bit.
        std::atomic<bool> all_match{true};
        std::vector<std::thread> callers;
        callers.reserve(4);
        for (int t = 0; t < 4; ++t) {
            callers.emplace_back([&, t]() {
                std::vector<uint8_t> local_u8(ref_u8.size(), 0);
                std::vector<float> local_f32(ref_f32.size(), 0.0f);
                for (int r = 0; r < 3; ++r) {
                    if ((t + r) % 2 == 0) {
                        TileProcessor::bicubic_scale_u8(
                            src_u8.data(), kSrcW, kSrcH, local_u8.data(), kDstW, kDstH);
                        if (local_u8 != ref_u8) {
                            all_match.store(false, std::memory_order_relaxed);
                        }
                    } else {
                        TileProcessor::bicubic_scale_f32(
                            src_f32.data(), kSrcW, kSrcH, local_f32.data(), kDstW, kDstH);
                        if (std::memcmp(local_f32.data(), ref_f32.data(),
                                        ref_f32.size() * sizeof(float)) != 0) {
                            all_match.store(false, std::memory_order_relaxed);
                        }
                    }
                }
            });
        }
        for (auto& th : callers) {
            th.join();
        }
        CHECK(all_match.load());

        // Idle eviction & clean respawn across repeated idle/wake cycles.
        const auto saved_timeout = detail::bicubic_worker_pool_idle_timeout();
        detail::set_bicubic_worker_pool_idle_timeout(std::chrono::milliseconds{25});
        auto wait_for_bicubic_idle = []() -> bool {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
            while (std::chrono::steady_clock::now() < deadline) {
                const auto st = detail::bicubic_worker_pool_stats();
                if (st.live_workers == 0 && st.running_threads == 0) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
            }
            return false;
        };
        CHECK(wait_for_bicubic_idle());
        for (int cycle = 0; cycle < 3; ++cycle) {
            std::vector<uint8_t> cycle_u8(ref_u8.size(), 0);
            TileProcessor::bicubic_scale_u8(src_u8.data(), kSrcW, kSrcH, cycle_u8.data(), kDstW, kDstH);
            CHECK(cycle_u8 == ref_u8);
            CHECK(wait_for_bicubic_idle());
        }
        detail::set_bicubic_worker_pool_idle_timeout(saved_timeout);
    }

    std::println("test_tile_band_pipeline: all OK");
    return 0;
}
