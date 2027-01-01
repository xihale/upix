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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <print>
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

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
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

    auto process_tiles_gpu(const float*, float*, int, int, int, const std::vector<TileRegion>&, const TileConfig&,
                           std::function<void(const ProcessingProgress&)>,
                           const std::atomic<bool>&,
                           RowBandSinkF32 = {}, int = 0) -> std::expected<void, EngineError> override {
        gpu_fast_path_calls++;
        return std::unexpected(EngineError{1, "GPU fast path should be bypassed under TTA"});
    }

    auto process_tiles_gpu_u8(const uint8_t*, uint8_t*, int, int, int, const std::vector<TileRegion>&,
                              const TileConfig&, std::function<void(const ProcessingProgress&)>,
                              const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        gpu_fast_path_calls++;
        return std::unexpected(EngineError{1, "GPU u8 fast path should be bypassed under TTA"});
    }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>&,
                                    const std::atomic<bool>&) -> std::expected<void, EngineError> override {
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
    for (int ch : {1, 3, 4}) {
        for (auto [w, h] : std::vector<std::pair<int, int>>{
                 {8, 8}, {7, 5}, {5, 9}, {1, 4}, {33, 31}, {65, 19}}) {
            std::vector<float> src(static_cast<size_t>(w) * static_cast<size_t>(h) *
                                   static_cast<size_t>(ch));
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

                // Verify fused final_scale path matches (init + src) * scale.
                constexpr float kInit = 0.25f;
                constexpr float kScale = 0.125f;
                std::fill(acc.begin(), acc.end(), kInit);
                tta::accumulate_inverse_transform_hwc(
                    tmp.data(), acc.data(), w, h, ch, t, kScale);
                for (size_t i = 0; i < src.size(); ++i) {
                    const float expected = (kInit + src[i]) * kScale;
                    CHECK(std::fabs(acc[i] - expected) < 1e-5f);
                }
            }
        }
    }

    // Large odd-dimension tile exceeding kParallelPixelThreshold (131072) to
    // exercise the multi-threaded worker pool and partial edge blocks.
    {
        constexpr int w = 385;
        constexpr int h = 383;
        constexpr int ch = 3;
        std::vector<float> src(static_cast<size_t>(w) * h * ch);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = static_cast<float>((i * 17) % 1009) * 0.001f;
        }
        std::vector<float> tmp(src.size());
        std::vector<float> acc(src.size());
        for (int t = 0; t < tta::kNumTransforms; ++t) {
            std::fill(acc.begin(), acc.end(), 0.0f);
            tta::apply_transform_hwc(src.data(), tmp.data(), w, h, ch, t);
            tta::accumulate_inverse_transform_hwc(tmp.data(), acc.data(), w, h, ch, t, 0.125f);
            for (size_t i = 0; i < src.size(); ++i) {
                CHECK(std::fabs(acc[i] - src[i] * 0.125f) < 1e-5f);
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

class GpuMultipassStubEngine final : public Engine {
public:
    explicit GpuMultipassStubEngine(int scale_factor, int model_channels = 3)
        : scale_factor_(scale_factor), model_channels_(model_channels) {}

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&)
        -> std::expected<void, EngineError> override {
        return {};
    }
    auto process(const float*, float*, int, int, int, const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
        return std::unexpected(EngineError{1, "unexpected host fallback in GpuMultipassStubEngine"});
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "gpu-multipass-stub"; }
    int get_scale_factor() const override { return scale_factor_; }
    int model_input_channels() const override { return model_channels_; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

    bool supports_gpu_tile_pipeline_u8() const override { return true; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return true; }

    struct CallRecord {
        const uint8_t* input_ptr = nullptr;
        uint8_t* output_ptr = nullptr;
        int input_width = 0;
        int input_height = 0;
        int channels = 0;
        bool had_sink = false;
    };

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>& cancel_flag)
        -> std::expected<void, EngineError> override {
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        CHECK(tasks.size() == 1);
        const auto& task = tasks.front();
        calls.push_back(CallRecord{
            task.input_data,
            task.output_data,
            task.input_width,
            task.input_height,
            task.channels,
            static_cast<bool>(task.row_band_sink),
        });

        const int out_w = task.input_width * scale_factor_;
        const int out_h = task.input_height * scale_factor_;
        const int ch = task.channels;
        const int in_ch = task.input_channels > 0 ? task.input_channels : ch;
        const int out_ch = task.output_channels > 0 ? task.output_channels : ch;
        auto fill_row = [&](uint8_t* dst_row, int oy) {
            const int iy = oy / scale_factor_;
            for (int ox = 0; ox < out_w; ++ox) {
                const int ix = ox / scale_factor_;
                const uint8_t* src_px =
                    task.input_data +
                    (static_cast<size_t>(iy) * static_cast<size_t>(task.input_width) + static_cast<size_t>(ix)) *
                        static_cast<size_t>(in_ch);
                uint8_t* dst_px = dst_row + static_cast<size_t>(ox) * static_cast<size_t>(out_ch);
                for (int c = 0; c < ch; ++c) {
                    dst_px[c] = static_cast<uint8_t>((src_px[c] + ox + oy + c * 7) & 0xFF);
                }
                for (int c = ch; c < out_ch; ++c) {
                    dst_px[c] = 0;
                }
            }
        };

        if (task.row_band_sink) {
            const int band0 = std::max(1, out_h / 2);
            auto emit_band = [&](int y0, int rows) {
                std::vector<uint8_t> band(static_cast<size_t>(rows) * static_cast<size_t>(out_w) *
                                          static_cast<size_t>(out_ch));
                for (int y = 0; y < rows; ++y) {
                    fill_row(band.data() +
                                 static_cast<size_t>(y) * static_cast<size_t>(out_w) * static_cast<size_t>(out_ch),
                             y0 + y);
                }
                task.row_band_sink(y0, rows, band.data());
            };
            emit_band(0, band0);
            if (out_h > band0) {
                emit_band(band0, out_h - band0);
            }
        } else {
            CHECK(task.output_data != nullptr);
            for (int oy = 0; oy < out_h; ++oy) {
                fill_row(task.output_data +
                             static_cast<size_t>(oy) * static_cast<size_t>(out_w) * static_cast<size_t>(out_ch),
                         oy);
            }
        }
        return {};
    }

    std::vector<CallRecord> calls;

private:
    int scale_factor_ = 2;
    int model_channels_ = 3;
};

void test_double_upscale_rgba_direct_alpha() {
    constexpr int w = 10;
    constexpr int h = 8;
    constexpr int ch = 4;
    constexpr int scale = 2;
    constexpr int final_w = w * scale * scale;
    constexpr int final_h = h * scale * scale;

    std::vector<uint8_t> input(static_cast<size_t>(w) * h * ch);
    std::vector<uint8_t> alpha_1x(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t p = static_cast<size_t>(y) * w + static_cast<size_t>(x);
            input[p * 4u + 0u] = static_cast<uint8_t>((x * 23 + y * 11 + 5) & 0xFF);
            input[p * 4u + 1u] = static_cast<uint8_t>((x * 13 + y * 31 + 19) & 0xFF);
            input[p * 4u + 2u] = static_cast<uint8_t>((x * 7 + y * 41 + 97) & 0xFF);
            const uint8_t a = static_cast<uint8_t>((x * 19 + y * 29 + 3) & 0xFF);
            input[p * 4u + 3u] = a;
            alpha_1x[p] = a;
        }
    }

    // Reference direct 1x -> S^2x bicubic alpha.
    std::vector<uint8_t> expected_alpha(static_cast<size_t>(final_w) * final_h, 0);
    TileProcessor::bicubic_scale_u8(
        alpha_1x.data(), static_cast<uint32_t>(w), static_cast<uint32_t>(h),
        expected_alpha.data(), static_cast<uint32_t>(final_w), static_cast<uint32_t>(final_h));

    TileConfig cfg;
    cfg.tile_size = 8;
    cfg.overlap = 2;
    cfg.batch_size = 1;
    cfg.tta_mode = false;
    TileProcessor processor;
    std::atomic<bool> cancel{false};

    // 1. Host-side two-pass RGBA with 3-channel model: streaming vs whole-frame
    //    parity and exact direct 1x -> S^2x alpha.
    {
        AsymmetricStubEngine eng_full(scale, /*model_channels=*/3, false);
        std::vector<uint8_t> out_full(static_cast<size_t>(final_w) * final_h * ch, 0);
        auto res_full = processor.process_image_u8_multipass(
            input.data(), out_full.data(), w, h, ch, eng_full, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/true);
        CHECK(res_full.has_value());

        AsymmetricStubEngine eng_stream(scale, /*model_channels=*/3, false);
        std::vector<uint8_t> out_stream(out_full.size(), 0);
        int rows_seen = 0;
        RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
            CHECK(y0 == rows_seen);
            rows_seen += rows;
            const size_t row_bytes = static_cast<size_t>(final_w) * ch;
            std::memcpy(out_stream.data() + static_cast<size_t>(y0) * row_bytes,
                        data, static_cast<size_t>(rows) * row_bytes);
        };
        auto res_stream = processor.process_image_u8_multipass(
            input.data(), nullptr, w, h, ch, eng_stream, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/true, std::move(sink));
        CHECK(res_stream.has_value());
        CHECK(rows_seen == final_h);
        CHECK(out_full == out_stream);

        for (size_t p = 0; p < expected_alpha.size(); ++p) {
            CHECK(out_full[p * 4u + 3u] == expected_alpha[p]);
        }
    }

    // 2. GPU u8 queue tier: Pass 1 writes 3-channel mid_image directly (no alpha
    //    sink), Pass 2 reads mid_image directly with zero rgb_input copy
    //    (pass2.input_ptr == pass1.output_ptr), and merges direct 1x -> S^2x alpha.
    {
        GpuMultipassStubEngine gpu_full(scale, /*model_channels=*/3);
        std::vector<uint8_t> out_full(static_cast<size_t>(final_w) * final_h * ch, 0);
        auto res_full = processor.process_image_u8_multipass(
            input.data(), out_full.data(), w, h, ch, gpu_full, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/true);
        CHECK(res_full.has_value());
        CHECK(gpu_full.calls.size() == 2);
        CHECK(gpu_full.calls[0].channels == 3);
        CHECK(gpu_full.calls[0].output_ptr != nullptr);
        CHECK(!gpu_full.calls[0].had_sink);
        CHECK(gpu_full.calls[1].channels == 3);
        CHECK(gpu_full.calls[1].input_ptr == gpu_full.calls[0].output_ptr);
        CHECK(gpu_full.calls[1].output_ptr == nullptr);
        CHECK(gpu_full.calls[1].had_sink);

        GpuMultipassStubEngine gpu_stream(scale, /*model_channels=*/3);
        std::vector<uint8_t> out_stream(out_full.size(), 0);
        int rows_seen = 0;
        RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
            CHECK(y0 == rows_seen);
            rows_seen += rows;
            const size_t row_bytes = static_cast<size_t>(final_w) * ch;
            std::memcpy(out_stream.data() + static_cast<size_t>(y0) * row_bytes,
                        data, static_cast<size_t>(rows) * row_bytes);
        };
        auto res_stream = processor.process_image_u8_multipass(
            input.data(), nullptr, w, h, ch, gpu_stream, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/true, std::move(sink));
        CHECK(res_stream.has_value());
        CHECK(rows_seen == final_h);
        CHECK(gpu_stream.calls.size() == 2);
        CHECK(gpu_stream.calls[1].input_ptr == gpu_stream.calls[0].output_ptr);
        CHECK(out_full == out_stream);

        for (size_t p = 0; p < expected_alpha.size(); ++p) {
            CHECK(out_full[p * 4u + 3u] == expected_alpha[p]);
        }
    }

    // 3. 4-channel model and enable_alpha_bicubic == false keep 4 channels on both passes.
    {
        GpuMultipassStubEngine gpu_4ch(scale, /*model_channels=*/4);
        std::vector<uint8_t> out_4ch(static_cast<size_t>(final_w) * final_h * ch, 0);
        auto res_4ch = processor.process_image_u8_multipass(
            input.data(), out_4ch.data(), w, h, ch, gpu_4ch, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/true);
        CHECK(res_4ch.has_value());
        CHECK(gpu_4ch.calls.size() == 2);
        CHECK(gpu_4ch.calls[0].channels == 4);
        CHECK(gpu_4ch.calls[1].channels == 4);

        GpuMultipassStubEngine gpu_nobypass(scale, /*model_channels=*/3);
        std::vector<uint8_t> out_nobypass(static_cast<size_t>(final_w) * final_h * ch, 0);
        auto res_nobypass = processor.process_image_u8_multipass(
            input.data(), out_nobypass.data(), w, h, ch, gpu_nobypass, cfg,
            /*double_upscale=*/true, {}, cancel, /*enable_alpha_bicubic=*/false);
        CHECK(res_nobypass.has_value());
        CHECK(gpu_nobypass.calls.size() == 2);
        CHECK(gpu_nobypass.calls[0].channels == 4);
        CHECK(gpu_nobypass.calls[1].channels == 4);
    }
}

class BatchTrackingStubEngine final : public Engine {
public:
    explicit BatchTrackingStubEngine(int scale_factor, int model_channels = 3,
                                     size_t oom_above_batch = 0)
        : inner_(scale_factor, model_channels, /*advertise_gpu_u8=*/true),
          oom_above_batch_(oom_above_batch) {}

    auto initialize(DeviceType d, int gpu = -1) -> std::expected<void, EngineError> override {
        return inner_.initialize(d, gpu);
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return inner_.list_devices(); }
    auto load_model(const std::string& p, const std::string& b) -> std::expected<void, EngineError> override {
        return inner_.load_model(p, b);
    }
    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        return inner_.process(input, output, width, height, channels, cancel_flag);
    }

    auto process_batch(const std::vector<const float*>& inputs, const std::vector<float*>& outputs, int width,
                       int height, int channels,
                       const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        batch_sizes.push_back(inputs.size());
        if (oom_above_batch_ > 0 && inputs.size() > oom_above_batch_) {
            oom_injections++;
            return std::unexpected(EngineError{kErrOutOfMemory, "Simulated GPU out of memory"});
        }
        return inner_.process_batch(inputs, outputs, width, height, channels, cancel_flag);
    }

    bool supports_gpu_tile_pipeline() const override { return true; }
    bool supports_gpu_tile_pipeline_u8() const override { return true; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return true; }
    auto benchmark(int n) -> float override { return inner_.benchmark(n); }
    void unload_model() override { inner_.unload_model(); }
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "batch-track-stub"; }
    int get_scale_factor() const override { return inner_.get_scale_factor(); }
    int model_input_channels() const override { return inner_.model_input_channels(); }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

    int total_process_calls() const { return inner_.process_calls.load(); }

    std::vector<size_t> batch_sizes;
    int oom_injections = 0;

private:
    AsymmetricStubEngine inner_;
    size_t oom_above_batch_ = 0;
};

void test_tta_batching_and_oom_fallback() {
    constexpr int ch = 3;
    constexpr int scale = 2;
    TileProcessor processor;
    std::atomic<bool> cancel{false};

    // 1. Square single tile: process_batch should be called 2 times (4 orientations
    //    per same-shape submit) instead of 8 serial calls.
    {
        constexpr int w = 16;
        constexpr int h = 16;
        std::vector<float> input(static_cast<size_t>(w) * h * ch);
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<float>((i * 41 + 7) % 251) / 255.0f;
        }
        TileConfig cfg;
        cfg.tile_size = 16;
        cfg.overlap = 0;
        cfg.batch_size = 1;
        cfg.tta_mode = true;

        BatchTrackingStubEngine engine(scale, ch);
        std::vector<float> output(static_cast<size_t>(w * scale) * (h * scale) * ch, 0.0f);
        auto res = processor.process_image(
            input.data(), output.data(), w, h, ch, engine, cfg, {}, cancel);
        CHECK(res.has_value());
        CHECK(engine.batch_sizes.size() == 2);
        CHECK(engine.batch_sizes[0] == 4);
        CHECK(engine.batch_sizes[1] == 4);
        CHECK(engine.total_process_calls() == 8);
    }

    // 2. Non-square single tile: 2 same-shape groups ({0,2,4,6} and {1,3,5,7}).
    {
        constexpr int w = 11;
        constexpr int h = 7;
        std::vector<float> input(static_cast<size_t>(w) * h * ch);
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<float>((i * 37) % 251) / 255.0f;
        }
        TileConfig cfg;
        cfg.tile_size = 16;
        cfg.overlap = 0;
        cfg.batch_size = 1;
        cfg.tta_mode = true;

        BatchTrackingStubEngine engine(scale, ch);
        std::vector<float> output(static_cast<size_t>(w * scale) * (h * scale) * ch, 0.0f);
        auto res = processor.process_image(
            input.data(), output.data(), w, h, ch, engine, cfg, {}, cancel);
        CHECK(res.has_value());
        CHECK(engine.batch_sizes.size() == 2);
        CHECK(engine.batch_sizes[0] == 4);
        CHECK(engine.batch_sizes[1] == 4);
        CHECK(engine.total_process_calls() == 8);
    }

    // 3. Simulated OOM fallback: multi-tile run where batches > 2 (and then > 1)
    //    fail with kErrOutOfMemory must degrade cleanly and match the no-OOM output.
    {
        constexpr int w = 12;
        constexpr int h = 10;
        std::vector<float> input(static_cast<size_t>(w) * h * ch);
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<float>((i * 53 + 13) % 251) / 255.0f;
        }
        TileConfig cfg;
        cfg.tile_size = 6;
        cfg.overlap = 0;
        cfg.batch_size = 2;
        cfg.tta_mode = true;

        BatchTrackingStubEngine ref_eng(scale, ch, /*oom_above_batch=*/0);
        std::vector<float> ref_out(static_cast<size_t>(w * scale) * (h * scale) * ch, 0.0f);
        auto ref_res = processor.process_image(
            input.data(), ref_out.data(), w, h, ch, ref_eng, cfg, {}, cancel);
        CHECK(ref_res.has_value());
        // 4 tiles (2x2) with batch_size=2 => 2 batches x 2 orientation groups = 4 submits (< 32).
        CHECK(ref_eng.batch_sizes.size() < 8 * 4);

        for (size_t oom_cap : {size_t{2}, size_t{1}}) {
            BatchTrackingStubEngine oom_eng(scale, ch, /*oom_above_batch=*/oom_cap);
            std::vector<float> oom_out(ref_out.size(), 0.0f);
            auto oom_res = processor.process_image(
                input.data(), oom_out.data(), w, h, ch, oom_eng, cfg, {}, cancel);
            CHECK(oom_res.has_value());
            CHECK(oom_eng.oom_injections >= 1);
            CHECK(oom_eng.total_process_calls() == 8 * 4);
            for (size_t i = 0; i < ref_out.size(); ++i) {
                CHECK(std::fabs(oom_out[i] - ref_out[i]) < 1e-5f);
            }
        }
    }
}

void test_tta_worker_pool_lazy_spawn_and_idle_eviction() {
    // Global singleton must start with 0 background threads before first use.
    CHECK(tta::detail::worker_pool().live_worker_count() == 0);
    CHECK(tta::detail::worker_pool().running_thread_count() == 0);

    tta::detail::WorkerPool pool(std::chrono::milliseconds{25});
    CHECK(pool.live_worker_count() == 0);
    CHECK(pool.running_thread_count() == 0);

    auto wait_for_idle_exit = [&pool]() -> bool {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
        while (std::chrono::steady_clock::now() < deadline) {
            if (pool.live_worker_count() == 0 && pool.running_thread_count() == 0) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return false;
    };

    constexpr size_t kTasks = 64;
    for (int cycle = 0; cycle < 3; ++cycle) {
        std::vector<std::atomic<int>> hits(kTasks);
        for (auto& h : hits) {
            h.store(0, std::memory_order_relaxed);
        }
        pool.parallel_for(kTasks, [&](size_t idx) noexcept { hits[idx].fetch_add(1, std::memory_order_relaxed); });
        for (size_t i = 0; i < kTasks; ++i) {
            CHECK(hits[i].load(std::memory_order_relaxed) == 1);
        }
        CHECK(wait_for_idle_exit());
    }

    // Concurrent caller inline fallback: while one caller holds run_mutex_,
    // a second caller completes inline without blocking or deadlocking.
    std::atomic<bool> in_first{false};
    std::atomic<bool> release_first{false};
    std::thread holder([&]() {
        pool.parallel_for(8, [&](size_t idx) noexcept {
            if (idx == 0) {
                in_first.store(true, std::memory_order_release);
                while (!release_first.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{1});
                }
            }
        });
    });
    while (!in_first.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    std::atomic<int> inline_sum{0};
    pool.parallel_for(
        16, [&](size_t idx) noexcept { inline_sum.fetch_add(static_cast<int>(idx), std::memory_order_relaxed); });
    CHECK(inline_sum.load() == 16 * 15 / 2);
    release_first.store(true, std::memory_order_release);
    holder.join();
    CHECK(wait_for_idle_exit());
}

} // namespace

int main() {
    test_tta_worker_pool_lazy_spawn_and_idle_eviction();
    test_dihedral_invertibility();
    test_tta_averaging_and_gpu_bypass();
    test_tta_rgba_streaming_and_cancel();
    test_tta_batching_and_oom_fallback();
    test_double_upscale_multipass();
    test_double_upscale_rgba_direct_alpha();
    std::println("test_tta_and_double_upscale: PASS");
    return 0;
}
