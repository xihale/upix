// Vulkan GPU batch-vs-single-tile parity — device regression test.
//
// Drives a real Vulkan device through Engine::process (single-tile) and
// Engine::process_batch (batch sizes 1 and 2) on a non-prepadding model,
// including an unaligned tile size whose element count is not a multiple of 4.
// On discrete GPUs with fp16 storage enabled, uploading fp32 inputs via
// VkCompute::record_clone CPU-casts them to fp16 while kHwcToChwComp reads
// raw 32-bit floats, producing corrupted batch outputs that diverge wildly
// from single-tile inference. Staging raw fp32 bytes via detail::stage_raw_input
// keeps both paths in numerical agreement.
//
// Cannot run without a Vulkan device and a non-prepadding model, so it SKIPS
// loudly instead of pretending to pass:
//
//   SKIP: <reason>            (exit 0 — nothing verified, nothing claimed)
//   FAIL: <reason>            (exit 1 — a real device regression)
//   test_gpu_batch_parity: ... (exit 0 — the assertions below ran)
//
// Environment:
//   UPIX_TEST_MODELS_DIR  models directory (default ./models)
//   UPIX_TEST_MODEL       model name inside it (default: first non-prepadding)
//
// Built as `test_gpu_batch_parity`.
#include "core/engine_setup.hpp"
#include "core/model_graph.hpp"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <print>
#include <string>
#include <vector>

using namespace upix;

namespace {

struct TileShape {
    int width;
    int height;
    const char* label;
};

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

// Deterministic fp32 HWC gradient + stripe pattern in [0, 1], varied by
// `variant` so multi-tile batches carry distinct content per slot.
std::vector<float> make_tile_input(int width, int height, int channels, int variant) {
    std::vector<float> buf(static_cast<size_t>(width) * static_cast<size_t>(height) *
                           static_cast<size_t>(channels));
    const float denom_x = static_cast<float>(std::max(1, width - 1));
    const float denom_y = static_cast<float>(std::max(1, height - 1));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float* px = buf.data() +
                        (static_cast<size_t>(y) * static_cast<size_t>(width) +
                         static_cast<size_t>(x)) *
                            static_cast<size_t>(channels);
            const float gx = static_cast<float>(x) / denom_x;
            const float gy = static_cast<float>(y) / denom_y;
            const float stripe = ((y / 4 + variant) % 2 == 0) ? 0.15f : 0.85f;
            for (int c = 0; c < channels; ++c) {
                if (variant == 0) {
                    px[c] = (c == 0) ? gx : (c == 1 ? gy : stripe);
                } else {
                    px[c] = (c == 0) ? (1.0f - gy) : (c == 1 ? (1.0f - gx) : (1.0f - stripe));
                }
            }
        }
    }
    return buf;
}

bool is_constant_output(const std::vector<float>& buf) {
    if (buf.empty()) {
        return true;
    }
    const float first = buf[0];
    for (float v : buf) {
        if (std::fabs(v - first) > 1e-6f) {
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    std::string model_name = env_or("UPIX_TEST_MODEL", "");

    // When no model is explicitly requested, prefer the first non-prepadding
    // model so pre-padding models (which forward process_batch to single-tile)
    // do not hide the batched Vulkan upload path under test.
    if (model_name.empty()) {
        ModelManager scanner(models_dir);
        auto scanned = scanner.scan_models();
        if (!scanned.has_value() || scanned->empty()) {
            return skip("no models available in " + models_dir);
        }
        for (const auto& info : *scanned) {
            auto graph = detect_model_graph(info.param_path.string());
            if (graph.has_value() && !graph->has_border_crop) {
                model_name = info.name;
                break;
            }
        }
        if (model_name.empty()) {
            return skip("no non-prepadding model available in " + models_dir);
        }
    }

    auto setup = setup_engine(SetupDevice::GPU, models_dir, model_name);
    if (!setup.has_value()) {
        return skip("GPU engine + model setup failed: " + setup.error());
    }
    Engine& engine = *setup->engine;

    if (engine.current_device() != DeviceType::GPU_VULKAN) {
        return skip("engine initialized on CPU, not Vulkan");
    }

    if (setup->selected != nullptr) {
        auto graph = detect_model_graph(setup->selected->param_path.string());
        if (graph.has_value() && graph->has_border_crop) {
            return skip("selected model '" + setup->selected->name +
                        "' uses border-crop prepadding; non-prepadding model required");
        }
    }

    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return fail("engine reported a non-positive scale factor");
    }
    const int channels = engine.model_input_channels() > 0 ? engine.model_input_channels() : 3;

    std::println("device=GPU_VULKAN model={} scale={} channels={}",
                 setup->selected != nullptr ? setup->selected->name.c_str() : engine.model_name().c_str(),
                 scale,
                 channels);

    // Exercise both an aligned tile (32x32 -> 3072 floats, divisible by 4) and
    // an unaligned tile (37x29 -> 3219 floats, 3219 % 4 == 3).
    const TileShape shapes[] = {
        {32, 32, "aligned-32x32"},
        {37, 29, "unaligned-37x29"},
    };
    const std::atomic<bool> cancel{false};
    constexpr float kMaxAllowedDiff = 1e-3f;
    float worst_overall_diff = 0.0f;

    for (const TileShape& shape : shapes) {
        const size_t out_elems = static_cast<size_t>(shape.width) * static_cast<size_t>(scale) *
                                 static_cast<size_t>(shape.height) * static_cast<size_t>(scale) *
                                 static_cast<size_t>(channels);

        std::vector<float> in0 = make_tile_input(shape.width, shape.height, channels, 0);
        std::vector<float> in1 = make_tile_input(shape.width, shape.height, channels, 1);

        // Single-tile reference runs via Engine::process.
        std::vector<float> ref0(out_elems, -777.0f);
        std::vector<float> ref1(out_elems, -777.0f);
        if (auto r = engine.process(in0.data(), ref0.data(), shape.width, shape.height, channels, cancel);
            !r.has_value()) {
            return fail(std::string("Engine::process failed on ") + shape.label + " tile 0: code=" +
                        std::to_string(r.error().code) + " " + r.error().message);
        }
        if (auto r = engine.process(in1.data(), ref1.data(), shape.width, shape.height, channels, cancel);
            !r.has_value()) {
            return fail(std::string("Engine::process failed on ") + shape.label + " tile 1: code=" +
                        std::to_string(r.error().code) + " " + r.error().message);
        }

        if (is_constant_output(ref0) || is_constant_output(ref1)) {
            return fail(std::string("single-tile reference output is degenerate (constant) on ") + shape.label);
        }

        // Batch sizes 1 and 2 via Engine::process_batch.
        for (int batch_size : {1, 2}) {
            std::vector<const float*> batch_inputs;
            std::vector<std::vector<float>> batch_outputs;
            std::vector<float*> batch_output_ptrs;
            batch_inputs.push_back(in0.data());
            batch_outputs.emplace_back(out_elems, -777.0f);
            if (batch_size == 2) {
                batch_inputs.push_back(in1.data());
                batch_outputs.emplace_back(out_elems, -777.0f);
            }
            for (auto& out_buf : batch_outputs) {
                batch_output_ptrs.push_back(out_buf.data());
            }

            auto batch_res = engine.process_batch(
                batch_inputs, batch_output_ptrs, shape.width, shape.height, channels, cancel);
            if (!batch_res.has_value()) {
                return fail(std::string("Engine::process_batch failed on ") + shape.label +
                            " batch_size=" + std::to_string(batch_size) + ": code=" +
                            std::to_string(batch_res.error().code) + " " + batch_res.error().message);
            }

            for (int slot = 0; slot < batch_size; ++slot) {
                const auto& ref = (slot == 0) ? ref0 : ref1;
                const auto& got = batch_outputs[static_cast<size_t>(slot)];

                if (is_constant_output(got)) {
                    return fail(std::string("batch output is degenerate (constant) on ") + shape.label +
                                " batch_size=" + std::to_string(batch_size) + " slot=" + std::to_string(slot));
                }

                float max_diff = 0.0f;
                size_t worst_idx = 0;
                for (size_t i = 0; i < out_elems; ++i) {
                    if (!std::isfinite(ref[i]) || !std::isfinite(got[i])) {
                        return fail(std::string("non-finite output on ") + shape.label +
                                    " batch_size=" + std::to_string(batch_size) + " slot=" +
                                    std::to_string(slot) + " elem=" + std::to_string(i));
                    }
                    const float diff = std::fabs(got[i] - ref[i]);
                    if (diff > max_diff) {
                        max_diff = diff;
                        worst_idx = i;
                    }
                }
                worst_overall_diff = std::max(worst_overall_diff, max_diff);
                if (max_diff > kMaxAllowedDiff) {
                    return fail(std::string("batch output disagrees with single-tile output on ") +
                                shape.label + " batch_size=" + std::to_string(batch_size) +
                                " slot=" + std::to_string(slot) + " (max_diff=" +
                                std::to_string(max_diff) + " at elem " + std::to_string(worst_idx) +
                                ": got=" + std::to_string(got[worst_idx]) +
                                " ref=" + std::to_string(ref[worst_idx]) + ")");
                }
            }

            if (batch_size == 2) {
                float slot_diff = 0.0f;
                for (size_t i = 0; i < out_elems; ++i) {
                    slot_diff = std::max(slot_diff, std::fabs(batch_outputs[0][i] - batch_outputs[1][i]));
                }
                if (slot_diff <= 1e-4f) {
                    return fail(std::string("batch_size=2 slots produced identical outputs for distinct inputs on ") +
                                shape.label);
                }
            }
        }
    }

    std::println("test_gpu_batch_parity: all OK (max_diff={:.6f})", worst_overall_diff);
    return 0;
}
