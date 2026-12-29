// TileProcessor::process_image_u8 GPU-tier routing tests.
//
// process_image_u8 has two GPU tiers: the banded queue pipeline
// (Engine::process_tiles_gpu_u8_queue, row-band accumulators — the one the band
// geometry work covers) and the legacy whole-image-u8 pipeline
// (Engine::process_tiles_gpu_u8, a full-image accumulator). Before this test
// the tile processor only ever called the legacy tier, so the two tiers could
// drift apart silently.
//
// A stub Vulkan engine records which tier was called with what, and this test
// pins the routing contract:
//   1. the queue tier is preferred when the engine reports it (legacy untouched),
//   2. the tier gets the caller's buffers, dimensions and a valid region list
//      (the task struct is borrowed for the duration of the call only),
//   3. an OOM from the queue tier keeps walking the shrink ladder on the
//      banded tier (it is the lower-memory path — a shrink is what helps),
//   4. a non-OOM failure from the queue tier falls back to the legacy tier with
//      the same geometry instead of failing the job,
//   5. an engine without the queue tier still goes through the legacy tier.
//
// Built as `test_tile_u8_gpu_route`.
#include "core/engine.hpp"
#include "core/tile_processor.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <print>
#include <string>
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

// Fills the caller's output with a tier-specific byte so the test can tell
// which tier produced the result.
constexpr uint8_t kQueueMarker = 0x5A;
constexpr uint8_t kLegacyMarker = 0xA5;

class GpuStubEngine final : public Engine {
public:
    GpuStubEngine(bool queue_tier, int fail_queue_times = 0,
                  bool queue_error_is_oom = false, int fail_legacy_times = 0)
        : queue_tier_(queue_tier),
          fail_queue_times_(fail_queue_times),
          queue_error_is_oom_(queue_error_is_oom),
          fail_legacy_times_(fail_legacy_times) {}

    // Retry-classification knobs for the recovery cases (set directly by the
    // test after construction): the bits the stub's errors are stamped with.
    bool queue_error_transient = false;
    bool queue_error_stalled = false;
    bool legacy_error_transient = false;
    bool legacy_error_stalled = false;
    int model_channels = 3;
    // When true, the queue stub synthesizes multi-band RGB output (split into
    // two bands) and invokes task.row_band_sink when present. When
    // fail_after_first_band is also true, the first failure happens AFTER band
    // 0 has been emitted to task.row_band_sink (simulating a mid-run OOM).
    bool emit_sink_bands = false;
    bool fail_after_first_band = false;
    int host_process_calls = 0;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float* in, float* out, int w, int h, int c,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        host_process_calls++;
        (void)in;
        if (out != nullptr) {
            const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h) *
                             static_cast<size_t>(scale_ * scale_ * c);
            std::fill_n(out, n, 0.25f);
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "gpu-stub"; }
    int get_scale_factor() const override { return scale_; }
    int model_input_channels() const override { return model_channels; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

    bool supports_gpu_tile_pipeline_u8() const override { return true; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return queue_tier_; }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        (void)cancel_flag;
        queue_calls++;
        queue_task_count = tasks.size();
        const bool succeeded = consume_queue_success();
        if (cancel_flag.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        if (!tasks.empty()) {
            const auto& task = tasks.front();
            queue_input_ptr = task.input_data;
            queue_output_ptr = task.output_data;
            queue_in_w = task.input_width;
            queue_in_h = task.input_height;
            queue_channels = task.channels;
            queue_input_channels = task.input_channels > 0 ? task.input_channels : task.channels;
            queue_output_channels = task.output_channels > 0 ? task.output_channels : task.channels;
            queue_had_sink = static_cast<bool>(task.row_band_sink);
            if (task.input_data != nullptr && task.input_width > 0 && task.input_height > 0 &&
                queue_input_channels > 0) {
                const size_t in_bytes = static_cast<size_t>(task.input_width) * static_cast<size_t>(task.input_height) *
                                        static_cast<size_t>(queue_input_channels);
                queue_captured_input.assign(task.input_data, task.input_data + in_bytes);
            }
            queue_regions_size = task.regions != nullptr ? task.regions->size() : 0;
            queue_regions_null = task.regions == nullptr;
            if (task.regions != nullptr && !task.regions->empty()) {
                queue_first_region = task.regions->front();
                queue_region_sum = 0;
                for (const auto& region : *task.regions) {
                    queue_region_sum += region.x * 1000003u + region.y * 10007u +
                                        region.width * 131u + region.height;
                }
            }
            queue_tile_sizes.push_back(task.config.tile_size);
            queue_overlaps.push_back(task.config.overlap);
            queue_batch_sizes.push_back(task.config.batch_size);
            if (emit_sink_bands && task.row_band_sink) {
                const int out_w = task.input_width * scale_;
                const int out_h = task.input_height * scale_;
                const int out_ch = queue_output_channels;
                const int band0_rows = std::max(1, out_h / 2);
                auto make_band = [&](int y0, int rows) {
                    std::vector<uint8_t> buf(
                        static_cast<size_t>(rows) * static_cast<size_t>(out_w) * static_cast<size_t>(out_ch), 0u);
                    for (int y = 0; y < rows; ++y) {
                        for (int x = 0; x < out_w; ++x) {
                            const size_t idx =
                                (static_cast<size_t>(y) * static_cast<size_t>(out_w) + static_cast<size_t>(x)) *
                                static_cast<size_t>(out_ch);
                            for (int c = 0; c < task.channels; ++c) {
                                buf[idx + static_cast<size_t>(c)] = static_cast<uint8_t>(
                                    ((y0 + y) * 19 + x * 7 + c * 53 + 17) & 0xFF);
                            }
                        }
                    }
                    return buf;
                };
                if (!succeeded && fail_after_first_band) {
                    auto b0 = make_band(0, band0_rows);
                    task.row_band_sink(0, band0_rows, b0.data());
                } else if (succeeded) {
                    auto b0 = make_band(0, band0_rows);
                    task.row_band_sink(0, band0_rows, b0.data());
                    if (out_h > band0_rows) {
                        auto b1 = make_band(band0_rows, out_h - band0_rows);
                        task.row_band_sink(band0_rows, out_h - band0_rows, b1.data());
                    }
                }
            } else if (task.output_data != nullptr && succeeded) {
                const size_t out_bytes = static_cast<size_t>(task.input_width) *
                                         static_cast<size_t>(task.input_height) *
                                         static_cast<size_t>(scale_ * scale_ * task.channels);
                std::memset(task.output_data, kQueueMarker, out_bytes);
            }
        }
        if (!succeeded) {
            if (queue_error_is_oom_) {
                return std::unexpected(EngineError{kErrOutOfMemory, "stub: out of GPU memory",
                                                   queue_error_transient,
                                                   queue_error_stalled});
            }
            return std::unexpected(EngineError{211, "stub: queue tier unavailable",
                                               queue_error_transient,
                                               queue_error_stalled});
        }
        return {};
    }

    auto process_tiles_gpu_u8(const uint8_t* input, uint8_t* output, int width, int height, int channels,
                              const std::vector<TileRegion>& regions, const TileConfig& config,
                              std::function<void(const ProcessingProgress&)>,
                              const std::atomic<bool>& cancel_flag) -> std::expected<void, EngineError> override {
        (void)cancel_flag;
        legacy_calls++;
        legacy_input_ptr = input;
        legacy_output_ptr = output;
        legacy_in_w = width;
        legacy_in_h = height;
        legacy_channels = channels;
        if (input != nullptr && width > 0 && height > 0 && channels > 0) {
            const size_t in_bytes = static_cast<size_t>(width) *
                                    static_cast<size_t>(height) *
                                    static_cast<size_t>(channels);
            legacy_captured_input.assign(input, input + in_bytes);
        }
        legacy_regions_size = regions.size();
        legacy_tile_sizes.push_back(config.tile_size);
        if (fail_legacy_times_ > 0) {
            --fail_legacy_times_;
            return std::unexpected(EngineError{212, "stub: legacy tier failed",
                                               legacy_error_transient,
                                               legacy_error_stalled});
        }
        if (output != nullptr) {
            if (emit_sink_bands) {
                const int out_w = width * scale_;
                const int out_h = height * scale_;
                for (int y = 0; y < out_h; ++y) {
                    for (int x = 0; x < out_w; ++x) {
                        const size_t idx =
                            (static_cast<size_t>(y) * static_cast<size_t>(out_w) +
                             static_cast<size_t>(x)) * static_cast<size_t>(channels);
                        for (int c = 0; c < channels; ++c) {
                            output[idx + static_cast<size_t>(c)] = static_cast<uint8_t>(
                                (y * 19 + x * 7 + c * 53 + 17) & 0xFF);
                        }
                    }
                }
            } else {
                const size_t out_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) *
                                         static_cast<size_t>(scale_ * scale_ * channels);
                std::memset(output, kLegacyMarker, out_bytes);
            }
        }
        return {};
    }

    // Call accounting.
    int queue_calls = 0;
    int legacy_calls = 0;
    size_t queue_task_count = 0;
    const uint8_t* queue_input_ptr = nullptr;
    uint8_t* queue_output_ptr = nullptr;
    int queue_in_w = 0;
    int queue_in_h = 0;
    int queue_channels = 0;
    int queue_input_channels = 0;
    int queue_output_channels = 0;
    bool queue_had_sink = false;
    std::vector<uint8_t> queue_captured_input;
    size_t queue_regions_size = 0;
    size_t queue_region_sum = 0;
    bool queue_regions_null = true;
    TileRegion queue_first_region{};
    std::vector<int> queue_tile_sizes;
    std::vector<int> queue_overlaps;
    std::vector<int> queue_batch_sizes;
    const uint8_t* legacy_input_ptr = nullptr;
    uint8_t* legacy_output_ptr = nullptr;
    int legacy_in_w = 0;
    int legacy_in_h = 0;
    int legacy_channels = 0;
    std::vector<uint8_t> legacy_captured_input;
    size_t legacy_regions_size = 0;
    std::vector<int> legacy_tile_sizes;

private:
    bool consume_queue_success() {
        if (fail_queue_times_ > 0) {
            --fail_queue_times_;
            return false;
        }
        return true;
    }

    bool queue_tier_ = true;
    int fail_queue_times_ = 0;
    bool queue_error_is_oom_ = false;
    int fail_legacy_times_ = 0;
    int scale_ = 2;
};

struct Harness {
    static constexpr int kWidth = 9;
    static constexpr int kHeight = 7;
    static constexpr int kChannels = 3;

    std::vector<uint8_t> input;
    std::vector<uint8_t> output;
    std::atomic<bool> cancel{false};

    Harness() {
        input.resize(static_cast<size_t>(kWidth) * kHeight * kChannels);
        for (size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<uint8_t>((i * 37 + 11) % 256);
        }
        output.assign(static_cast<size_t>(kWidth * 2) * (kHeight * 2) * kChannels, 0xEE);
    }

    auto run(Engine& engine, int tile_size = 128, int overlap = 16,
             int batch_size = 1) -> std::expected<void, TileProcessorError> {
        TileProcessor processor;
        return processor.process_image_u8(input.data(), output.data(), kWidth, kHeight, kChannels,
                                          engine, TileConfig{tile_size, overlap, batch_size}, {},
                                          cancel, /*enable_alpha_bicubic=*/true);
    }

    auto all_output_is(uint8_t value) const -> bool {
        for (uint8_t b : output) {
            if (b != value) return false;
        }
        return true;
    }

    auto expected_regions(int tile_size, int overlap) const -> size_t {
        return TileProcessor{}.compute_tile_layout(kWidth, kHeight,
                                                   TileConfig{tile_size, overlap, 1}).size();
    }
};

} // namespace

int main() {
    // 1. Queue tier preferred: the banded pipeline runs, the legacy tier is
    //    not touched, and the task carries the caller's buffers/geometry with a
    //    live region list.
    {
        GpuStubEngine engine(/*queue_tier=*/true);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(result.has_value());
        CHECK(engine.queue_calls == 1);
        CHECK(engine.legacy_calls == 0);
        CHECK(engine.queue_task_count == 1);
        CHECK(!engine.queue_regions_null);
        CHECK(engine.queue_input_ptr == h.input.data());
        CHECK(engine.queue_output_ptr == h.output.data());
        CHECK(engine.queue_in_w == Harness::kWidth);
        CHECK(engine.queue_in_h == Harness::kHeight);
        CHECK(engine.queue_channels == Harness::kChannels);
        CHECK(engine.queue_regions_size == h.expected_regions(4, 1));
        CHECK(engine.queue_first_region.x == 0);
        CHECK(engine.queue_first_region.y == 0);
        CHECK(engine.queue_first_region.width == 4);
        CHECK(engine.queue_first_region.height == 4);
        CHECK(h.all_output_is(kQueueMarker));
    }

    // 2. Same geometry as a direct compute_tile_layout call (the queue task
    //    must not be handed a different layout than the host path would use).
    {
        GpuStubEngine queue_engine(/*queue_tier=*/true);
        Harness queue_run;
        CHECK(queue_run.run(queue_engine, 5, 2).has_value());

        GpuStubEngine legacy_engine(/*queue_tier=*/false);
        Harness legacy_run;
        CHECK(legacy_run.run(legacy_engine, 5, 2).has_value());

        CHECK(queue_engine.queue_regions_size == legacy_engine.legacy_regions_size);
        CHECK(queue_engine.queue_in_w == legacy_engine.legacy_in_w);
        CHECK(queue_engine.queue_in_h == legacy_engine.legacy_in_h);
        CHECK(queue_engine.queue_channels == legacy_engine.legacy_channels);
    }

    // 3. OOM on the queue tier keeps the shrink ladder on the banded tier (the
    //    lower-memory path) and never silently promotes to the full-image
    //    accumulator at the original tile size.
    {
        GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                             /*queue_error_is_oom=*/true);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/128, /*overlap=*/16);
        CHECK(result.has_value());
        CHECK(engine.queue_calls == 2);
        CHECK(engine.legacy_calls == 0);
        CHECK(engine.queue_tile_sizes.size() == 2);
        CHECK(engine.queue_tile_sizes[0] == 128);
        CHECK(engine.queue_tile_sizes[1] == 64);  // halved by the ladder
        CHECK(h.all_output_is(kQueueMarker));
    }

    // 4. Non-OOM failure on the queue tier falls back to the legacy tier with
    //    the same geometry, and the legacy tier's output is what the caller gets.
    {
        GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                             /*queue_error_is_oom=*/false);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(result.has_value());
        CHECK(engine.queue_calls == 1);
        CHECK(engine.legacy_calls == 1);
        CHECK(engine.legacy_tile_sizes.size() == 1);
        CHECK(engine.legacy_tile_sizes[0] == 4);  // same geometry, no shrink
        CHECK(engine.legacy_input_ptr == h.input.data());
        CHECK(engine.legacy_output_ptr == h.output.data());
        CHECK(engine.legacy_regions_size == h.expected_regions(4, 1));
        CHECK(h.all_output_is(kLegacyMarker));
    }

    // 5. Engine without the queue tier: straight to the legacy tier.
    {
        GpuStubEngine engine(/*queue_tier=*/false);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(result.has_value());
        CHECK(engine.queue_calls == 0);
        CHECK(engine.legacy_calls == 1);
        CHECK(h.all_output_is(kLegacyMarker));
    }

    // 6. Non-OOM failure on both tiers is reported, not swallowed.
    {
        GpuStubEngine engine(/*queue_tier=*/false, 0, false, /*fail_legacy_times=*/1);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(result.error().message.find("stub: legacy tier failed") != std::string::npos);
        CHECK(engine.queue_calls == 0);
        CHECK(engine.legacy_calls == 1);
    }

    // 7. A cancelled run is reported as cancelled, not retried on the legacy
    //    tier (the queue tier's cancel error must not be mistaken for a
    //    capability failure).
    {
        GpuStubEngine engine(/*queue_tier=*/true);
        Harness h;
        h.cancel.store(true, std::memory_order_relaxed);
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(result.error().code == 2);
        CHECK(result.error().message.find("cancelled") != std::string::npos);
        CHECK(engine.queue_calls == 1);
        CHECK(engine.legacy_calls == 0);
        CHECK(!result.error().transient_gpu);
        CHECK(!result.error().submit_stalled);
    }

    // 8. Device-lost aftermath survives the tier wrapping: a transient-marked
    //    legacy-tier error reaches the caller with the marker intact, so the
    //    batch layer can retry it after a stack rebuild. An unmarked error
    //    from the same site must stay unmarked (no heuristic re-marking).
    {
        GpuStubEngine engine(/*queue_tier=*/false, 0, false, /*fail_legacy_times=*/1);
        engine.legacy_error_transient = true;
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(result.error().transient_gpu);
        CHECK(!result.error().submit_stalled);
    }
    {
        GpuStubEngine engine(/*queue_tier=*/false, 0, false, /*fail_legacy_times=*/1);
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(!result.error().transient_gpu);
        CHECK(!result.error().submit_stalled);
    }

    // 9. A stalled submit is final: the error comes straight back with the
    //    stall marker and NO tier fallback, NO shrink ladder, NO host-side
    //    pipeline — any further submit on the abandoned context could wedge
    //    or crash the process (the detached submit thread is pinned there).
    {
        GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1);
        engine.queue_error_stalled = true;
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(result.error().submit_stalled);
        CHECK(!result.error().transient_gpu);
        CHECK(engine.queue_calls == 1);
        CHECK(engine.legacy_calls == 0);  // no legacy-tier fallback
        CHECK(engine.legacy_tile_sizes.empty());
    }
    {
        GpuStubEngine engine(/*queue_tier=*/false, 0, false, /*fail_legacy_times=*/1);
        engine.legacy_error_stalled = true;
        Harness h;
        auto result = h.run(engine, /*tile_size=*/4, /*overlap=*/1);
        CHECK(!result.has_value());
        CHECK(result.error().submit_stalled);
        CHECK(!result.error().transient_gpu);
        CHECK(engine.legacy_calls == 1);
    }

    // 10. RGBA + 3-channel model routes through process_tiles_gpu_u8_queue with
    //     direct 4-channel RGBA input (input_channels=4, output_channels=4),
    //     null output_data, and a band-merge adapter that overlays BicubicRows
    //     alpha onto each 4-channel output band.
    {
        constexpr int kW = 11;
        constexpr int kH = 9;
        constexpr int kOutW = kW * 2;
        constexpr int kOutH = kH * 2;
        std::vector<uint8_t> rgba_in(static_cast<size_t>(kW) * kH * 4u);
        std::vector<uint8_t> expected_rgb_in(static_cast<size_t>(kW) * kH * 3u);
        std::vector<uint8_t> alpha_in(static_cast<size_t>(kW) * kH);
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const size_t p = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
                const uint8_t r = static_cast<uint8_t>((x * 23 + y * 5) & 0xFF);
                const uint8_t g = static_cast<uint8_t>((x * 11 + y * 29) & 0xFF);
                const uint8_t b = static_cast<uint8_t>((x * 3 + y * 41 + 7) & 0xFF);
                const uint8_t a = static_cast<uint8_t>((x * 17 + y * 31 + 13) & 0xFF);
                rgba_in[p * 4u + 0u] = r;
                rgba_in[p * 4u + 1u] = g;
                rgba_in[p * 4u + 2u] = b;
                rgba_in[p * 4u + 3u] = a;
                expected_rgb_in[p * 3u + 0u] = r;
                expected_rgb_in[p * 3u + 1u] = g;
                expected_rgb_in[p * 3u + 2u] = b;
                alpha_in[p] = a;
            }
        }
        std::vector<uint8_t> expected_alpha(static_cast<size_t>(kOutW) * kOutH, 0);
        TileProcessor::bicubic_scale_u8(alpha_in.data(), kW, kH,
                                        expected_alpha.data(), kOutW, kOutH);

        auto build_expected_rgba = [&]() {
            std::vector<uint8_t> exp(static_cast<size_t>(kOutW) * kOutH * 4u);
            for (int y = 0; y < kOutH; ++y) {
                for (int x = 0; x < kOutW; ++x) {
                    const size_t p = static_cast<size_t>(y) * kOutW + static_cast<size_t>(x);
                    exp[p * 4u + 0u] = static_cast<uint8_t>((y * 19 + x * 7 + 0 * 53 + 17) & 0xFF);
                    exp[p * 4u + 1u] = static_cast<uint8_t>((y * 19 + x * 7 + 1 * 53 + 17) & 0xFF);
                    exp[p * 4u + 2u] = static_cast<uint8_t>((y * 19 + x * 7 + 2 * 53 + 17) & 0xFF);
                    exp[p * 4u + 3u] = expected_alpha[p];
                }
            }
            return exp;
        };
        const std::vector<uint8_t> expected_rgba = build_expected_rgba();

        // 10a. Full-frame RGBA via GPU u8 queue tier.
        {
            GpuStubEngine engine(/*queue_tier=*/true);
            engine.emit_sink_bands = true;
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 1);
            CHECK(engine.legacy_calls == 0);
            CHECK(engine.host_process_calls == 0);
            CHECK(engine.queue_channels == 3);
            CHECK(engine.queue_input_channels == 4);
            CHECK(engine.queue_output_channels == 4);
            CHECK(engine.queue_output_ptr == nullptr);
            CHECK(engine.queue_had_sink);
            CHECK(engine.queue_input_ptr == rgba_in.data());
            CHECK(engine.queue_captured_input == rgba_in);
            CHECK(rgba_out == expected_rgba);
        }

        // 10b. Streaming row_band_sink RGBA via GPU u8 queue tier (output_data == nullptr)
        //      is byte-identical to full-frame RGBA.
        {
            GpuStubEngine engine(/*queue_tier=*/true);
            engine.emit_sink_bands = true;
            std::vector<uint8_t> streamed;
            int next_row = 0;
            RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
                CHECK(y0 == next_row);
                next_row += rows;
                const size_t bytes =
                    static_cast<size_t>(rows) * static_cast<size_t>(kOutW) * 4u;
                streamed.insert(streamed.end(), data, data + bytes);
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), /*output_data=*/nullptr, kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 1);
            CHECK(engine.legacy_calls == 0);
            CHECK(engine.host_process_calls == 0);
            CHECK(engine.queue_channels == 3);
            CHECK(engine.queue_input_channels == 4);
            CHECK(engine.queue_output_channels == 4);
            CHECK(engine.queue_output_ptr == nullptr);
            CHECK(engine.queue_input_ptr == rgba_in.data());
            CHECK(engine.queue_captured_input == rgba_in);
            CHECK(next_row == kOutH);
            CHECK(streamed == expected_rgba);
        }

        // 10c. Legacy GPU u8 fallback (queue_tier=false, full-frame mode):
        //      allocates temporary 3-channel output, runs legacy tier, and
        //      interleaves RGB + bicubic alpha into caller's output_data.
        {
            GpuStubEngine engine(/*queue_tier=*/false);
            engine.emit_sink_bands = true;
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 0);
            CHECK(engine.legacy_calls == 1);
            CHECK(engine.host_process_calls == 0);
            CHECK(engine.legacy_channels == 3);
            CHECK(engine.legacy_input_ptr != rgba_in.data());
            CHECK(engine.legacy_output_ptr != rgba_out.data());
            CHECK(engine.legacy_captured_input == expected_rgb_in);
            CHECK(rgba_out == expected_rgba);
        }

        // 10d. Non-OOM failure on queue tier falls back to legacy tier for RGBA
        //      full-frame mode with the same geometry and exact alpha merge.
        {
            GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                                 /*queue_error_is_oom=*/false);
            engine.emit_sink_bands = true;
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{4, 1, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 1);
            CHECK(engine.legacy_calls == 1);
            CHECK(engine.legacy_channels == 3);
            CHECK(engine.legacy_tile_sizes.size() == 1);
            CHECK(engine.legacy_tile_sizes[0] == 4);
            CHECK(rgba_out == expected_rgba);
        }

        // 10e. Streaming sink on engine without queue tier skips legacy tier
        //      and falls back to the host banded pipeline.
        {
            GpuStubEngine engine(/*queue_tier=*/false);
            int next_row = 0;
            RowBandSink sink = [&](int y0, int rows, const uint8_t*) {
                CHECK(y0 == next_row);
                next_row += rows;
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), /*output_data=*/nullptr, kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 0);
            CHECK(engine.legacy_calls == 0);
            CHECK(engine.host_process_calls > 0);
            CHECK(next_row == kOutH);
        }

        // 11. Mid-run OOM after band 0 was emitted to caller's row_band_sink
        //     must return the error immediately without retrying smaller tiles
        //     or falling back to legacy/host (no duplicate rows).
        {
            GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                                 /*queue_error_is_oom=*/true);
            engine.emit_sink_bands = true;
            engine.fail_after_first_band = true;
            engine.queue_error_transient = true;
            int bands_emitted = 0;
            int rows_emitted = 0;
            RowBandSink sink = [&](int y0, int rows, const uint8_t*) {
                CHECK(y0 == rows_emitted);
                rows_emitted += rows;
                bands_emitted++;
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), /*output_data=*/nullptr, kW, kH, 4, engine,
                TileConfig{128, 16, 1}, {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(!result.has_value());
            CHECK(result.error().code == kErrOutOfMemory);
            CHECK(result.error().transient_gpu);
            CHECK(!result.error().submit_stalled);
            CHECK(bands_emitted == 1);
            CHECK(rows_emitted > 0 && rows_emitted < kOutH);
            CHECK(engine.queue_calls == 1);
            CHECK(engine.legacy_calls == 0);
            CHECK(engine.host_process_calls == 0);
        }

        // 11b. Pre-first-band OOM with row_band_sink (no band emitted yet)
        //      still walks the OOM ladder and delivers exact streamed output.
        {
            GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                                 /*queue_error_is_oom=*/true);
            engine.emit_sink_bands = true;
            engine.fail_after_first_band = false;
            std::vector<uint8_t> streamed;
            int next_row = 0;
            RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
                CHECK(y0 == next_row);
                next_row += rows;
                const size_t bytes =
                    static_cast<size_t>(rows) * static_cast<size_t>(kOutW) * 4u;
                streamed.insert(streamed.end(), data, data + bytes);
            };
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), /*output_data=*/nullptr, kW, kH, 4, engine,
                TileConfig{128, 16, 1}, {}, cancel, /*enable_alpha_bicubic=*/true, sink);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 2);
            CHECK(engine.queue_tile_sizes.size() == 2);
            CHECK(engine.queue_tile_sizes[0] == 128);
            CHECK(engine.queue_tile_sizes[1] == 64);
            CHECK(next_row == kOutH);
            CHECK(streamed == expected_rgba);
        }

        // 11c. Full-frame RGBA mid-run OOM (no caller row_band_sink) still
        //      retries on the OOM ladder and overwrites output_data cleanly.
        {
            GpuStubEngine engine(/*queue_tier=*/true, /*fail_queue_times=*/1,
                                 /*queue_error_is_oom=*/true);
            engine.emit_sink_bands = true;
            engine.fail_after_first_band = true;
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{128, 16, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 2);
            CHECK(engine.queue_tile_sizes.size() == 2);
            CHECK(engine.queue_tile_sizes[0] == 128);
            CHECK(engine.queue_tile_sizes[1] == 64);
            CHECK(rgba_out == expected_rgba);
        }

        // 12. Non-bypass RGBA paths keep direct 4-channel routing untouched:
        //     enable_alpha_bicubic=false and 4-channel models.
        {
            GpuStubEngine engine(/*queue_tier=*/true);
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/false);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 1);
            CHECK(engine.queue_channels == 4);
            CHECK(engine.queue_input_ptr == rgba_in.data());
            CHECK(engine.queue_output_ptr == rgba_out.data());
            CHECK(!engine.queue_had_sink);
        }
        {
            GpuStubEngine engine(/*queue_tier=*/true);
            engine.model_channels = 4;
            std::vector<uint8_t> rgba_out(expected_rgba.size(), 0xEE);
            std::atomic<bool> cancel{false};
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_in.data(), rgba_out.data(), kW, kH, 4, engine,
                TileConfig{64, 8, 1}, {}, cancel, /*enable_alpha_bicubic=*/true);
            CHECK(result.has_value());
            CHECK(engine.queue_calls == 1);
            CHECK(engine.queue_channels == 4);
            CHECK(engine.queue_input_ptr == rgba_in.data());
            CHECK(engine.queue_output_ptr == rgba_out.data());
            CHECK(!engine.queue_had_sink);
        }
    }

    std::println("test_tile_u8_gpu_route: all OK");
    return 0;
}
