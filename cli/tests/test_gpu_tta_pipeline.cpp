// Fused GPU TTA tile pipeline tests:
//
// Part A (always runs, no GPU required):
//   Stub-engine routing & fallback contract for TileProcessor::process_image
//   and TileProcessor::process_image_u8 under tta_mode = true:
//   1. When supports_gpu_tile_pipeline_tta() is true, process_image_u8 routes
//      directly to process_tiles_gpu_u8_queue (full-frame, RowBandSink, and
//      RGBA alpha-bypass) with zero host process() calls and tta_mode=true.
//   2. Non-OOM failure on queue tier falls back to legacy process_tiles_gpu_u8
//      with tta_mode=true; OOM ladder exhaustion falls back to host TTA.
//   3. process_image (float) routes to process_tiles_gpu with tta_mode=true,
//      and falls back to host TTA on OOM ladder exhaustion.
//   4. When supports_gpu_tile_pipeline_tta() is false, both float and u8 paths
//      preserve the existing host TTA bypass.
//
// Part B (runs when a Vulkan device is available, e.g. llvmpipe):
//   Synthesizes a deterministic asymmetric 2x ncnn model (Convolution 3->12 +
//   PixelShuffle 2x + Clip) where every D4 orientation produces a distinct
//   output, plus a border-crop (prepadding=18) variant, and verifies:
//   5. NCNNEngineImpl on Vulkan reports supports_gpu_tile_pipeline_tta() == true.
//   6. Non-square odd-dimension tiled images (with overlap > 0 and overlap == 0)
//      match CPU TTA reference across all three GPU tiers:
//      - process_tiles_gpu_u8_queue (full-frame + RowBandSink + RGBA alpha bypass)
//      - process_tiles_gpu_u8 (legacy whole-image u8)
//      - process_tiles_gpu (float)
//   7. GPU TTA output differs measurably from non-TTA output (proving all 8
//      orientations are actually fused, not collapsed to identity).
//   8. Border-crop model (model_prepadding > 0) matches CPU TTA on single-tile
//      and agrees across GPU tiers on multi-tile.
//   9. Run-to-run determinism on the banded queue tier.
//
// Built as `test_gpu_tta_pipeline`.
#include "core/config.hpp"
#include "core/engine.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/tile_processor.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <print>
#include <string>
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

constexpr uint8_t kQueueTtaMarker = 0x6B;
constexpr uint8_t kLegacyTtaMarker = 0xB6;
constexpr float kFloatTtaMarker = 0.625f;

class GpuTtaStubEngine final : public Engine {
public:
    GpuTtaStubEngine(bool supports_tta, bool queue_tier = true)
        : supports_tta_(supports_tta), queue_tier_(queue_tier) {}

    bool fail_queue_non_oom = false;
    bool always_oom_queue = false;
    bool always_oom_float = false;
    bool emit_sink_bands = false;

    int host_process_calls = 0;
    int float_gpu_calls = 0;
    int u8_queue_calls = 0;
    int u8_legacy_calls = 0;
    bool saw_tta_in_float = false;
    bool saw_tta_in_queue = false;
    bool saw_tta_in_legacy = false;
    int queue_channels = 0;
    bool queue_had_sink = false;
    std::vector<int> queue_tile_sizes;
    std::vector<int> float_tile_sizes;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&)
        -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* in, float* out, int w, int h, int c, const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
        host_process_calls++;
        (void)in;
        if (out != nullptr) {
            const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h) *
                             static_cast<size_t>(scale_ * scale_ * c);
            std::fill_n(out, n, 0.35f);
        }
        return {};
    }

    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "gpu-tta-stub"; }
    int get_scale_factor() const override { return scale_; }
    int model_input_channels() const override { return 3; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override { return {0, 0}; }

    bool supports_gpu_tile_pipeline() const override { return true; }
    bool supports_gpu_tile_pipeline_u8() const override { return true; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return queue_tier_; }
    bool supports_gpu_tile_pipeline_tta() const override { return supports_tta_; }

    auto process_tiles_gpu(const float*, float* output, int width, int height, int channels,
                           const std::vector<TileRegion>&, const TileConfig& config,
                           std::function<void(const ProcessingProgress&)>,
                           const std::atomic<bool>&,
                           RowBandSinkF32 = {}, int = 0)
        -> std::expected<void, EngineError> override {
        float_gpu_calls++;
        saw_tta_in_float = config.tta_mode;
        float_tile_sizes.push_back(config.tile_size);
        if (always_oom_float) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: float GPU OOM"});
        }
        if (output != nullptr) {
            const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height) *
                             static_cast<size_t>(scale_ * scale_ * channels);
            std::fill_n(output, n, kFloatTtaMarker);
        }
        return {};
    }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
        u8_queue_calls++;
        if (!tasks.empty()) {
            const auto& task = tasks.front();
            saw_tta_in_queue = task.config.tta_mode;
            queue_channels = task.channels;
            queue_had_sink = static_cast<bool>(task.row_band_sink);
            queue_tile_sizes.push_back(task.config.tile_size);
        }
        if (always_oom_queue) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: queue OOM"});
        }
        if (fail_queue_non_oom) {
            return std::unexpected(EngineError{211, "stub: queue unavailable"});
        }
        if (!tasks.empty()) {
            const auto& task = tasks.front();
            const int out_w = task.input_width * scale_;
            const int out_h = task.input_height * scale_;
            const int out_ch = task.output_channels > 0 ? task.output_channels : task.channels;
            if (emit_sink_bands && task.row_band_sink) {
                const int band0 = std::max(1, out_h / 2);
                std::vector<uint8_t> b0(static_cast<size_t>(band0) * static_cast<size_t>(out_w) *
                                            static_cast<size_t>(out_ch),
                                        kQueueTtaMarker);
                task.row_band_sink(0, band0, b0.data());
                if (out_h > band0) {
                    std::vector<uint8_t> b1(static_cast<size_t>(out_h - band0) * static_cast<size_t>(out_w) *
                                                static_cast<size_t>(out_ch),
                                            kQueueTtaMarker);
                    task.row_band_sink(band0, out_h - band0, b1.data());
                }
            } else if (task.output_data != nullptr) {
                const size_t n = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * static_cast<size_t>(out_ch);
                std::memset(task.output_data, kQueueTtaMarker, n);
            }
        }
        return {};
    }

    auto process_tiles_gpu_u8(const uint8_t*, uint8_t* output, int width, int height, int channels,
                              const std::vector<TileRegion>&, const TileConfig& config,
                              std::function<void(const ProcessingProgress&)>,
                              const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
        u8_legacy_calls++;
        saw_tta_in_legacy = config.tta_mode;
        if (output != nullptr) {
            const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height) *
                             static_cast<size_t>(scale_ * scale_ * channels);
            std::memset(output, kLegacyTtaMarker, n);
        }
        return {};
    }

private:
    bool supports_tta_ = false;
    bool queue_tier_ = true;
    int scale_ = 2;
};

void test_routing_and_fallbacks() {
    constexpr int kW = 13;
    constexpr int kH = 11;
    const std::atomic<bool> cancel{false};
    TileConfig tta_cfg{64, 8, 1};
    tta_cfg.tta_mode = true;

    std::vector<uint8_t> rgb_in(static_cast<size_t>(kW) * kH * 3u, 0x44);
    std::vector<uint8_t> rgba_in(static_cast<size_t>(kW) * kH * 4u, 0x77);
    std::vector<float> f_in(static_cast<size_t>(kW) * kH * 3u, 0.5f);

    // 1. u8 full-frame with supports_gpu_tile_pipeline_tta() == true -> queue tier.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        std::vector<uint8_t> out(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0xEE);
        TileProcessor proc;
        auto res = proc.process_image_u8(rgb_in.data(), out.data(), kW, kH, 3, engine,
                                         tta_cfg, {}, cancel, true);
        CHECK(res.has_value());
        CHECK(engine.u8_queue_calls == 1);
        CHECK(engine.u8_legacy_calls == 0);
        CHECK(engine.host_process_calls == 0);
        CHECK(engine.saw_tta_in_queue);
        CHECK(std::all_of(out.begin(), out.end(), [](uint8_t v) { return v == kQueueTtaMarker; }));
    }

    // 2. u8 RowBandSink streaming + RGBA alpha bypass with TTA -> queue tier.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        engine.emit_sink_bands = true;
        int next_row = 0;
        std::vector<uint8_t> streamed;
        RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
            CHECK(y0 == next_row);
            next_row += rows;
            const size_t bytes = static_cast<size_t>(rows) * static_cast<size_t>(kW * 2) * 4u;
            streamed.insert(streamed.end(), data, data + bytes);
        };
        TileProcessor proc;
        auto res = proc.process_image_u8(rgba_in.data(), nullptr, kW, kH, 4, engine,
                                         tta_cfg, {}, cancel, true, sink);
        CHECK(res.has_value());
        CHECK(engine.u8_queue_calls == 1);
        CHECK(engine.u8_legacy_calls == 0);
        CHECK(engine.host_process_calls == 0);
        CHECK(engine.saw_tta_in_queue);
        CHECK(engine.queue_channels == 3);
        CHECK(engine.queue_had_sink);
        CHECK(next_row == kH * 2);
        CHECK(streamed.size() == static_cast<size_t>(kW * 2) * (kH * 2) * 4u);
    }

    // 3. Non-OOM failure on queue tier falls back to legacy u8 tier with tta_mode=true.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        engine.fail_queue_non_oom = true;
        std::vector<uint8_t> out(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0xEE);
        TileProcessor proc;
        auto res = proc.process_image_u8(rgb_in.data(), out.data(), kW, kH, 3, engine,
                                         tta_cfg, {}, cancel, true);
        CHECK(res.has_value());
        CHECK(engine.u8_queue_calls == 1);
        CHECK(engine.u8_legacy_calls == 1);
        CHECK(engine.host_process_calls == 0);
        CHECK(engine.saw_tta_in_legacy);
        CHECK(std::all_of(out.begin(), out.end(), [](uint8_t v) { return v == kLegacyTtaMarker; }));
    }

    // 4. OOM ladder exhaustion on queue tier falls back to host TTA pipeline.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        engine.always_oom_queue = true;
        std::vector<uint8_t> out(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0xEE);
        TileProcessor proc;
        auto res = proc.process_image_u8(rgb_in.data(), out.data(), kW, kH, 3, engine,
                                         tta_cfg, {}, cancel, true);
        CHECK(res.has_value());
        CHECK(engine.u8_queue_calls >= 2);
        CHECK(engine.host_process_calls > 0);
    }

    // 5. Float process_image with supports_gpu_tile_pipeline_tta() == true -> process_tiles_gpu.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        std::vector<float> out(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0.0f);
        TileProcessor proc;
        auto res = proc.process_image(f_in.data(), out.data(), kW, kH, 3, engine,
                                      tta_cfg, {}, cancel);
        CHECK(res.has_value());
        CHECK(engine.float_gpu_calls == 1);
        CHECK(engine.host_process_calls == 0);
        CHECK(engine.saw_tta_in_float);
        CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == kFloatTtaMarker; }));
    }

    // 6. Float OOM ladder exhaustion falls back to host TTA pipeline.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/true);
        engine.always_oom_float = true;
        std::vector<float> out(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0.0f);
        TileProcessor proc;
        auto res = proc.process_image(f_in.data(), out.data(), kW, kH, 3, engine,
                                      tta_cfg, {}, cancel);
        CHECK(res.has_value());
        CHECK(engine.float_gpu_calls >= 2);
        CHECK(engine.host_process_calls > 0);
    }

    // 7. supports_gpu_tile_pipeline_tta() == false preserves host TTA bypass.
    {
        GpuTtaStubEngine engine(/*supports_tta=*/false);
        std::vector<uint8_t> out_u8(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0xEE);
        std::vector<float> out_f(static_cast<size_t>(kW * 2) * (kH * 2) * 3u, 0.0f);
        TileProcessor proc;
        CHECK(proc.process_image_u8(rgb_in.data(), out_u8.data(), kW, kH, 3, engine,
                                    tta_cfg, {}, cancel, true).has_value());
        CHECK(proc.process_image(f_in.data(), out_f.data(), kW, kH, 3, engine,
                                 tta_cfg, {}, cancel).has_value());
        CHECK(engine.u8_queue_calls == 0);
        CHECK(engine.u8_legacy_calls == 0);
        CHECK(engine.float_gpu_calls == 0);
        CHECK(engine.host_process_calls > 0);
    }

    // 8. Queue/float TTA chunk submit_budget restores multi-tile chunking on
    //    256px tiles (1 retained tta_tile_acc per tile) while bounding 512px tiles.
    {
        constexpr size_t kChannels = 3;
        constexpr size_t kFp16Bytes = 2;
        constexpr size_t kScale = 4;
        constexpr size_t kAvailMb = 4096;
        constexpr size_t kLayers = 200;

        // 256px tile (overlap=8 -> t_in=272, t_out=1088) under TTA:
        const size_t t_in_256 = 256u + 16u;
        const size_t t_out_256 = t_in_256 * kScale;
        const size_t in_px_256 = t_in_256 * t_in_256;
        const size_t keepalive_256_tta = (in_px_256 * 2u + t_out_256 * t_out_256) * kChannels * kFp16Bytes;
        const size_t budget_256_tta = detail::compute_gpu_chunk_submit_budget(keepalive_256_tta, in_px_256 * 2u,
                                                                              kAvailMb, kLayers, /*any_tta=*/true);
        CHECK(budget_256_tta > 1u);
        CHECK(budget_256_tta <= 4u);

        // 512px tile (overlap=8 -> t_in=528) under TTA safely stays at 1 tile/chunk.
        const size_t t_in_512 = 512u + 16u;
        const size_t t_out_512 = t_in_512 * kScale;
        const size_t in_px_512 = t_in_512 * t_in_512;
        const size_t keepalive_512_tta = (in_px_512 * 2u + t_out_512 * t_out_512) * kChannels * kFp16Bytes;
        const size_t budget_512_tta = detail::compute_gpu_chunk_submit_budget(keepalive_512_tta, in_px_512 * 2u,
                                                                              kAvailMb, kLayers, /*any_tta=*/true);
        CHECK(budget_512_tta == 1u);

        // Non-TTA 256px tile preserves higher multi-tile chunking.
        const size_t keepalive_256_std = (in_px_256 + t_out_256 * t_out_256) * kChannels * kFp16Bytes;
        const size_t budget_256_std =
            detail::compute_gpu_chunk_submit_budget(keepalive_256_std, in_px_256, kAvailMb, kLayers, /*any_tta=*/false);
        CHECK(budget_256_std >= 4u);
    }

    std::println("test_gpu_tta_pipeline [routing]: OK");
}

// Writes a deterministic asymmetric 2x upscaling ncnn model:
//   Input(data) -> Convolution(3->12, k=3, pad=1, bias=1) -> PixelShuffle(2)
//   [-> Crop(36,36,-36,-36) if with_border_crop] -> Clip(0, 1)
// The convolution weights are deliberately non-symmetric across spatial axes
// and channels so each of the 8 D4 orientations yields a distinct response.
bool write_asymmetric_2x_model(const std::filesystem::path& dir, const std::string& stem,
                               bool with_border_crop) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto param_path = dir / (stem + ".param");
    const auto bin_path = dir / (stem + ".bin");

    std::ofstream pf(param_path, std::ios::binary);
    if (!pf) return false;

    if (with_border_crop) {
        pf << "7767517\n"
           << "5 5\n"
           << "Input            data             0 1 data\n"
           << "Convolution      conv1            1 1 data conv1 0=12 1=3 2=1 3=1 4=1 5=1 6=324\n"
           << "PixelShuffle     ps               1 1 conv1 ps 0=2 1=0\n"
           << "Crop             crop             1 1 ps crop 0=36 1=36 2=0 3=-233 4=-233 5=-233 6=36 7=36 8=0\n"
           << "Clip             out              1 1 crop out 0=0.0 1=1.0\n";
    } else {
        pf << "7767517\n"
           << "4 4\n"
           << "Input            data             0 1 data\n"
           << "Convolution      conv1            1 1 data conv1 0=12 1=3 2=1 3=1 4=1 5=1 6=324\n"
           << "PixelShuffle     ps               1 1 conv1 ps 0=2 1=0\n"
           << "Clip             out              1 1 ps out 0=0.0 1=1.0\n";
    }
    pf.close();

    std::ofstream bf(bin_path, std::ios::binary);
    if (!bf) return false;

    const uint32_t flag = 0; // fp32
    bf.write(reinterpret_cast<const char*>(&flag), sizeof(flag));

    // Asymmetric 3x3 kernel pattern: strongly directional (horizontal + vertical
    // + diagonal asymmetry) so all 8 D4 orientations are distinct.
    constexpr float kAsymKernel[9] = {
         0.28f,  0.14f, -0.06f,
         0.08f,  0.42f, -0.10f,
        -0.04f,  0.12f,  0.02f,
    };

    std::vector<float> weights(12u * 3u * 9u, 0.0f);
    for (int oc = 0; oc < 12; ++oc) {
        const int target_rgb = oc / 4;
        const int subpixel = oc % 4; // 0..3 -> (0,0), (1,0), (0,1), (1,1)
        for (int ic = 0; ic < 3; ++ic) {
            const float c_gain = (ic == target_rgb) ? 0.85f : 0.07f;
            for (int k = 0; k < 9; ++k) {
                const float sub_mod = 1.0f + 0.08f * static_cast<float>((subpixel + k) % 4);
                weights[(static_cast<size_t>(oc) * 3u + static_cast<size_t>(ic)) * 9u +
                        static_cast<size_t>(k)] = kAsymKernel[k] * c_gain * sub_mod;
            }
        }
    }
    bf.write(reinterpret_cast<const char*>(weights.data()),
             static_cast<std::streamsize>(weights.size() * sizeof(float)));

    std::vector<float> bias(12u, 0.0f);
    for (int oc = 0; oc < 12; ++oc) {
        bias[static_cast<size_t>(oc)] = 0.02f + 0.005f * static_cast<float>(oc % 4);
    }
    bf.write(reinterpret_cast<const char*>(bias.data()),
             static_cast<std::streamsize>(bias.size() * sizeof(float)));
    bf.close();
    return true;
}

// Writes a deterministic asymmetric 4-channel 2x upscaling ncnn model:
//   Input(data) -> Convolution(4->16, k=3, pad=1, bias=1) -> PixelShuffle(2)
//   -> Clip(0, 1)
// With 4 output channels, ncnn Vulkan produces packed output (elempack == 4),
// exercising the convert_packing + unpack_keepalive path inside every GPU TTA loop.
bool write_asymmetric_2x_rgba_model(const std::filesystem::path& dir, const std::string& stem) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto param_path = dir / (stem + ".param");
    const auto bin_path = dir / (stem + ".bin");

    std::ofstream pf(param_path, std::ios::binary);
    if (!pf) return false;
    pf << "7767517\n"
       << "4 4\n"
       << "Input            data             0 1 data 2=4\n"
       << "Convolution      conv1            1 1 data conv1 0=16 1=3 2=1 3=1 4=1 5=1 6=576\n"
       << "PixelShuffle     ps               1 1 conv1 ps 0=2 1=0\n"
       << "Clip             out              1 1 ps out 0=0.0 1=1.0\n";
    pf.close();

    std::ofstream bf(bin_path, std::ios::binary);
    if (!bf) return false;

    const uint32_t flag = 0; // fp32
    bf.write(reinterpret_cast<const char*>(&flag), sizeof(flag));

    constexpr float kAsymKernel[9] = {
         0.28f,  0.14f, -0.06f,
         0.08f,  0.42f, -0.10f,
        -0.04f,  0.12f,  0.02f,
    };

    std::vector<float> weights(16u * 4u * 9u, 0.0f);
    for (int oc = 0; oc < 16; ++oc) {
        const int target_ch = oc / 4;
        const int subpixel = oc % 4;
        for (int ic = 0; ic < 4; ++ic) {
            const float c_gain = (ic == target_ch) ? 0.80f : 0.05f;
            for (int k = 0; k < 9; ++k) {
                const float sub_mod = 1.0f + 0.08f * static_cast<float>((subpixel + k) % 4);
                weights[(static_cast<size_t>(oc) * 4u + static_cast<size_t>(ic)) * 9u +
                        static_cast<size_t>(k)] = kAsymKernel[k] * c_gain * sub_mod;
            }
        }
    }
    bf.write(reinterpret_cast<const char*>(weights.data()),
             static_cast<std::streamsize>(weights.size() * sizeof(float)));

    std::vector<float> bias(16u, 0.0f);
    for (int oc = 0; oc < 16; ++oc) {
        bias[static_cast<size_t>(oc)] = 0.02f + 0.005f * static_cast<float>(oc % 4);
    }
    bf.write(reinterpret_cast<const char*>(bias.data()),
             static_cast<std::streamsize>(bias.size() * sizeof(float)));
    bf.close();
    return true;
}

std::vector<uint8_t> make_test_image_u8(int w, int h, int c) {
    std::vector<uint8_t> img(static_cast<size_t>(w) * static_cast<size_t>(h) *
                             static_cast<size_t>(c));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t base =
                (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) *
                static_cast<size_t>(c);
            const uint8_t r = static_cast<uint8_t>((x * 19 + y * 5 + ((x ^ y) & 15) * 4) & 0xFF);
            const uint8_t g = static_cast<uint8_t>((x * 7 + y * 23 + ((x + 2 * y) % 13) * 7) & 0xFF);
            const uint8_t b = static_cast<uint8_t>(((x * 11 + y * 13 + 37) + ((y / 5) % 2) * 80) & 0xFF);
            img[base + 0] = r;
            img[base + 1] = g;
            img[base + 2] = b;
            if (c == 4) {
                img[base + 3] = static_cast<uint8_t>((x * 17 + y * 29 + 11) & 0xFF);
            }
        }
    }
    return img;
}

int max_abs_diff_u8(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    CHECK(a.size() == b.size());
    int worst = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        worst = std::max(worst, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    }
    return worst;
}

int max_abs_diff_u8_interior(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                             int w, int h, int c, int border) {
    CHECK(a.size() == b.size());
    int worst = 0;
    for (int y = border; y < h - border; ++y) {
        for (int x = border; x < w - border; ++x) {
            const size_t base =
                (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) *
                static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                worst = std::max(
                    worst,
                    std::abs(static_cast<int>(a[base + static_cast<size_t>(ch)]) -
                             static_cast<int>(b[base + static_cast<size_t>(ch)])));
            }
        }
    }
    return worst;
}

float max_abs_diff_f32_interior(const std::vector<float>& a, const std::vector<float>& b,
                                int w, int h, int c, int border) {
    CHECK(a.size() == b.size());
    float worst = 0.0f;
    for (int y = border; y < h - border; ++y) {
        for (int x = border; x < w - border; ++x) {
            const size_t base =
                (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) *
                static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                worst = std::max(
                    worst,
                    std::fabs(a[base + static_cast<size_t>(ch)] -
                              b[base + static_cast<size_t>(ch)]));
            }
        }
    }
    return worst;
}

void test_vulkan_tta_parity() {
    auto gpu_engine = create_ncnn_engine();
    if (!gpu_engine->initialize(DeviceType::GPU_VULKAN).has_value() ||
        gpu_engine->current_device() != DeviceType::GPU_VULKAN) {
        std::println("SKIP: no Vulkan device available for GPU TTA parity test");
        return;
    }

    auto cpu_engine = create_ncnn_engine();
    CHECK(cpu_engine->initialize(DeviceType::CPU).has_value());

    const auto tmp_dir = std::filesystem::temp_directory_path() / "upix_test_gpu_tta";
    CHECK(write_asymmetric_2x_model(tmp_dir, "asym_2x", /*with_border_crop=*/false));
    CHECK(write_asymmetric_2x_model(tmp_dir, "asym_crop_2x", /*with_border_crop=*/true));

    const std::string param_path = (tmp_dir / "asym_2x.param").string();
    const std::string bin_path = (tmp_dir / "asym_2x.bin").string();
    CHECK(gpu_engine->load_model(param_path, bin_path).has_value());
    CHECK(cpu_engine->load_model(param_path, bin_path).has_value());
    CHECK(gpu_engine->get_scale_factor() == 2);
    CHECK(gpu_engine->supports_gpu_tile_pipeline());
    CHECK(gpu_engine->supports_gpu_tile_pipeline_u8());
    CHECK(gpu_engine->supports_gpu_tile_pipeline_u8_queue());
    CHECK(gpu_engine->supports_gpu_tile_pipeline_tta());

    const std::atomic<bool> cancel{false};

    // Test both overlap > 0 and overlap == 0 on a non-square odd-dimension image
    // that produces square interior tiles AND non-square odd-dimension edge tiles.
    constexpr int kW = 57;
    constexpr int kH = 43;
    constexpr int kOutW = kW * 2;
    constexpr int kOutH = kH * 2;
    const auto rgb_u8 = make_test_image_u8(kW, kH, 3);
    std::vector<float> rgb_f32(rgb_u8.size());
    for (size_t i = 0; i < rgb_u8.size(); ++i) {
        rgb_f32[i] = static_cast<float>(rgb_u8[i]) / 255.0f;
    }

    for (int overlap : {8, 0}) {
        TileConfig tta_cfg{32, overlap, 1};
        tta_cfg.tta_mode = true;
        TileConfig non_tta_cfg{32, overlap, 1};
        non_tta_cfg.tta_mode = false;

        // CPU TTA references (u8 and float).
        std::vector<uint8_t> cpu_u8(static_cast<size_t>(kOutW) * kOutH * 3u, 0);
        std::vector<float> cpu_f32(static_cast<size_t>(kOutW) * kOutH * 3u, 0.0f);
        {
            TileProcessor proc;
            CHECK(proc.process_image_u8(rgb_u8.data(), cpu_u8.data(), kW, kH, 3, *cpu_engine,
                                        tta_cfg, {}, cancel, true).has_value());
            CHECK(proc.process_image(rgb_f32.data(), cpu_f32.data(), kW, kH, 3, *cpu_engine,
                                     tta_cfg, {}, cancel).has_value());
        }

        // 1. GPU u8 queue tier (via TileProcessor::process_image_u8) — run twice
        //    to verify run-to-run byte determinism.
        std::vector<uint8_t> gpu_queue_u8(cpu_u8.size(), 0xEE);
        std::vector<uint8_t> gpu_queue_u8_run2(cpu_u8.size(), 0xEE);
        {
            TileProcessor proc;
            CHECK(proc.process_image_u8(rgb_u8.data(), gpu_queue_u8.data(), kW, kH, 3, *gpu_engine,
                                        tta_cfg, {}, cancel, true).has_value());
            CHECK(proc.process_image_u8(rgb_u8.data(), gpu_queue_u8_run2.data(), kW, kH, 3,
                                        *gpu_engine, tta_cfg, {}, cancel, true).has_value());
        }
        CHECK(gpu_queue_u8 == gpu_queue_u8_run2);

        // Note: on the 1-input-pixel (2-output-pixel) outer image border, CPU
        // Conv(pad=1) sees zero-padding whereas GPU compute_tile_pad mirrors
        // border pixels (when overlap > 0 or odd edge alignment pads by 1).
        // Verify strict parity across the entire interior against CPU TTA and
        // full-image parity across all GPU tiers.
        const int interior_diff = max_abs_diff_u8_interior(gpu_queue_u8, cpu_u8, kOutW, kOutH, 3, 2);
        std::println("  overlap={} u8_queue vs cpu_tta: interiorMaxDiff={}", overlap, interior_diff);
        CHECK(interior_diff <= 2);

        // Verify GPU TTA actually differs from GPU non-TTA (proving the 8
        // orientations are applied, not just identity).
        std::vector<uint8_t> gpu_non_tta_u8(cpu_u8.size(), 0xEE);
        {
            TileProcessor proc;
            CHECK(proc.process_image_u8(rgb_u8.data(), gpu_non_tta_u8.data(), kW, kH, 3,
                                        *gpu_engine, non_tta_cfg, {}, cancel, true).has_value());
        }
        const int tta_vs_nontta = max_abs_diff_u8(gpu_queue_u8, gpu_non_tta_u8);
        std::println("  overlap={} gpu_tta vs gpu_non_tta: maxDiff={}", overlap, tta_vs_nontta);
        CHECK(tta_vs_nontta >= 8);

        // 2. GPU u8 legacy whole-image tier (direct call).
        TileProcessor layout_proc;
        const auto regions = layout_proc.compute_tile_layout(kW, kH, tta_cfg);
        std::vector<uint8_t> gpu_legacy_u8(cpu_u8.size(), 0xEE);
        CHECK(gpu_engine->process_tiles_gpu_u8(
            rgb_u8.data(), gpu_legacy_u8.data(), kW, kH, 3, regions, tta_cfg, {}, cancel).has_value());
        const int legacy_diff = max_abs_diff_u8_interior(gpu_legacy_u8, cpu_u8, kOutW, kOutH, 3, 2);
        const int queue_vs_legacy = max_abs_diff_u8(gpu_queue_u8, gpu_legacy_u8);
        std::println("  overlap={} u8_legacy vs cpu_tta: interiorMaxDiff={}, fullQueueVsLegacy={}",
                     overlap, legacy_diff, queue_vs_legacy);
        CHECK(legacy_diff <= 2);
        CHECK(queue_vs_legacy <= 1);

        // 3. GPU float tier (via TileProcessor::process_image).
        std::vector<float> gpu_f32(cpu_f32.size(), -1.0f);
        {
            TileProcessor proc;
            CHECK(proc.process_image(rgb_f32.data(), gpu_f32.data(), kW, kH, 3, *gpu_engine,
                                     tta_cfg, {}, cancel).has_value());
        }
        const float float_diff = max_abs_diff_f32_interior(gpu_f32, cpu_f32, kOutW, kOutH, 3, 2);
        std::vector<uint8_t> gpu_f32_u8(gpu_f32.size());
        for (size_t i = 0; i < gpu_f32.size(); ++i) {
            gpu_f32_u8[i] = static_cast<uint8_t>(std::lround(std::clamp(gpu_f32[i], 0.0f, 1.0f) * 255.0f));
        }
        const int queue_vs_float = max_abs_diff_u8(gpu_queue_u8, gpu_f32_u8);
        std::println("  overlap={} float_gpu vs cpu_tta: interiorMaxDiff={:.6f}, fullQueueVsFloat={}",
                     overlap, float_diff, queue_vs_float);
        CHECK(float_diff < 0.01f);
        CHECK(queue_vs_float <= 1);

        // 4. Streaming RowBandSink + RGBA alpha bypass via GPU u8 queue tier.
        if (overlap == 8) {
            const auto rgba_u8 = make_test_image_u8(kW, kH, 4);
            std::vector<uint8_t> cpu_rgba(static_cast<size_t>(kOutW) * kOutH * 4u, 0);
            std::vector<uint8_t> gpu_rgba(cpu_rgba.size(), 0xEE);
            std::vector<uint8_t> gpu_streamed;
            int next_row = 0;
            RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
                CHECK(y0 == next_row);
                next_row += rows;
                const size_t bytes =
                    static_cast<size_t>(rows) * static_cast<size_t>(kOutW) * 4u;
                gpu_streamed.insert(gpu_streamed.end(), data, data + bytes);
            };
            TileProcessor proc;
            CHECK(proc.process_image_u8(rgba_u8.data(), cpu_rgba.data(), kW, kH, 4, *cpu_engine,
                                        tta_cfg, {}, cancel, true).has_value());
            CHECK(proc.process_image_u8(rgba_u8.data(), gpu_rgba.data(), kW, kH, 4, *gpu_engine,
                                        tta_cfg, {}, cancel, true).has_value());
            CHECK(proc.process_image_u8(rgba_u8.data(), nullptr, kW, kH, 4, *gpu_engine,
                                        tta_cfg, {}, cancel, true, sink).has_value());
            CHECK(next_row == kOutH);
            CHECK(gpu_rgba == gpu_streamed);
            const int rgba_diff = max_abs_diff_u8_interior(gpu_rgba, cpu_rgba, kOutW, kOutH, 4, 2);
            std::println("  RGBA alpha-bypass + RowBandSink vs cpu_tta: interiorMaxDiff={}", rgba_diff);
            CHECK(rgba_diff <= 2);
        }
    }

    // 5. Border-crop model (model_prepadding = 18): verify single-tile parity
    //    with CPU TTA and multi-tile agreement between queue and legacy tiers.
    {
        const std::string crop_param = (tmp_dir / "asym_crop_2x.param").string();
        const std::string crop_bin = (tmp_dir / "asym_crop_2x.bin").string();
        CHECK(gpu_engine->load_model(crop_param, crop_bin).has_value());
        CHECK(cpu_engine->load_model(crop_param, crop_bin).has_value());
        CHECK(gpu_engine->supports_gpu_tile_pipeline_tta());

        constexpr int kCW = 29;
        constexpr int kCH = 23;
        const auto crop_in = make_test_image_u8(kCW, kCH, 3);
        const size_t crop_out_bytes = static_cast<size_t>(kCW * 2) * (kCH * 2) * 3u;

        // Single-tile: GPU prepad halo == CPU replicate border -> exact parity.
        TileConfig single_cfg{64, 0, 1};
        single_cfg.tta_mode = true;
        std::vector<uint8_t> cpu_single(crop_out_bytes, 0);
        std::vector<uint8_t> gpu_single(crop_out_bytes, 0xEE);
        TileProcessor proc;
        CHECK(proc.process_image_u8(crop_in.data(), cpu_single.data(), kCW, kCH, 3, *cpu_engine,
                                    single_cfg, {}, cancel, true).has_value());
        CHECK(proc.process_image_u8(crop_in.data(), gpu_single.data(), kCW, kCH, 3, *gpu_engine,
                                    single_cfg, {}, cancel, true).has_value());
        const int crop_single_diff = max_abs_diff_u8(gpu_single, cpu_single);
        std::println("  prepadding=18 single-tile vs cpu_tta: maxDiff={}", crop_single_diff);
        CHECK(crop_single_diff <= 2);

        // Multi-tile: queue tier vs legacy tier agreement.
        TileConfig multi_cfg{16, 4, 1};
        multi_cfg.tta_mode = true;
        const auto multi_regions = proc.compute_tile_layout(kCW, kCH, multi_cfg);
        std::vector<uint8_t> gpu_multi_q(crop_out_bytes, 0xEE);
        std::vector<uint8_t> gpu_multi_l(crop_out_bytes, 0xEE);
        CHECK(proc.process_image_u8(crop_in.data(), gpu_multi_q.data(), kCW, kCH, 3, *gpu_engine,
                                    multi_cfg, {}, cancel, true).has_value());
        CHECK(gpu_engine->process_tiles_gpu_u8(
            crop_in.data(), gpu_multi_l.data(), kCW, kCH, 3, multi_regions, multi_cfg, {}, cancel).has_value());
        const int crop_multi_diff = max_abs_diff_u8(gpu_multi_q, gpu_multi_l);
        std::println("  prepadding=18 multi-tile queue vs legacy: maxDiff={}", crop_multi_diff);
        CHECK(crop_multi_diff <= 1);
    }

    // 6. Direct-staging vs cloned-staging pixel parity across all three
    //    whole-image GPU crop pipelines (u8 queue, legacy u8 tile, float tile)
    //    for both standard and TTA modes on non-multiple-of-4 dimensions.
    {
        auto set_direct_env = [](const char* val) {
#if defined(_WIN32)
            _putenv_s("UPIX_GPU_DIRECT_STAGING", val ? val : "");
#else
            if (val != nullptr) {
                setenv("UPIX_GPU_DIRECT_STAGING", val, 1);
            } else {
                unsetenv("UPIX_GPU_DIRECT_STAGING");
            }
#endif
        };
        const char* orig_env = std::getenv("UPIX_GPU_DIRECT_STAGING");
        const std::string saved_env = orig_env ? std::string(orig_env) : std::string();
        const bool had_env = (orig_env != nullptr);
        struct RestoreEnv {
            std::function<void()> fn;
            ~RestoreEnv() { fn(); }
        } restore{[&]() { set_direct_env(had_env ? saved_env.c_str() : nullptr); }};

        constexpr int kPW = 29;
        constexpr int kPH = 23;
        constexpr int kOutPW = kPW * 2;
        constexpr int kOutPH = kPH * 2;
        const auto in_u8 = make_test_image_u8(kPW, kPH, 3);
        std::vector<float> in_f(in_u8.size());
        for (size_t i = 0; i < in_u8.size(); ++i) {
            in_f[i] = static_cast<float>(in_u8[i]) / 255.0f;
        }
        const size_t out_n = static_cast<size_t>(kOutPW) * static_cast<size_t>(kOutPH) * 3u;
        TileProcessor proc;

        for (bool tta : {false, true}) {
            TileConfig cfg{16, 4, 1};
            cfg.tta_mode = tta;
            const auto regions = proc.compute_tile_layout(kPW, kPH, cfg);

            std::vector<uint8_t> q_direct(out_n, 0xAA), q_cloned(out_n, 0xBB);
            std::vector<uint8_t> l_direct(out_n, 0xCC), l_cloned(out_n, 0xDD);
            std::vector<float> f_direct(out_n, -1.0f), f_cloned(out_n, -2.0f);

            set_direct_env("1");
            CHECK(proc.process_image_u8(in_u8.data(), q_direct.data(), kPW, kPH, 3, *gpu_engine, cfg, {}, cancel, true)
                      .has_value());
            CHECK(gpu_engine->process_tiles_gpu_u8(in_u8.data(), l_direct.data(), kPW, kPH, 3, regions, cfg, {}, cancel)
                      .has_value());
            CHECK(gpu_engine->process_tiles_gpu(in_f.data(), f_direct.data(), kPW, kPH, 3, regions, cfg, {}, cancel)
                      .has_value());

            set_direct_env("0");
            CHECK(proc.process_image_u8(in_u8.data(), q_cloned.data(), kPW, kPH, 3, *gpu_engine, cfg, {}, cancel, true)
                      .has_value());
            CHECK(gpu_engine->process_tiles_gpu_u8(in_u8.data(), l_cloned.data(), kPW, kPH, 3, regions, cfg, {}, cancel)
                      .has_value());
            CHECK(gpu_engine->process_tiles_gpu(in_f.data(), f_cloned.data(), kPW, kPH, 3, regions, cfg, {}, cancel)
                      .has_value());

            CHECK(q_direct == q_cloned);
            CHECK(l_direct == l_cloned);
            for (size_t i = 0; i < out_n; ++i) {
                CHECK(std::fabs(f_direct[i] - f_cloned[i]) <= 1e-6f);
            }
            std::println("  direct vs cloned staging parity (tta={}): exact match across u8_queue/u8_legacy/float",
                         tta ? 1 : 0);
        }
    }

    // 7. Packed-output (elempack == 4) TTA parity and unpack_keepalive safety
    //    across all three GPU tiers (process_tiles_gpu_u8_queue,
    //    process_tiles_gpu_u8, and process_tiles_gpu).
    {
        CHECK(write_asymmetric_2x_rgba_model(tmp_dir, "asym_rgba_2x"));
        const std::string rgba_param = (tmp_dir / "asym_rgba_2x.param").string();
        const std::string rgba_bin = (tmp_dir / "asym_rgba_2x.bin").string();
        CHECK(gpu_engine->load_model(rgba_param, rgba_bin).has_value());
        CHECK(cpu_engine->load_model(rgba_param, rgba_bin).has_value());
        CHECK(gpu_engine->model_input_channels() == 4);
        CHECK(gpu_engine->supports_gpu_tile_pipeline_tta());

        constexpr int kRW = 57;
        constexpr int kRH = 43;
        constexpr int kOutRW = kRW * 2;
        constexpr int kOutRH = kRH * 2;
        const auto rgba_u8 = make_test_image_u8(kRW, kRH, 4);
        std::vector<float> rgba_f32(rgba_u8.size());
        for (size_t i = 0; i < rgba_u8.size(); ++i) {
            rgba_f32[i] = static_cast<float>(rgba_u8[i]) / 255.0f;
        }

        TileConfig tta_cfg{32, 8, 1};
        tta_cfg.tta_mode = true;
        TileProcessor proc;
        const auto regions = proc.compute_tile_layout(kRW, kRH, tta_cfg);
        CHECK(regions.size() >= 4u);

        std::vector<uint8_t> cpu_u8(static_cast<size_t>(kOutRW) * kOutRH * 4u, 0);
        std::vector<float> cpu_f32(static_cast<size_t>(kOutRW) * kOutRH * 4u, 0.0f);
        CHECK(proc.process_image_u8(rgba_u8.data(), cpu_u8.data(), kRW, kRH, 4, *cpu_engine, tta_cfg, {}, cancel, true)
                  .has_value());
        CHECK(proc.process_image(rgba_f32.data(), cpu_f32.data(), kRW, kRH, 4, *cpu_engine, tta_cfg, {}, cancel)
                  .has_value());

        // Queue tier (run twice for determinism).
        std::vector<uint8_t> gpu_q1(cpu_u8.size(), 0xEE);
        std::vector<uint8_t> gpu_q2(cpu_u8.size(), 0xEE);
        CHECK(proc.process_image_u8(rgba_u8.data(), gpu_q1.data(), kRW, kRH, 4, *gpu_engine, tta_cfg, {}, cancel, true)
                  .has_value());
        CHECK(proc.process_image_u8(rgba_u8.data(), gpu_q2.data(), kRW, kRH, 4, *gpu_engine, tta_cfg, {}, cancel, true)
                  .has_value());
        CHECK(gpu_q1 == gpu_q2);
        const int q_diff = max_abs_diff_u8_interior(gpu_q1, cpu_u8, kOutRW, kOutRH, 4, 2);
        CHECK(q_diff <= 2);

        // Legacy u8 tier.
        std::vector<uint8_t> gpu_legacy(cpu_u8.size(), 0xEE);
        CHECK(gpu_engine->process_tiles_gpu_u8(rgba_u8.data(), gpu_legacy.data(), kRW, kRH, 4, regions, tta_cfg, {},
                                               cancel)
                  .has_value());
        const int l_diff = max_abs_diff_u8_interior(gpu_legacy, cpu_u8, kOutRW, kOutRH, 4, 2);
        const int q_vs_l = max_abs_diff_u8(gpu_q1, gpu_legacy);
        CHECK(l_diff <= 2);
        CHECK(q_vs_l <= 1);

        // Float tier.
        std::vector<float> gpu_f32(cpu_f32.size(), -1.0f);
        CHECK(proc.process_image(rgba_f32.data(), gpu_f32.data(), kRW, kRH, 4, *gpu_engine, tta_cfg, {}, cancel)
                  .has_value());
        const float f_diff = max_abs_diff_f32_interior(gpu_f32, cpu_f32, kOutRW, kOutRH, 4, 2);
        std::vector<uint8_t> gpu_f32_u8(gpu_f32.size());
        for (size_t i = 0; i < gpu_f32.size(); ++i) {
            gpu_f32_u8[i] = static_cast<uint8_t>(std::lround(std::clamp(gpu_f32[i], 0.0f, 1.0f) * 255.0f));
        }
        const int q_vs_f = max_abs_diff_u8(gpu_q1, gpu_f32_u8);
        std::println("  packed elempack=4 TTA parity: queueDiff={}, legacyDiff={}, floatDiff={:.6f}, qVsL={}, qVsF={}",
                     q_diff, l_diff, f_diff, q_vs_l, q_vs_f);
        CHECK(f_diff < 0.01f);
        CHECK(q_vs_f <= 1);
    }

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::println("test_gpu_tta_pipeline [vulkan parity]: OK");
}

} // namespace

int main() {
    test_routing_and_fallbacks();
    test_vulkan_tta_parity();
    std::println("test_gpu_tta_pipeline: all OK");
    return 0;
}
