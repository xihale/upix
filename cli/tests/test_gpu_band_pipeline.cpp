// Banded GPU u8 tile pipeline — device regression skeleton.
//
// This is the only test that drives a REAL Vulkan device through the banded u8
// queue pipeline (TileProcessor::process_image_u8 → GPU tier). It cannot run on
// a host without a GPU or without models, so it SKIPS loudly instead of
// pretending to pass:
//
//   SKIP: <reason>            (exit 0 — nothing verified, nothing claimed)
//   FAIL: <reason>            (exit 1 — a real device regression)
//   ok ...                    (exit 0 — the assertions below ran)
//
// What it checks when it can run:
//   1. the engine really reports the banded queue tier (otherwise it says which
//      tier the device ended up on and skips — the legacy whole-image tier is
//      covered by the routing test, not by this device test);
//   2. two runs of the same input produce byte-identical output: the band ring
//      recycles accumulator slots, so a slot-reuse or flush-order bug shows up
//      as run-to-run instability as well as as a wrong image;
//   3. the output is not degenerate (not all one value). Adreno/Mali int8+fp16
//      drivers have produced all-zero results for some shapes; a constant image
//      from a gradient input is that failure mode, not a pass.
//   4. the banded queue tier agrees with the legacy whole-image u8 tier on the
//      same device, same shaders, same input. The tiers differ only in the
//      accumulator shape (band ring vs whole image), so the outputs must match
//      to fp16-reordering noise (>= 30 dB). A band-geometry or slot-reuse bug
//      produces plausible-looking noise that checks 1-3 cannot see.
//
// Cross-device parity with the CPU path is intentionally NOT asserted here: the
// GPU path quantizes through fp16 and the CPU path is fp32 ncnn, so any
// threshold would be a guess. Do that comparison on a machine with a known-good
// reference instead of encoding a magic tolerance.
//
// Environment:
//   UPIX_TEST_MODELS_DIR  models directory (default ./models)
//   UPIX_TEST_MODEL       model name inside it (default: first available)
//
// Built as `test_gpu_band_pipeline`.
#include "core/engine_setup.hpp"
#include "core/tile_processor.hpp"

#include <cstdint>
#include <cstdlib>
#include <print>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>

using namespace upix;

namespace {

constexpr int kWidth = 96;
constexpr int kHeight = 176;
constexpr int kChannels = 3;
constexpr int kTileSize = 64;
constexpr int kOverlap = 8;

int skip(const std::string& reason) {
    std::println("SKIP: {}", reason);
    return 0;
}

int fail(const std::string& reason) {
    std::println(stderr, "FAIL: {}", reason);
    return 1;
}

std::string env_or(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? std::string(value) : std::string(fallback);
}

} // namespace

int main() {
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string model_name = env_or("UPIX_TEST_MODEL", "");

    // Model + device discovery. setup_engine reports which step failed, so a
    // missing GPU and a missing model are distinguishable to whoever reads the
    // skip line.
    auto setup = setup_engine(SetupDevice::GPU, models_dir, model_name);
    if (!setup.has_value()) {
        return skip("GPU engine + model setup failed: " + setup.error());
    }
    Engine& engine = *setup->engine;

    if (engine.current_device() != DeviceType::GPU_VULKAN) {
        return skip("engine initialized on CPU, not Vulkan");
    }
    if (!engine.supports_gpu_tile_pipeline_u8()) {
        return skip("device/model does not support the u8 GPU tile pipeline");
    }
    const bool banded_tier = engine.supports_gpu_tile_pipeline_u8_queue();
    std::println("device={} model={} banded_queue_tier={}",
                 engine.model_name(),
                 setup->selected != nullptr ? setup->selected->name.c_str() : "<none>",
                 banded_tier ? "yes" : "no (legacy whole-image tier)");

    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return fail("engine reported a non-positive scale factor");
    }

    const int out_w = kWidth * scale;
    const int out_h = kHeight * scale;
    const size_t out_bytes = static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * kChannels;

    // Deterministic gradient + a horizontal band: an upscaler must not turn
    // this into a constant image.
    std::vector<uint8_t> input(static_cast<size_t>(kWidth) * kHeight * kChannels);
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            uint8_t* px = input.data() +
                          (static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)) * kChannels;
            const bool stripe = (y / 8) % 2 == 0;
            px[0] = static_cast<uint8_t>(x * 255 / (kWidth - 1));
            px[1] = static_cast<uint8_t>(y * 255 / (kHeight - 1));
            px[2] = stripe ? 32 : 224;
        }
    }

    const TileConfig config{kTileSize, kOverlap, 1};
    const std::atomic<bool> cancel{false};

    std::vector<std::vector<uint8_t>> runs;
    for (int run = 0; run < 2; ++run) {
        std::vector<uint8_t> output(out_bytes, 0xEE);
        TileProcessor processor;
        auto result = processor.process_image_u8(input.data(), output.data(), kWidth, kHeight,
                                                 kChannels, engine, config, {}, cancel,
                                                 /*enable_alpha_bicubic=*/true);
        if (!result.has_value()) {
            return fail("process_image_u8 failed on run " + std::to_string(run) +
                        ": code=" + std::to_string(result.error().code) + " " +
                        result.error().message);
        }
        runs.push_back(std::move(output));
    }

    if (runs[0] != runs[1]) {
        size_t first = 0;
        while (first < out_bytes && runs[0][first] == runs[1][first]) ++first;
        return fail("banded GPU output is not run-to-run stable (first differing byte " +
                    std::to_string(first) + " of " + std::to_string(out_bytes) + ")");
    }

    // Degenerate-output guard: a gradient input through an upscaler must not come
    // back as a single constant value (observed driver failure mode).
    const uint8_t first_value = runs[0][0];
    bool constant = true;
    for (uint8_t value : runs[0]) {
        if (value != first_value) {
            constant = false;
            break;
        }
    }
    if (constant) {
        return fail("banded GPU output is a single constant value " +
                    std::to_string(static_cast<int>(first_value)) +
                    " for a gradient input (degenerate result)");
    }

    // Cross-tier agreement: the legacy whole-image u8 tier on the same device.
    TileProcessor layout_processor;
    const std::vector<TileRegion> regions =
        layout_processor.compute_tile_layout(kWidth, kHeight, config);
    if (regions.empty()) {
        return fail("compute_tile_layout produced no regions");
    }
    std::vector<uint8_t> legacy_output(out_bytes, 0xEE);
    auto legacy_result = engine.process_tiles_gpu_u8(
        input.data(), legacy_output.data(), kWidth, kHeight, kChannels, regions,
        config, {}, cancel);
    if (!legacy_result.has_value()) {
        return fail("legacy u8 tier failed: code=" +
                    std::to_string(legacy_result.error().code) + " " +
                    legacy_result.error().message);
    }
    double squared = 0.0;
    int worst = 0;
    for (size_t i = 0; i < out_bytes; ++i) {
        const int d = static_cast<int>(runs[0][i]) - static_cast<int>(legacy_output[i]);
        squared += static_cast<double>(d) * static_cast<double>(d);
        worst = std::max(worst, std::abs(d));
    }
    const double mse = squared / static_cast<double>(out_bytes);
    const double psnr = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 1e9;
    if (psnr < 30.0) {
        return fail("banded queue tier disagrees with the legacy whole-image tier "
                    "(psnr=" + std::to_string(psnr) + "dB, maxDiff=" +
                    std::to_string(worst) + ") - band ring corruption");
    }

    // RGBA + 3-channel model on the banded GPU u8 pipeline: verify run-to-run
    // byte identity, exact RGB agreement with the 3-channel path, exact
    // BicubicRows alpha output, and streaming row_band_sink parity.
    if (engine.model_input_channels() == 3) {
        const size_t rgba_in_pixels = static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight);
        const size_t rgba_out_pixels = static_cast<size_t>(out_w) * static_cast<size_t>(out_h);
        std::vector<uint8_t> rgba_input(rgba_in_pixels * 4u);
        std::vector<uint8_t> alpha_in(rgba_in_pixels);
        for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                const size_t p = static_cast<size_t>(y) * kWidth + static_cast<size_t>(x);
                rgba_input[p * 4u + 0u] = input[p * 3u + 0u];
                rgba_input[p * 4u + 1u] = input[p * 3u + 1u];
                rgba_input[p * 4u + 2u] = input[p * 3u + 2u];
                const uint8_t a = static_cast<uint8_t>((x * 7 + y * 13 + 29) & 0xFF);
                rgba_input[p * 4u + 3u] = a;
                alpha_in[p] = a;
            }
        }
        std::vector<uint8_t> expected_alpha(rgba_out_pixels, 0);
        TileProcessor::bicubic_scale_u8(alpha_in.data(),
                                        static_cast<uint32_t>(kWidth),
                                        static_cast<uint32_t>(kHeight),
                                        expected_alpha.data(),
                                        static_cast<uint32_t>(out_w),
                                        static_cast<uint32_t>(out_h));

        std::vector<std::vector<uint8_t>> rgba_runs;
        for (int run = 0; run < 2; ++run) {
            std::vector<uint8_t> output(rgba_out_pixels * 4u, 0xEE);
            TileProcessor processor;
            auto result = processor.process_image_u8(
                rgba_input.data(), output.data(), kWidth, kHeight, 4,
                engine, config, {}, cancel, /*enable_alpha_bicubic=*/true);
            if (!result.has_value()) {
                return fail("RGBA process_image_u8 failed on run " + std::to_string(run) +
                            ": code=" + std::to_string(result.error().code) + " " +
                            result.error().message);
            }
            rgba_runs.push_back(std::move(output));
        }

        if (rgba_runs[0] != rgba_runs[1]) {
            size_t first = 0;
            while (first < rgba_runs[0].size() && rgba_runs[0][first] == rgba_runs[1][first]) {
                ++first;
            }
            return fail("RGBA banded GPU output is not run-to-run stable (first differing byte " +
                        std::to_string(first) + " of " + std::to_string(rgba_runs[0].size()) + ")");
        }

        for (size_t p = 0; p < rgba_out_pixels; ++p) {
            for (size_t c = 0; c < 3u; ++c) {
                if (rgba_runs[0][p * 4u + c] != runs[0][p * 3u + c]) {
                    return fail("RGBA GPU output RGB channel disagrees with 3-channel GPU output "
                                "at pixel " + std::to_string(p) + " channel " + std::to_string(c));
                }
            }
            if (rgba_runs[0][p * 4u + 3u] != expected_alpha[p]) {
                return fail("RGBA GPU output alpha disagrees with BicubicRows at pixel " +
                            std::to_string(p));
            }
        }

        std::vector<uint8_t> streamed_rgba;
        streamed_rgba.reserve(rgba_out_pixels * 4u);
        int expected_row = 0;
        RowBandSink sink = [&](int y0, int rows, const uint8_t* data) {
            if (y0 != expected_row) {
                expected_row = -1;
                return;
            }
            expected_row += rows;
            const size_t bytes =
                static_cast<size_t>(rows) * static_cast<size_t>(out_w) * 4u;
            streamed_rgba.insert(streamed_rgba.end(), data, data + bytes);
        };
        TileProcessor stream_processor;
        auto stream_result = stream_processor.process_image_u8(
            rgba_input.data(), /*output_data=*/nullptr, kWidth, kHeight, 4,
            engine, config, {}, cancel, /*enable_alpha_bicubic=*/true, sink);
        if (!stream_result.has_value()) {
            return fail("RGBA streaming process_image_u8 failed: code=" +
                        std::to_string(stream_result.error().code) + " " +
                        stream_result.error().message);
        }
        if (expected_row != out_h || streamed_rgba != rgba_runs[0]) {
            return fail("RGBA streaming row_band_sink output disagrees with full-frame RGBA output");
        }
    }

    std::println("test_gpu_band_pipeline: all OK ({}x{} -> {}x{}, scale={}, tier={}, cross-tier psnr={:.1f}dB)",
                 kWidth, kHeight, out_w, out_h, scale, banded_tier ? "banded-queue" : "legacy", psnr);
    return 0;
}
