// Unit tests for 8-way tiled TTA (dihedral D4 transforms, averaging, GPU fast-path
// bypass, RGBA alpha bypass + RowBandSink streaming, monotonic progress, cancellation)
// and two-pass neural double-upscale orchestration (dimensions, streaming Pass 2,
// 16384 px limit enforcement, monotonic progress, cancellation between passes).
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/tile_processor.hpp"
#include "core/tta.hpp"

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

// Asymmetric stub engine: output depends on orientation (top-left gradient bias),
// so the 8 TTA orientations produce distinct outputs whose inverse-transformed
// average can be verified against an exact reference.
class AsymmetricStubEngine final : public Engine {
public:
    explicit AsymmetricStubEngine(int scale_factor, int model_channels = 3,
                                  bool advertise_gpu_u8 = false)
        : scale_factor_(scale_factor),
          model_channels_(model_channels),
          advertise_gpu_u8_(advertise_gpu_u8) {}

    auto initialize(DeviceType, int = -1) -> expected<void, EngineError> override { return {}; }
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
        const int call_idx = process_calls.fetch_add(1, std::memory_order_relaxed);
        if (cancel_after_calls > 0 && call_idx + 1 >= cancel_after_calls && external_cancel) {
            external_cancel->store(true, std::memory_order_relaxed);
        }
        const int out_w = width * scale_factor_;
        const int out_h = height * scale_factor_;
        for (int oy = 0; oy < out_h; ++oy) {
            const int iy = oy / scale_factor_;
            for (int ox = 0; ox < out_w; ++ox) {
                const int ix = ox / scale_factor_;
                // Orientation-sensitive bias: depends on (ox, oy) in the transformed frame.
                const float bias =
                    0.05f * (static_cast<float>(ox) / static_cast<float>(std::max(1, out_w - 1))) +
                    0.03f * (static_cast<float>(oy) / static_cast<float>(std::max(1, out_h - 1)));
                for (int c = 0; c < channels; ++c) {
                    const float v = input[(static_cast<size_t>(iy) * static_cast<size_t>(width) +
                                           static_cast<size_t>(ix)) *
                                              static_cast<size_t>(channels) +
                                          static_cast<size_t>(c)];
                    output[(static_cast<size_t>(oy) * static_cast<size_t>(out_w) +
                            static_cast<size_t>(ox)) *
                               static_cast<size_t>(channels) +
                           static_cast<size_t>(c)] = std::clamp(v * 0.8f + bias, 0.0f, 1.0f);
                }
            }
        }
        return {};
    }

    bool supports_gpu_tile_pipeline() const override { return advertise_gpu_u8_; }
    bool supports_gpu_tile_pipeline_u8() const override { return advertise_gpu_u8_; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return advertise_gpu_u8_; }

    auto process_tiles_gpu(const float*, float*, int, int, int,
                           const std::vector<TileRegion>&, const TileConfig&,
                           std::function<void(const ProcessingProgress&)>,
                           const std::atomic<bool>&)
        -> expected<void, EngineError> override {
        gpu_fast_path_calls++;
        return std::unexpected(EngineError{1, "GPU fast path should be bypassed under TTA"});
    }

    auto process_tiles_gpu_u8(const uint8_t*, uint8_t*, int, int, int,
                              const std::vector<TileRegion>&, const TileConfig&,
                              std::function<void(const ProcessingProgress&)>,
                              const std::atomic<bool>&)
        -> expected<void, EngineError> override {
        gpu_fast_path_calls++;
        return std::unexpected(EngineError{1, "GPU u8 fast path should be bypassed under TTA"});
    }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>&,
                                    const std::atomic<bool>&)
        -> expected<void, EngineError> override {
        gpu_fast_path_calls++;
        return std::unexpected(EngineError{1, "GPU u8 queue fast path should be bypassed under TTA"});
    }

    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override {
        return advertise_gpu_u8_ ? DeviceType::GPU_VULKAN : DeviceType::CPU;
    }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "asym-stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_channels_; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

    std::atomic<int> process_calls{0};
    int gpu_fast_path_calls = 0;
    int cancel_after_calls = 0;
    std::atomic<bool>* external_cancel = nullptr;

private:
    int scale_factor_ = 2;
    int model_channels_ = 3;
    bool advertise_gpu_u8_ = false;
};

void test_dihedral_invertibility() {
    for (auto [w, h] : std::vector<std::pair<int, int>>{{8, 8}, {7, 5}, {5, 9}, {1, 4}}) {
        constexpr int ch = 3;
        std::vector<float> src(static_cast<size_t>(w) * static_cast<size_t>(h) * ch);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<float>(i + 1) * 0.01f;
        }
        std::vector<float> tmp(src.size());
        std::vector<float> acc(src.size());
        for (int t = 0; t < tta::kNumTransforms; ++t) {
            std::fill(tmp.begin(), tmp.end(), -1.0f);
            std::fill(acc.begin(), acc.end(), 0.0f);
            tta::apply_transform_hwc(src.data(), tmp.data(), w, h, ch, t);
            tta::accumulate_inverse_transform_hwc(tmp.data(), acc.data(), w, h, ch, t);
            for (size_t i = 0; i < src.size(); ++i) {
                CHECK(std::fabs(acc[i] - src[i]) < 1e-6f);
            }
        }
    }
}

void test_tta_averaging_and_gpu_bypass() {
    // Non-square image with multiple tiles (including non-square edge tiles)
    // on an engine advertising GPU-u8 fast path. TTA must bypass GPU-u8 fast
    // path, call process() 8x per tile, and match the exact 8-way average.
    constexpr int w = 11;
    constexpr int h = 7;
    constexpr int ch = 3;
    constexpr int scale = 2;
    std::vector<float> input(static_cast<size_t>(w) * h * ch);
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<float>((i * 37) % 251) / 255.0f;
    }

    // Single tile covering the whole non-square image so we can compare directly
    // against a reference 8-way average without blend-ramp differences.
    TileConfig cfg;
    cfg.tile_size = 16;
    cfg.overlap = 0;
    cfg.batch_size = 1;
    cfg.tta_mode = true;

    AsymmetricStubEngine engine(scale, ch, /*advertise_gpu_u8=*/true);
    TileProcessor processor;
    std::vector<float> output(static_cast<size_t>(w * scale) * (h * scale) * ch, 0.0f);
    std::atomic<bool> cancel{false};

    int last_done = 0;
    int progress_events = 0;
    auto res = processor.process_image(
        input.data(), output.data(), w, h, ch, engine, cfg,
        [&](const ProcessingProgress& p) {
            CHECK(p.total_tiles == 8);
            CHECK(p.completed_tiles >= last_done);
            last_done = p.completed_tiles;
            progress_events++;
        },
        cancel);
    CHECK(res.has_value());
    CHECK(engine.gpu_fast_path_calls == 0);
    CHECK(engine.process_calls.load() == 8);
    CHECK(last_done == 8);
    CHECK(progress_events == 8);

    // Compute exact reference 8-way average.
    const int out_w = w * scale;
    const int out_h = h * scale;
    std::vector<float> ref_acc(output.size(), 0.0f);
    std::vector<float> t_in(input.size());
    std::vector<float> t_out(output.size());
    AsymmetricStubEngine ref_eng(scale, ch, false);
    for (int t = 0; t < tta::kNumTransforms; ++t) {
        const auto [tw, th] = tta::transformed_dims(t, w, h);
        tta::apply_transform_hwc(input.data(), t_in.data(), w, h, ch, t);
        auto r = ref_eng.process(t_in.data(), t_out.data(), tw, th, ch, cancel);
        CHECK(r.has_value());
        tta::accumulate_inverse_transform_hwc(t_out.data(), ref_acc.data(), out_w, out_h, ch, t);
    }
    for (size_t i = 0; i < output.size(); ++i) {
        CHECK(std::fabs(output[i] - ref_acc[i] * 0.125f) < 1e-5f);
    }
}

void test_tta_rgba_streaming_and_cancel() {
    constexpr int w = 12;
    constexpr int h = 10;
    constexpr int ch = 4;
    constexpr int scale = 2;
    std::vector<uint8_t> input(static_cast<size_t>(w) * h * ch);
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<uint8_t>((i * 53 + 17) & 0xFF);
    }

    TileConfig cfg;
    cfg.tile_size = 6;
    cfg.overlap = 2;
    cfg.batch_size = 2;
    cfg.tta_mode = true;

    // Full-frame u8 run with RGBA alpha bypass.
    AsymmetricStubEngine eng_full(scale, 3, /*advertise_gpu_u8=*/true);
    std::vector<uint8_t> out_full(static_cast<size_t>(w * scale) * (h * scale) * ch, 0);
    std::atomic<bool> cancel{false};
    TileProcessor processor;
    auto res_full = processor.process_image_u8(
        input.data(), out_full.data(), w, h, ch, eng_full, cfg, {}, cancel, true);
    CHECK(res_full.has_value());
    CHECK(eng_full.gpu_fast_path_calls == 0);

    // Streaming RowBandSink run with RGBA alpha bypass must match byte-for-byte.
    AsymmetricStubEngine eng_stream(scale, 3, /*advertise_gpu_u8=*/true);
    std::vector<uint8_t> out_stream(out_full.size(), 0);
    int rows_seen = 0;
    RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
        CHECK(y0 == rows_seen);
        rows_seen += rows;
        const size_t row_bytes = static_cast<size_t>(w * scale) * ch;
        std::memcpy(out_stream.data() + static_cast<size_t>(y0) * row_bytes,
                    data, static_cast<size_t>(rows) * row_bytes);
    };
    auto res_stream = processor.process_image_u8(
        input.data(), nullptr, w, h, ch, eng_stream, cfg, {}, cancel, true, std::move(sink));
    CHECK(res_stream.has_value());
    CHECK(rows_seen == h * scale);
    CHECK(out_full == out_stream);

    // Cancellation mid-TTA must stop before all 8 sub-passes finish.
    AsymmetricStubEngine eng_cancel(scale, 3, false);
    std::atomic<bool> cancel_mid{false};
    eng_cancel.cancel_after_calls = 3;
    eng_cancel.external_cancel = &cancel_mid;
    std::vector<uint8_t> out_cancel(out_full.size(), 0);
    auto res_cancel = processor.process_image_u8(
        input.data(), out_cancel.data(), w, h, ch, eng_cancel, cfg, {}, cancel_mid, true);
    CHECK(!res_cancel.has_value());
    CHECK(res_cancel.error().message.find("cancelled") != std::string::npos);
    CHECK(eng_cancel.process_calls.load() < 8 * 4);
}

void test_double_upscale_multipass() {
    constexpr int w = 8;
    constexpr int h = 6;
    constexpr int ch = 3;
    constexpr int scale = 2;  // two-pass => 4x (32x24)
    std::vector<uint8_t> input(static_cast<size_t>(w) * h * ch);
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<uint8_t>((i * 29 + 11) & 0xFF);
    }

    TileConfig cfg;
    cfg.tile_size = 8;
    cfg.overlap = 2;
    cfg.batch_size = 1;
    cfg.tta_mode = false;

    AsymmetricStubEngine engine(scale, ch, false);
    TileProcessor processor;
    std::atomic<bool> cancel{false};

    // 1. Streaming Pass 2 via RowBandSink + monotonic progress across Pass 1 and Pass 2.
    const int final_w = w * scale * scale;
    const int final_h = h * scale * scale;
    std::vector<uint8_t> out_stream(static_cast<size_t>(final_w) * final_h * ch, 0);
    int rows_seen = 0;
    RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
        CHECK(y0 == rows_seen);
        rows_seen += rows;
        const size_t row_bytes = static_cast<size_t>(final_w) * ch;
        std::memcpy(out_stream.data() + static_cast<size_t>(y0) * row_bytes,
                    data, static_cast<size_t>(rows) * row_bytes);
    };

    int last_done = 0;
    int last_total = 0;
    auto res = processor.process_image_u8_multipass(
        input.data(), nullptr, w, h, ch, engine, cfg, /*double_upscale=*/true,
        [&](const ProcessingProgress& p) {
            CHECK(p.total_tiles > 0);
            CHECK(p.completed_tiles >= last_done);
            last_done = p.completed_tiles;
            last_total = p.total_tiles;
        },
        cancel, true, std::move(sink));
    CHECK(res.has_value());
    CHECK(rows_seen == final_h);
    CHECK(last_done == last_total && last_total > 1);

    // 2. Compare against whole-frame two-pass output (must match byte-for-byte).
    AsymmetricStubEngine engine2(scale, ch, false);
    std::vector<uint8_t> out_full(out_stream.size(), 0);
    auto res_full = processor.process_image_u8_multipass(
        input.data(), out_full.data(), w, h, ch, engine2, cfg, /*double_upscale=*/true,
        {}, cancel, true);
    CHECK(res_full.has_value());
    CHECK(out_full == out_stream);

    // 3. Oversized input (> 16384 px final edge) fails fast BEFORE Pass 1 runs.
    AsymmetricStubEngine engine_4x(4, ch, false);
    uint8_t dummy_in[3] = {1, 2, 3};
    uint8_t dummy_out[3] = {0, 0, 0};
    auto res_oversize = processor.process_image_u8_multipass(
        dummy_in, dummy_out, 1025, 16, ch, engine_4x, cfg, /*double_upscale=*/true,
        {}, cancel, true);
    CHECK(!res_oversize.has_value());
    CHECK(engine_4x.process_calls.load() == 0);

    // 4. Cancellation between Pass 1 and Pass 2 stops Pass 2 from running.
    AsymmetricStubEngine engine_cancel(scale, ch, false);
    std::atomic<bool> cancel_between{false};
    engine_cancel.cancel_after_calls = 1;  // Pass 1 has 1 tile (8x6 with tile_size=8)
    engine_cancel.external_cancel = &cancel_between;
    std::vector<uint8_t> out_cancel(out_stream.size(), 0);
    auto res_cancel = processor.process_image_u8_multipass(
        input.data(), out_cancel.data(), w, h, ch, engine_cancel, cfg, /*double_upscale=*/true,
        {}, cancel_between, true);
    CHECK(!res_cancel.has_value());
    CHECK(res_cancel.error().code == 2);
    CHECK(engine_cancel.process_calls.load() == 1);
}

} // namespace

int main() {
    test_dihedral_invertibility();
    test_tta_averaging_and_gpu_bypass();
    test_tta_rgba_streaming_and_cancel();
    test_double_upscale_multipass();
    std::println("test_tta_and_double_upscale: PASS");
    return 0;
}
