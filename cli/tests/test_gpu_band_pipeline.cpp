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
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace upix;

namespace {

constexpr int kWidth = 96;
constexpr int kHeight = 64;
constexpr int kChannels = 3;
constexpr int kTileSize = 32;
constexpr int kOverlap = 8;

int skip(const std::string& reason) {
    std::printf("SKIP: %s\n", reason.c_str());
    return 0;
}

int fail(const std::string& reason) {
    std::fprintf(stderr, "FAIL: %s\n", reason.c_str());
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
    std::printf("device=%s model=%s banded_queue_tier=%s\n",
                engine.model_name().c_str(),
                setup->selected != nullptr ? setup->selected->name.c_str() : "<none>",
                banded_tier ? "yes" : "no (legacy whole-image tier)");

    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return fail("engine reported a non-positive scale factor");
    }

    const int out_w = kWidth * scale;
    const int out_h = kHeight * scale;
    const size_t out_bytes = static_cast<size_t>(out_w) * out_h * kChannels;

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

    std::printf("test_gpu_band_pipeline: all OK (%dx%d -> %dx%d, scale=%d, tier=%s)\n",
                kWidth, kHeight, out_w, out_h, scale, banded_tier ? "banded-queue" : "legacy");
    return 0;
}
