// Unit tests for deferred batch post-upscale resizing:
//   1. BatchRunner::infer_prepared_task skips synchronous resizing when custom
//      target dimensions are configured, sets ProcessedTask::needs_resize = true,
//      and preserves the native-scale output_image and pixel_bytes.
//   2. BatchRunner::save_processed_task performs the deferred resize and writes
//      the exact target dimensions matching direct upix::resize_image.
//   3. Resize failure inside save_processed_task logs, invokes callbacks.on_error,
//      skips callbacks.on_saved, and returns false without writing output.
//   4. Multi-image run_gpu_pipeline executes inference on engine threads and
//      resizing + saving concurrently on save worker threads with exact outputs.
#include "core/batch.hpp"
#include "core/batch_internal.hpp"
#include "core/config.hpp"
#include "core/engine.hpp"
#include "utils/image.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <expected>

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": "      \
                      << #cond << '\n';                                      \
            std::abort();                                                    \
        }                                                                    \
    } while (0)

namespace {

auto make_pattern(int width, int height, int channels) -> Image {
    Image img(width, height, channels);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t* px = img.data() +
                          (static_cast<size_t>(y) * static_cast<size_t>(width) +
                           static_cast<size_t>(x)) *
                              static_cast<size_t>(channels);
            for (int c = 0; c < channels; ++c) {
                px[c] = static_cast<uint8_t>((x * 13 + y * 17 + c * 53 + 29) % 256);
            }
        }
    }
    return img;
}

class StubEngine final : public Engine {
public:
    StubEngine(int scale_factor, int /*input_channels*/)
        : scale_factor_(scale_factor) {}

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height, int channels,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        const int out_w = width * scale_factor_;
        const int out_h = height * scale_factor_;
        for (int c = 0; c < channels; ++c) {
            for (int oy = 0; oy < out_h; ++oy) {
                const int iy = oy / scale_factor_;
                for (int ox = 0; ox < out_w; ++ox) {
                    const int ix = ox / scale_factor_;
                    const size_t in_idx =
                        (static_cast<size_t>(c) * static_cast<size_t>(height) +
                         static_cast<size_t>(iy)) *
                            static_cast<size_t>(width) +
                        static_cast<size_t>(ix);
                    const size_t out_idx =
                        (static_cast<size_t>(c) * static_cast<size_t>(out_h) +
                         static_cast<size_t>(oy)) *
                            static_cast<size_t>(out_w) +
                        static_cast<size_t>(ox);
                    output[out_idx] = input[in_idx];
                }
            }
        }
        return {};
    }

    auto benchmark(int = 256) -> float override { return 1.0f; }
    void unload_model() override {}
    auto is_initialized() const -> bool override { return true; }
    auto model_name() const -> std::string override { return "Stub-x2"; }
    auto current_device() const -> DeviceType override { return DeviceType::CPU; }
    auto get_scale_factor() const -> int override { return scale_factor_; }
    auto get_recommended_tile_size() const -> int override { return 64; }

private:
    int scale_factor_;
};

struct Harness {
    ProcessingConfig cfg;
    std::string model_name = "Stub-x2";
    std::atomic<bool> cancel{false};
    std::mutex mu;
    std::vector<std::string> saved;
    std::vector<std::pair<std::string, std::string>> errors;
    BatchCallbacks cb;

    Harness() {
        cfg.tile_size = 64;
        cfg.min_tile_size = 16;
        cfg.max_tile_size = 256;
        cfg.tile_overlap = 4;
        cfg.batch_size = 1;
        cfg.output_format = "png";
        cfg.output_quality = 90;
        cb.on_saved = [this](const std::string& p, const upix::SavedTaskInfo&) {
            std::lock_guard<std::mutex> lock(mu);
            saved.push_back(p);
        };
        cb.on_error = [this](const std::string& p, const std::string& msg) {
            std::lock_guard<std::mutex> lock(mu);
            errors.emplace_back(p, msg);
        };
    }

    auto make_runner() -> upix::detail::BatchRunner {
        return upix::detail::BatchRunner{
            .config = cfg,
            .callbacks = cb,
            .cancel = cancel,
            .model_name_used = model_name,
            .model_total_size = 1u << 20,
            .model_input_channels = 3,
            .model_scale_factor = 2,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
            .batch_start_time = std::chrono::steady_clock::now(),
        };
    }
};

void test_infer_defers_resize_to_save(const fs::path& tmp) {
    const fs::path in_path = tmp / "defer_in.png";
    const fs::path out_path = tmp / "defer_out.png";
    const Image src = make_pattern(32, 24, 3);
    CHECK(src.save(in_path, 90).has_value());

    Harness h;
    h.cfg.output_width = 45;
    h.cfg.output_height = 35;
    h.cfg.resize_filter = "lanczos";
    auto runner = h.make_runner();
    StubEngine engine(2, 3);

    upix::detail::PreparedTask prepared;
    prepared.in_path = in_path.string();
    prepared.out_path = out_path.string();
    prepared.input_image = make_pattern(32, 24, 3);
    prepared.width = 32;
    prepared.height = 24;
    prepared.channels = 3;
    prepared.pixel_bytes = prepared.input_image.size();

    auto processed = runner.infer_prepared_task(std::move(prepared), engine);
    CHECK(processed.has_value());
    CHECK(processed->needs_resize);
    CHECK(processed->stream_encoder == nullptr);
    // Output image must still be at native 2x scale (64x48), not resized yet.
    CHECK(processed->output_image.width() == 64);
    CHECK(processed->output_image.height() == 48);
    CHECK(processed->pixel_bytes == processed->output_image.size());
    CHECK(processed->out_width == 45);
    CHECK(processed->out_height == 35);

    // Build expected resized image directly from the native-scale output.
    auto expected_resized = resize_image(
        processed->output_image, 45, 35, ResizeFilter::Lanczos3);
    CHECK(expected_resized.has_value());

    CHECK(runner.save_processed_task(std::move(*processed), /*resize_max_threads=*/2));
    CHECK(h.errors.empty());
    CHECK(h.saved.size() == 1);

    auto loaded = Image::load(out_path);
    CHECK(loaded.has_value());
    CHECK(loaded->width() == 45 && loaded->height() == 35 && loaded->channels() == 3);
    CHECK(loaded->size() == expected_resized->size());
    for (size_t i = 0; i < loaded->size(); ++i) {
        CHECK(loaded->data()[i] == expected_resized->data()[i]);
    }
}

void test_save_resize_failure_reports_error(const fs::path& tmp) {
    const fs::path out_path = tmp / "fail_out.png";
    Harness h;
    auto runner = h.make_runner();

    upix::detail::ProcessedTask bad_task;
    bad_task.in_path = (tmp / "missing_in.png").string();
    bad_task.out_path = out_path.string();
    bad_task.output_image = make_pattern(32, 24, 3);
    bad_task.out_width = 0;   // invalid target width triggers ImageError{31}
    bad_task.out_height = 24;
    bad_task.channels = 3;
    bad_task.scale = 2;
    bad_task.needs_resize = true;
    bad_task.pixel_bytes = bad_task.output_image.size();

    CHECK(!runner.save_processed_task(std::move(bad_task), /*resize_max_threads=*/1));
    CHECK(h.saved.empty());
    CHECK(h.errors.size() == 1);
    CHECK(h.errors[0].first == (tmp / "missing_in.png").string());
    CHECK(!h.errors[0].second.empty());
    CHECK(!fs::exists(out_path));
}

void test_gpu_pipeline_offloads_resize(const fs::path& tmp) {
    const fs::path in_dir = tmp / "pipe_in";
    const fs::path out_dir = tmp / "pipe_out";
    fs::create_directories(in_dir);
    fs::create_directories(out_dir);

    std::vector<std::pair<std::string, std::string>> tasks;
    constexpr int kNumImages = 6;
    for (int i = 0; i < kNumImages; ++i) {
        const fs::path in_file = in_dir / ("img_" + std::to_string(i) + ".png");
        const fs::path out_file = out_dir / ("img_" + std::to_string(i) + ".png");
        CHECK(make_pattern(40 + i * 2, 30 + i * 2, (i % 2 == 0) ? 3 : 4)
                  .save(in_file, 90)
                  .has_value());
        tasks.emplace_back(in_file.string(), out_file.string());
    }

    Harness h;
    h.cfg.output_scale = 1.5;
    h.cfg.resize_filter = "bicubic";
    auto runner = h.make_runner();
    StubEngine eng0(2, 3);
    StubEngine eng1(2, 3);
    std::vector<Engine*> engines = {&eng0, &eng1};

    std::vector<upix::detail::GpuTaskStatus> outcomes;
    std::vector<std::string> outcome_errors;
    const size_t saved_count = upix::detail::run_gpu_pipeline(
        runner, tasks, engines, &outcomes, &outcome_errors);

    CHECK(saved_count == static_cast<size_t>(kNumImages));
    CHECK(h.errors.empty());
    CHECK(h.saved.size() == static_cast<size_t>(kNumImages));
    CHECK(outcomes.size() == static_cast<size_t>(kNumImages));
    for (int i = 0; i < kNumImages; ++i) {
        CHECK(outcomes[static_cast<size_t>(i)] == upix::detail::GpuTaskStatus::Saved);
        auto img = Image::load(tasks[static_cast<size_t>(i)].second);
        CHECK(img.has_value());
        const int src_w = 40 + i * 2;
        const int src_h = 30 + i * 2;
        const int exp_w = static_cast<int>(std::lround(src_w * 1.5));
        const int exp_h = static_cast<int>(std::lround(src_h * 1.5));
        CHECK(img->width() == exp_w && img->height() == exp_h);
    }
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_batch_resize_offload";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);

    test_infer_defers_resize_to_save(tmp);
    test_save_resize_failure_reports_error(tmp);
    test_gpu_pipeline_offloads_resize(tmp);

    fs::remove_all(tmp, ec);
    std::cout << "OK test_batch_resize_offload\n";
    return 0;
}
