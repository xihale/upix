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
#include <print>
#include <string>
#include <utility>
#include <vector>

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

    auto initialize(DeviceType /*preferred*/) -> expected<void, EngineError> override {
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&)
        -> expected<void, EngineError> override {
        return {};
    }

    auto process(const float* input, float* output, int width, int height,
                 int channels, const std::atomic<bool>& cancel_flag)
        -> expected<void, EngineError> override {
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

    int process_calls = 0;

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
        std::vector<uint8_t> alpha_in(
            static_cast<size_t>(cfg.width) * static_cast<size_t>(cfg.height));
        for (size_t i = 0; i < alpha_in.size(); ++i) {
            alpha_in[i] = static_cast<uint8_t>(std::lround(std::clamp(
                input[i * static_cast<size_t>(cfg.channels) + 3], 0.0f, 1.0f) * 255.0f));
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
            expected_output[p * static_cast<size_t>(cfg.channels) + 3] =
                static_cast<float>(alpha_out[p]) / 255.0f;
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

} // namespace

int main() {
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

    std::println("test_tile_band_pipeline: all OK");
    return 0;
}
