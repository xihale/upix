// Vulkan GPU batch parity test (Engine::process vs Engine::process_batch).
//
// Drives a REAL Vulkan device with a non-prepadding model through both
// Engine::process (single-tile) and Engine::process_batch (batch sizes 1 and 2)
// on aligned and unaligned tile dimensions. On discrete GPUs with
// use_fp16_storage enabled, uploading batch inputs via record_clone auto-casts
// fp32 to fp16 while kHwcToChwComp reads binding 0 as raw fp32 floats; staging
// raw fp32 bytes via detail::stage_raw_input keeps batched inference numerically
// aligned with single-tile inference.
//
// Cannot run on a host without a Vulkan GPU or without a non-prepadding model,
// so it SKIPS loudly instead of pretending to pass:
//
//   SKIP: <reason>            (exit 0 — nothing verified, nothing claimed)
//   FAIL: <reason>            (exit 1 — a real device regression)
//   test_gpu_batch_parity: ... (exit 0 — assertions passed)
//
// Environment:
//   UPIX_TEST_MODELS_DIR  models directory (default ./models)
//   UPIX_TEST_MODEL       model name inside it (default: first non-prepadding model)
//
// Built as `test_gpu_batch_parity`.
#include "core/engine_setup.hpp"
#include "core/model_graph.hpp"
#include "core/model_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <format>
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

constexpr TileShape kShapes[] = {
    {32, 32, "aligned"},
    {37, 29, "unaligned"},
};

constexpr float kMaxAbsTolerance = 1e-3f;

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

std::vector<float> make_test_tile(int width, int height, int channels, int variant) {
    const size_t total =
        static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(channels);
    std::vector<float> tile(total);
    for (int y = 0; y < height; ++y) {
        const float fy = height > 1 ? static_cast<float>(y) / static_cast<float>(height - 1) : 0.0f;
        for (int x = 0; x < width; ++x) {
            const float fx = width > 1 ? static_cast<float>(x) / static_cast<float>(width - 1) : 0.0f;
            float* px = tile.data() +
                        (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) *
                            static_cast<size_t>(channels);
            const bool stripe = (((variant == 0 ? y : x) / 5) % 2) == 0;
            for (int c = 0; c < channels; ++c) {
                if (variant == 0) {
                    if (c == 0) {
                        px[c] = fx;
                    } else if (c == 1) {
                        px[c] = fy;
                    } else {
                        px[c] = stripe ? 0.15f : 0.85f;
                    }
                } else {
                    if (c == 0) {
                        px[c] = 1.0f - fy;
                    } else if (c == 1) {
                        px[c] = 1.0f - fx;
                    } else {
                        px[c] = stripe ? 0.80f : 0.20f;
                    }
                }
            }
        }
    }
    return tile;
}

bool check_finite_and_non_constant(const std::vector<float>& buf,
                                   const std::string& label,
                                   std::string& err_out) {
    if (buf.empty()) {
        err_out = label + " is empty";
        return false;
    }
    const float first = buf[0];
    bool all_same = true;
    for (size_t i = 0; i < buf.size(); ++i) {
        if (!std::isfinite(buf[i])) {
            err_out = std::format("{} has non-finite value at index {}", label, i);
            return false;
        }
        if (std::fabs(buf[i] - first) > 1e-6f) {
            all_same = false;
        }
    }
    if (all_same) {
        err_out = std::format("{} is a degenerate constant value ({:.6f})", label, first);
        return false;
    }
    return true;
}

bool check_parity(const std::vector<float>& reference,
                  const std::vector<float>& candidate,
                  const std::string& label,
                  float& max_diff_out,
                  std::string& err_out) {
    if (reference.size() != candidate.size()) {
        err_out = std::format("{} size mismatch ({} vs {})", label, candidate.size(), reference.size());
        return false;
    }
    float max_diff = 0.0f;
    size_t worst_idx = 0;
    for (size_t i = 0; i < reference.size(); ++i) {
        if (!std::isfinite(candidate[i])) {
            err_out = std::format("{} produced non-finite value at index {}", label, i);
            return false;
        }
        const float diff = std::fabs(reference[i] - candidate[i]);
        if (diff > max_diff) {
            max_diff = diff;
            worst_idx = i;
        }
    }
    max_diff_out = max_diff;
    if (max_diff > kMaxAbsTolerance) {
        err_out = std::format(
            "{} disagrees with single-tile Engine::process (max_abs_diff={:.6f} > {:.6f} at index {}, ref={:.6f}, got={:.6f})",
            label, max_diff, kMaxAbsTolerance, worst_idx, reference[worst_idx], candidate[worst_idx]);
        return false;
    }
    return true;
}

} // namespace

int main() {
    if (const char* force_cpu = std::getenv("UPIX_FORCE_CPU");
        force_cpu != nullptr && force_cpu[0] != '\0' &&
        !(force_cpu[0] == '0' && force_cpu[1] == '\0')) {
        return skip("UPIX_FORCE_CPU set; skipping Vulkan batch parity test");
    }

    const std::string models_dir = env_or("UPIX_TEST_MODELS_DIR", "./models");
    const std::string requested_model = env_or("UPIX_TEST_MODEL", "");

    ModelManager models;
    models.set_models_directory(models_dir);
    auto scan = models.scan_models();
    if (!scan.has_value() || scan->empty()) {
        return skip("no test models available in " + models_dir);
    }

    const auto& available = models.available_models();
    const ModelInfo* selected = nullptr;
    if (!requested_model.empty()) {
        selected = ModelManager::find_model(available, requested_model);
        if (selected == nullptr) {
            return skip("requested model not found: " + requested_model);
        }
        auto graph = detect_model_graph(selected->param_path.string());
        if (!graph.has_value()) {
            return skip("could not parse param graph for model: " + selected->name);
        }
        if (graph->has_border_crop) {
            return skip("selected model '" + selected->name +
                        "' uses border-crop pre-padding; batch parity targets non-prepadding models");
        }
    } else {
        for (const auto& candidate : available) {
            auto graph = detect_model_graph(candidate.param_path.string());
            if (graph.has_value() && !graph->has_border_crop) {
                selected = &candidate;
                break;
            }
        }
        if (selected == nullptr) {
            return skip("no non-prepadding model available in " + models_dir);
        }
    }

    auto init = initialize_engine(SetupDevice::GPU);
    if (!init.has_value()) {
        return skip("Vulkan GPU unavailable: " + init.error());
    }
    Engine& engine = **init;
    if (engine.current_device() != DeviceType::GPU_VULKAN) {
        return skip("engine initialized on CPU, not Vulkan");
    }

    auto load = engine.load_model(selected->param_path.string(), selected->bin_path.string());
    if (!load.has_value()) {
        return skip("model load failed for '" + selected->name + "': " + load.error().message);
    }

    const int scale = engine.get_scale_factor();
    if (scale <= 0) {
        return fail("engine reported a non-positive scale factor");
    }
    const int channels = engine.model_input_channels() > 0 ? engine.model_input_channels() : 3;
    const std::atomic<bool> cancel{false};

    float worst_diff_overall = 0.0f;
    for (const auto& shape : kShapes) {
        const int out_w = shape.width * scale;
        const int out_h = shape.height * scale;
        const size_t out_total =
            static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * static_cast<size_t>(channels);

        const std::vector<float> in0 = make_test_tile(shape.width, shape.height, channels, 0);
        const std::vector<float> in1 = make_test_tile(shape.width, shape.height, channels, 1);

        std::vector<float> ref0(out_total, -99.0f);
        std::vector<float> ref1(out_total, -99.0f);

        auto r0 = engine.process(in0.data(), ref0.data(), shape.width, shape.height, channels, cancel);
        if (!r0.has_value()) {
            return fail(std::format("Engine::process (tile 0, {}x{}) failed: code={} {}",
                                    shape.width, shape.height, r0.error().code, r0.error().message));
        }
        auto r1 = engine.process(in1.data(), ref1.data(), shape.width, shape.height, channels, cancel);
        if (!r1.has_value()) {
            return fail(std::format("Engine::process (tile 1, {}x{}) failed: code={} {}",
                                    shape.width, shape.height, r1.error().code, r1.error().message));
        }

        std::string err;
        if (!check_finite_and_non_constant(
                ref0, std::format("single-tile ref0 ({} {}x{})", shape.label, shape.width, shape.height), err)) {
            return fail(err);
        }
        if (!check_finite_and_non_constant(
                ref1, std::format("single-tile ref1 ({} {}x{})", shape.label, shape.width, shape.height), err)) {
            return fail(err);
        }

        // Batch size 1
        std::vector<float> batch1_out0(out_total, -99.0f);
        auto b1 = engine.process_batch({in0.data()}, {batch1_out0.data()},
                                       shape.width, shape.height, channels, cancel);
        if (!b1.has_value()) {
            return fail(std::format("Engine::process_batch (batch=1, {}x{}) failed: code={} {}",
                                    shape.width, shape.height, b1.error().code, b1.error().message));
        }
        float diff = 0.0f;
        if (!check_parity(ref0, batch1_out0,
                          std::format("batch=1 tile0 ({} {}x{})", shape.label, shape.width, shape.height),
                          diff, err)) {
            return fail(err);
        }
        worst_diff_overall = std::max(worst_diff_overall, diff);

        // Batch size 2
        std::vector<float> batch2_out0(out_total, -99.0f);
        std::vector<float> batch2_out1(out_total, -99.0f);
        auto b2 = engine.process_batch({in0.data(), in1.data()},
                                       {batch2_out0.data(), batch2_out1.data()},
                                       shape.width, shape.height, channels, cancel);
        if (!b2.has_value()) {
            return fail(std::format("Engine::process_batch (batch=2, {}x{}) failed: code={} {}",
                                    shape.width, shape.height, b2.error().code, b2.error().message));
        }
        if (!check_parity(ref0, batch2_out0,
                          std::format("batch=2 tile0 ({} {}x{})", shape.label, shape.width, shape.height),
                          diff, err)) {
            return fail(err);
        }
        worst_diff_overall = std::max(worst_diff_overall, diff);

        if (!check_parity(ref1, batch2_out1,
                          std::format("batch=2 tile1 ({} {}x{})", shape.label, shape.width, shape.height),
                          diff, err)) {
            return fail(err);
        }
        worst_diff_overall = std::max(worst_diff_overall, diff);
    }

    std::println("test_gpu_batch_parity: all OK (model={}, scale={}, channels={}, max_abs_diff={:.6f})",
                 selected->name, scale, channels, worst_diff_overall);
    return 0;
}
