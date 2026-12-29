// U8 queue runtime pooling, staging retention, trailing band slicing, and
// batch coalescing unit tests:
//   1. Pure host tests (always run, no GPU required):
//      - `run_gpu_pipeline` coalesces multiple queued static 8-bit images into
//        multi-task `process_tiles_gpu_u8_queue` calls.
//      - Ineligible tasks (double upscale, 4-ch RGBA on 3-ch model) bypass
//        coalescing and preserve per-image output.
//      - OOM on a coalesced batch falls back to per-image `infer_prepared_task`
//        and completes every image.
//      - Transient GPU / submit-stalled errors preserve `GpuTaskStatus`
//        classification and clean up staged streaming files.
//      - Cancellation exits promptly without dispatching work.
//   2. Vulkan device tests (using a synthetic zero-weight 2x Interp ncnn model;
//      skips only the device section if no Vulkan device is available):
//      - Consecutive `process_tiles_gpu_u8_queue` calls reuse pooled runtime
//        state and match `process_tiles_gpu_u8` bit-for-bit, including partial
//        trailing bands (`rows < band_rows`) and multi-image batches.
//      - `unload_model()` tears down pooled state and subsequent `load_model()`
//        + `process_tiles_gpu_u8_queue` cleanly re-initializes it.
//      - `UPIX_TEST_INJECT_SUBMIT_STALL` detaches and leaks stalled pooled
//        resources without hanging on teardown (isolated child process).
//
// Built as `test_u8_queue_pool_coalesce`.
#include "core/batch_internal.hpp"
#include "core/engine.hpp"
#include "core/gpu_retry.hpp"
#include "core/ncnn_gpu_pipeline_internal.hpp"
#include "core/tile_processor.hpp"
#include "utils/image.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

void set_env_var(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value != nullptr) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct ScopedEnv {
    std::string name;
    bool had_old = false;
    std::string old_val;

    explicit ScopedEnv(const char* n) : name(n) {
        const char* cur = std::getenv(n);
        if (cur != nullptr) {
            had_old = true;
            old_val = cur;
        }
    }

    ~ScopedEnv() {
        set_env_var(name.c_str(), had_old ? old_val.c_str() : nullptr);
    }
};

class CoalesceStubEngine final : public Engine {
public:
    explicit CoalesceStubEngine(int scale = 2) : scale_(scale) {}

    bool fail_coalesced_oom_once = false;
    bool fail_transient = false;
    bool fail_stalled = false;
    int first_call_delay_ms = 0;
    size_t device_memory_budget_mb = 0;
    size_t layer_count = 0;

    std::mutex mu;
    std::vector<size_t> queue_batch_sizes;
    int legacy_calls = 0;
    int host_process_calls = 0;

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return DeviceType::GPU_VULKAN; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "coalesce-stub"; }
    int get_scale_factor() const override { return scale_; }
    int model_input_channels() const override { return 3; }
    size_t model_layer_count() const override { return layer_count; }
    auto get_memory_info() const -> std::pair<size_t, size_t> override {
        constexpr size_t kGiB = 1024ULL * 1024ULL * 1024ULL;
        return {4 * kGiB, 8 * kGiB};
    }
    size_t get_device_memory_budget_mb() const override { return device_memory_budget_mb; }

    bool supports_gpu_tile_pipeline_u8() const override { return true; }
    bool supports_gpu_tile_pipeline_u8_queue() const override { return true; }

    auto process(const float* in, float* out, int w, int h, int c,
                 const std::atomic<bool>& cancel) -> std::expected<void, EngineError> override {
        if (cancel.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            ++host_process_calls;
        }
        if (fail_stalled) {
            return std::unexpected(EngineError{kErrSubmitStalled, "stub: submit stalled", false, true});
        }
        if (fail_transient) {
            return std::unexpected(EngineError{210, "stub: VK_ERROR_DEVICE_LOST", true, false});
        }
        const int ow = w * scale_;
        const int oh = h * scale_;
        for (int y = 0; y < oh; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < ow; ++x) {
                const int sx = x / scale_;
                const size_t src = (static_cast<size_t>(sy) * static_cast<size_t>(w) +
                                    static_cast<size_t>(sx)) * static_cast<size_t>(c);
                const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(ow) +
                                    static_cast<size_t>(x)) * static_cast<size_t>(c);
                for (int ch = 0; ch < c; ++ch) {
                    out[dst + static_cast<size_t>(ch)] = in[src + static_cast<size_t>(ch)];
                }
            }
        }
        return {};
    }

    auto process_tiles_gpu_u8_queue(const std::vector<GPUTileTaskU8>& tasks,
                                    const std::atomic<bool>& cancel) -> std::expected<void, EngineError> override {
        if (cancel.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        bool should_delay = false;
        bool trigger_oom = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            should_delay = queue_batch_sizes.empty() && first_call_delay_ms > 0;
            queue_batch_sizes.push_back(tasks.size());
            if (fail_coalesced_oom_once && tasks.size() > 1) {
                fail_coalesced_oom_once = false;
                trigger_oom = true;
            }
        }
        if (should_delay) {
            std::this_thread::sleep_for(std::chrono::milliseconds(first_call_delay_ms));
        }
        if (fail_stalled) {
            return std::unexpected(EngineError{kErrSubmitStalled, "stub: submit stalled", false, true});
        }
        if (fail_transient) {
            return std::unexpected(EngineError{210, "stub: VK_ERROR_DEVICE_LOST", true, false});
        }
        if (trigger_oom) {
            return std::unexpected(EngineError{kErrOutOfMemory, "stub: coalesced OOM"});
        }

        for (const auto& task : tasks) {
            const int ow = task.input_width * scale_;
            const int oh = task.input_height * scale_;
            const int c = task.channels;
            const int in_ch = task.input_channels > 0 ? task.input_channels : c;
            const int out_ch = task.output_channels > 0 ? task.output_channels : c;
            std::vector<uint8_t> upscaled(
                static_cast<size_t>(ow) * static_cast<size_t>(oh) * static_cast<size_t>(out_ch), 0);
            for (int y = 0; y < oh; ++y) {
                const int sy = y / scale_;
                for (int x = 0; x < ow; ++x) {
                    const int sx = x / scale_;
                    const size_t src =
                        (static_cast<size_t>(sy) * static_cast<size_t>(task.input_width) + static_cast<size_t>(sx)) *
                        static_cast<size_t>(in_ch);
                    const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(ow) + static_cast<size_t>(x)) *
                                       static_cast<size_t>(out_ch);
                    for (int ch = 0; ch < c; ++ch) {
                        upscaled[dst + static_cast<size_t>(ch)] = task.input_data[src + static_cast<size_t>(ch)];
                    }
                }
            }
            if (task.row_band_sink) {
                const int b0 = std::max(1, oh / 2);
                task.row_band_sink(0, b0, upscaled.data());
                if (oh > b0) {
                    const size_t off = static_cast<size_t>(b0) * static_cast<size_t>(ow) * static_cast<size_t>(out_ch);
                    task.row_band_sink(b0, oh - b0, upscaled.data() + off);
                }
            } else if (task.output_data != nullptr) {
                std::memcpy(task.output_data, upscaled.data(), upscaled.size());
            }
        }
        return {};
    }

    auto process_tiles_gpu_u8(const uint8_t* in, uint8_t* out, int w, int h, int c,
                              const std::vector<TileRegion>&, const TileConfig&,
                              std::function<void(const ProcessingProgress&)>,
                              const std::atomic<bool>& cancel) -> std::expected<void, EngineError> override {
        if (cancel.load(std::memory_order_relaxed)) {
            return std::unexpected(EngineError{3, "Processing cancelled"});
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            ++legacy_calls;
        }
        if (fail_stalled) {
            return std::unexpected(EngineError{kErrSubmitStalled, "stub: submit stalled", false, true});
        }
        if (fail_transient) {
            return std::unexpected(EngineError{210, "stub: VK_ERROR_DEVICE_LOST", true, false});
        }
        const int ow = w * scale_;
        const int oh = h * scale_;
        for (int y = 0; y < oh; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < ow; ++x) {
                const int sx = x / scale_;
                const size_t src = (static_cast<size_t>(sy) * static_cast<size_t>(w) +
                                    static_cast<size_t>(sx)) * static_cast<size_t>(c);
                const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(ow) +
                                    static_cast<size_t>(x)) * static_cast<size_t>(c);
                for (int ch = 0; ch < c; ++ch) {
                    out[dst + static_cast<size_t>(ch)] = in[src + static_cast<size_t>(ch)];
                }
            }
        }
        return {};
    }

private:
    int scale_ = 2;
};

auto make_pattern_png(const fs::path& path, int w, int h, int channels, int seed) -> bool {
    fs::create_directories(path.parent_path());
    Image img(w, h, channels);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) +
                                static_cast<size_t>(x)) * static_cast<size_t>(channels);
            img.data()[idx + 0] = static_cast<uint8_t>((x * 11 + seed * 31) & 0xFF);
            if (channels > 1) {
                img.data()[idx + 1] = static_cast<uint8_t>((y * 17 + seed * 13) & 0xFF);
            }
            if (channels > 2) {
                img.data()[idx + 2] = static_cast<uint8_t>(((x + y) * 7 + seed * 5) & 0xFF);
            }
            if (channels > 3) {
                img.data()[idx + 3] = static_cast<uint8_t>(180 + ((x + y) % 60));
            }
        }
    }
    return img.save(path, 90).has_value();
}

void test_batch_coalescing_and_fallbacks() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_u8_queue_coalesce";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    std::vector<std::pair<std::string, std::string>> tasks;
    for (int i = 0; i < 6; ++i) {
        const fs::path in = tmp / "in" / ("img_" + std::to_string(i) + ".png");
        const fs::path out = tmp / "out" / ("img_" + std::to_string(i) + ".png");
        CHECK(make_pattern_png(in, 16, 16, 3, i + 1));
        tasks.emplace_back(in.string(), out.string());
    }

    ProcessingConfig cfg;
    cfg.tile_size = 32;
    cfg.min_tile_size = 16;
    cfg.tile_overlap = 0;

    BatchCallbacks callbacks;
    std::atomic<bool> cancel{false};
    const std::string model = "coalesce-stub";

    auto make_runner = [&]() {
        return detail::BatchRunner{
            .config = cfg,
            .callbacks = callbacks,
            .cancel = cancel,
            .stop_token = {},
            .model_name_used = model,
            .model_total_size = 0,
            .model_input_channels = 3,
            .model_scale_factor = 2,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
            .overwrite_policy = OverwritePolicy::Overwrite,
            .batch_start_time = std::chrono::steady_clock::now(),
        };
    };

    // 1. Multiple small static 8-bit PNGs coalesce into multi-task queue calls.
    {
        CoalesceStubEngine eng(2);
        eng.first_call_delay_ms = 40;
        std::vector<Engine*> engines{&eng};
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines);
        CHECK(saved == tasks.size());
        CHECK(!eng.queue_batch_sizes.empty());
        CHECK(eng.queue_batch_sizes.size() < tasks.size());
        size_t max_batch = 0;
        size_t total_dispatched = 0;
        for (size_t bs : eng.queue_batch_sizes) {
            max_batch = std::max(max_batch, bs);
            total_dispatched += bs;
        }
        CHECK(max_batch > 1);
        CHECK(total_dispatched == tasks.size());

        // Verify output pixels match 2x nearest-neighbor for every image.
        for (size_t i = 0; i < tasks.size(); ++i) {
            auto loaded = Image::load(tasks[i].second);
            CHECK(loaded.has_value());
            CHECK(loaded->width() == 32 && loaded->height() == 32 && loaded->channels() == 3);
            const uint8_t expected_r = static_cast<uint8_t>((3 * 11 + static_cast<int>(i + 1) * 31) & 0xFF);
            const size_t idx = (static_cast<size_t>(0) * 32 + static_cast<size_t>(6)) * 3;
            CHECK(loaded->data()[idx + 0] == expected_r);
        }
    }

    // 2. 8-bit RGBA on 3-ch model coalesces and matches single-image output;
    //    double_upscale remains ineligible and does not coalesce.
    {
        fs::remove_all(tmp / "out_rgba_coalesce", ec);
        std::vector<std::pair<std::string, std::string>> rgba_tasks;
        for (int i = 0; i < 6; ++i) {
            const fs::path in = tmp / "in_rgba" / ("rgba_" + std::to_string(i) + ".png");
            const fs::path out = tmp / "out_rgba_coalesce" / ("rgba_" + std::to_string(i) + ".png");
            CHECK(make_pattern_png(in, 16, 16, 4, i + 1));
            rgba_tasks.emplace_back(in.string(), out.string());
        }
        CoalesceStubEngine eng(2);
        eng.first_call_delay_ms = 40;
        std::vector<Engine*> engines{&eng};
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, rgba_tasks, engines);
        CHECK(saved == rgba_tasks.size());
        size_t max_batch = 0;
        for (size_t bs : eng.queue_batch_sizes) {
            max_batch = std::max(max_batch, bs);
        }
        CHECK(max_batch > 1);
        for (const auto& [in_p, out_p] : rgba_tasks) {
            auto in_img = Image::load(in_p);
            auto out_img = Image::load(out_p);
            CHECK(in_img.has_value() && out_img.has_value());
            CHECK(out_img->width() == 32 && out_img->height() == 32 && out_img->channels() == 4);
            Image ref(32, 32, 4);
            TileProcessor processor;
            auto ref_res =
                processor.process_image_u8(in_img->data(), ref.data(), in_img->width(), in_img->height(), 4, eng,
                                           TileConfig{cfg.tile_size, cfg.tile_overlap, cfg.batch_size}, {}, cancel,
                                           /*enable_alpha_bicubic=*/true);
            CHECK(ref_res.has_value());
            CHECK(std::memcmp(out_img->data(), ref.data(), ref.size()) == 0);
        }
    }
    {
        fs::remove_all(tmp / "out_double_ineligible", ec);
        std::vector<std::pair<std::string, std::string>> dbl_tasks;
        for (int i = 0; i < 4; ++i) {
            const fs::path in = tmp / "in_dbl" / ("dbl_" + std::to_string(i) + ".png");
            const fs::path out = tmp / "out_double_ineligible" / ("dbl_" + std::to_string(i) + ".png");
            CHECK(make_pattern_png(in, 16, 16, 3, i + 1));
            dbl_tasks.emplace_back(in.string(), out.string());
        }
        CoalesceStubEngine eng(2);
        eng.first_call_delay_ms = 20;
        std::vector<Engine*> engines{&eng};
        ProcessingConfig dbl_cfg = cfg;
        dbl_cfg.double_upscale = true;
        detail::BatchRunner runner{
            .config = dbl_cfg,
            .callbacks = callbacks,
            .cancel = cancel,
            .stop_token = {},
            .model_name_used = model,
            .model_total_size = 0,
            .model_input_channels = 3,
            .model_scale_factor = 2,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
            .overwrite_policy = OverwritePolicy::Overwrite,
            .batch_start_time = std::chrono::steady_clock::now(),
        };
        const size_t saved = detail::run_gpu_pipeline(runner, dbl_tasks, engines);
        CHECK(saved == dbl_tasks.size());
        for (size_t bs : eng.queue_batch_sizes) {
            CHECK(bs == 1);
        }
    }

    // 3. OOM on a coalesced batch falls back to per-image inference and succeeds.
    {
        fs::remove_all(tmp / "out", ec);
        CoalesceStubEngine eng(2);
        eng.first_call_delay_ms = 40;
        eng.fail_coalesced_oom_once = true;
        std::vector<Engine*> engines{&eng};
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines);
        CHECK(saved == tasks.size());
        CHECK(!eng.fail_coalesced_oom_once);
        for (const auto& [in_p, out_p] : tasks) {
            (void)in_p;
            CHECK(fs::exists(out_p));
        }
    }

    // 4. Transient GPU error sets FailedRetryable and leaves no temp staged files.
    {
        fs::remove_all(tmp / "out", ec);
        CoalesceStubEngine eng(2);
        eng.first_call_delay_ms = 20;
        eng.fail_transient = true;
        std::vector<Engine*> engines{&eng};
        std::vector<detail::GpuTaskStatus> outcomes;
        std::vector<std::string> errors;
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines, &outcomes, &errors);
        CHECK(saved == 0);
        CHECK(outcomes.size() == tasks.size());
        for (size_t i = 0; i < outcomes.size(); ++i) {
            CHECK(outcomes[i] == detail::GpuTaskStatus::FailedRetryable);
            CHECK(!errors[i].empty());
        }
        if (fs::exists(tmp / "out")) {
            for (const auto& entry : fs::directory_iterator(tmp / "out")) {
                CHECK(entry.path().filename().string().find(".upix_tmp") == std::string::npos);
            }
        }
    }

    // 5. Submit-stalled error sets FailedStalled.
    {
        fs::remove_all(tmp / "out", ec);
        CoalesceStubEngine eng(2);
        eng.fail_stalled = true;
        std::vector<Engine*> engines{&eng};
        std::vector<detail::GpuTaskStatus> outcomes;
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines, &outcomes);
        CHECK(saved == 0);
        CHECK(outcomes.size() == tasks.size());
        for (auto st : outcomes) {
            CHECK(st == detail::GpuTaskStatus::FailedStalled);
        }
    }

    // 6. Cancellation exits promptly.
    {
        fs::remove_all(tmp / "out", ec);
        CoalesceStubEngine eng(2);
        std::vector<Engine*> engines{&eng};
        cancel.store(true, std::memory_order_relaxed);
        auto runner = make_runner();
        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines);
        CHECK(saved == 0);
        CHECK(eng.queue_batch_sizes.empty());
        cancel.store(false, std::memory_order_relaxed);
    }

    fs::remove_all(tmp, ec);
    std::println("1. batch coalescing, fallback, error classification, and cancel: OK");
}

auto make_solid_png(const fs::path& path, int w, int h, int channels, uint8_t value) -> bool {
    fs::create_directories(path.parent_path());
    Image img(w, h, channels);
    std::memset(img.data(), value, static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(channels));
    return img.save(path, 90).has_value();
}

auto make_pattern_u16_png(const fs::path& path, int w, int h, int channels, int seed) -> bool {
    fs::create_directories(path.parent_path());
    Image img(w, h, channels, 16);
    uint16_t* dst = img.data16();
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) *
                               static_cast<size_t>(channels);
            for (int ch = 0; ch < channels; ++ch) {
                const unsigned int val = static_cast<unsigned int>(x) * 257u + static_cast<unsigned int>(y) * 521u +
                                         static_cast<unsigned int>(ch) * 4099u +
                                         static_cast<unsigned int>(seed) * 1031u;
                dst[idx + static_cast<size_t>(ch)] = static_cast<uint16_t>(val & 0xFFFFu);
            }
        }
    }
    return img.save(path, 90).has_value();
}

void test_mixed_queue_scan_coalescing_and_fairness() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_u8_queue_mixed_scan";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    // Interleave RGB u8, RGBA u8 (ineligible on 3-ch model), and 16-bit RGB PNG
    // (ineligible for u8_queue) so that non-coalesceable tasks sit directly
    // ahead of coalesceable RGB u8 tasks in prepared_queue while the first GPU
    // call is in flight.
    // Layout: [RGB0, RGBA1, U16_2, RGB3, RGBA4, RGB5, U16_6, RGB7]
    // With first_call_delay_ms on the first call, the remaining tasks fill
    // prepared_queue; bounded forward scan must coalesce RGB3/RGB5/RGB7 (and/or
    // RGB0 with subsequent RGB tasks) in one submission instead of breaking at
    // RGBA1/U16_2, and every RGBA and 16-bit task must still complete without
    // starvation.
    std::vector<std::pair<std::string, std::string>> tasks;
    const std::vector<int> kinds = {0, 1, 2, 0, 1, 0, 2, 0}; // 0=RGB8, 1=RGBA8, 2=RGB16
    size_t rgb8_count = 0;
    for (size_t i = 0; i < kinds.size(); ++i) {
        const fs::path in = tmp / "in" / ("mixed_" + std::to_string(i) + ".png");
        const fs::path out = tmp / "out" / ("mixed_" + std::to_string(i) + ".png");
        if (kinds[i] == 0) {
            CHECK(make_pattern_png(in, 16, 16, 3, static_cast<int>(i + 1)));
            ++rgb8_count;
        } else if (kinds[i] == 1) {
            CHECK(make_pattern_png(in, 16, 16, 4, static_cast<int>(i + 1)));
        } else {
            CHECK(make_pattern_u16_png(in, 16, 16, 3, static_cast<int>(i + 1)));
        }
        tasks.emplace_back(in.string(), out.string());
    }

    ProcessingConfig cfg;
    cfg.tile_size = 32;
    cfg.min_tile_size = 16;
    cfg.tile_overlap = 0;

    BatchCallbacks callbacks;
    std::atomic<bool> cancel{false};
    const std::string model = "coalesce-stub-mixed";

    CoalesceStubEngine eng(2);
    eng.first_call_delay_ms = 60;
    std::vector<Engine*> engines{&eng};

    detail::BatchRunner runner{
        .config = cfg,
        .callbacks = callbacks,
        .cancel = cancel,
        .stop_token = {},
        .model_name_used = model,
        .model_total_size = 0,
        .model_input_channels = 3,
        .model_scale_factor = 2,
        .force = true,
        .overwrite_original = false,
        .backup_original = false,
        .overwrite_policy = OverwritePolicy::Overwrite,
        .batch_start_time = std::chrono::steady_clock::now(),
    };

    const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines);
    CHECK(saved == tasks.size());

    // Every output file must exist and have the expected 2x dimensions.
    for (size_t i = 0; i < tasks.size(); ++i) {
        auto loaded = Image::load(tasks[i].second);
        CHECK(loaded.has_value());
        CHECK(loaded->width() == 32 && loaded->height() == 32);
        if (kinds[i] == 1) {
            CHECK(loaded->channels() == 4);
        } else {
            CHECK(loaded->channels() == 3);
        }
    }

    // Eligible RGB8 tasks must have been coalesced (max batch > 1), while all
    // non-coalesceable RGBA and 16-bit tasks also completed without starvation.
    size_t max_batch = 0;
    size_t total_queue_tasks = 0;
    for (size_t bs : eng.queue_batch_sizes) {
        max_batch = std::max(max_batch, bs);
        total_queue_tasks += bs;
    }
    CHECK(max_batch >= 2u);
    CHECK(total_queue_tasks >= rgb8_count);

    fs::remove_all(tmp, ec);
    std::println("1c. mixed-queue forward scan coalescing (RGBA + 16-bit + RGB u8) and fairness: OK");
}

void test_coalesce_vram_budget_shared_working_set() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_u8_queue_vram_budget";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    const auto thread_budgets = detail::plan_gpu_pipeline_thread_budgets(std::thread::hardware_concurrency(), 1);
    const size_t prepared_queue_limit = std::max(static_cast<size_t>(4), thread_budgets.prepare_workers * 2);
    const size_t max_queued_coalesce = std::min<size_t>(16, prepared_queue_limit);

    BatchCallbacks callbacks;
    std::atomic<bool> cancel{false};
    const std::string model = "coalesce-stub-4x";

    auto run_budget_case = [&](int dim, int scale, size_t budget_mb, size_t expected_vram_cap,
                               size_t model_layers = 0) {
        const std::string tag = std::to_string(dim) + "px_x" + std::to_string(scale) + "_" + std::to_string(budget_mb) +
                                "mb_L" + std::to_string(model_layers);
        const fs::path in_dir = tmp / ("in_" + std::to_string(dim));
        const fs::path out_dir = tmp / ("out_" + tag);
        fs::remove_all(out_dir, ec);

        const size_t expected_max_batch = std::min(expected_vram_cap, max_queued_coalesce);
        // Submit at least 2 * expected_max_batch tasks (minimum 4) so even if the
        // first pop coalesces >1 task, enough tasks remain to fill prepared_queue
        // to expected_max_batch during first_call_delay_ms.
        const size_t task_count = std::max<size_t>(4, expected_max_batch * 2);
        std::vector<std::pair<std::string, std::string>> tasks;
        tasks.reserve(task_count);
        for (size_t i = 0; i < task_count; ++i) {
            const fs::path in = in_dir / ("img_" + std::to_string(i) + ".png");
            if (!fs::exists(in)) {
                CHECK(make_solid_png(in, dim, dim, 3, static_cast<uint8_t>((i * 19 + 7) & 0xFF)));
            }
            const fs::path out = out_dir / ("img_" + std::to_string(i) + ".png");
            tasks.emplace_back(in.string(), out.string());
        }

        ProcessingConfig cfg;
        cfg.tile_size = dim;
        cfg.min_tile_size = 64;
        cfg.tile_overlap = 16;
        cfg.batch_size = 1; // GPU_VULKAN promotes batch_size=1 to 2

        CoalesceStubEngine eng(scale);
        eng.device_memory_budget_mb = budget_mb;
        eng.layer_count = model_layers;
        eng.first_call_delay_ms = 120;
        std::vector<Engine*> engines{&eng};

        detail::BatchRunner runner{
            .config = cfg,
            .callbacks = callbacks,
            .cancel = cancel,
            .stop_token = {},
            .model_name_used = model,
            .model_total_size = 0,
            .model_input_channels = 3,
            .model_scale_factor = scale,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
            .overwrite_policy = OverwritePolicy::Overwrite,
            .batch_start_time = std::chrono::steady_clock::now(),
        };

        // Direct estimate check: resident_bytes matches process_tiles_gpu_u8_queue
        // (1x band_geo.ring_slots, no band_u8_words) and working_set_bytes is tiered.
        detail::PreparedTask probe_task;
        probe_task.width = dim;
        probe_task.height = dim;
        probe_task.channels = 3;
        const auto est = runner.estimate_u8_queue_task_tiles_and_vram(probe_task, eng);
        CHECK(est.tiles == 1u);
        if (dim == 256 && scale == 4 && model_layers == 0) {
            // band_rows = 4*(256-16) = 960 -> 2 bands, ring_slots=3 (no band_u8_words) + 256*256*3 input
            CHECK(est.resident_bytes == 47'382'528u);
            CHECK(est.working_set_bytes == 340'733'952u);
        } else if (dim == 512 && scale == 4 && model_layers == 0) {
            // band_rows = 4*(512-16) = 1984 -> 2 bands, ring_slots=3 (no band_u8_words) + 512*512*3 input
            CHECK(est.resident_bytes == 195'821'568u);
            CHECK(est.working_set_bytes == 1'215'705'088u);
        } else if (dim == 512 && scale == 4 && model_layers == 64) {
            // Compact/SPAN tier (48ch x 6 blobs): working set drops to 344,469,504 bytes.
            CHECK(est.resident_bytes == 195'821'568u);
            CHECK(est.working_set_bytes == 344'469'504u);
        } else if (dim == 512 && scale == 2 && model_layers == 0) {
            // band_rows = 2*(512-16) = 992 -> 2 bands, ring_slots=3 (no band_u8_words) + 512*512*3 input
            CHECK(est.resident_bytes == 49'545'216u);
            CHECK(est.working_set_bytes == 1'215'705'088u);
        }

        const size_t saved = detail::run_gpu_pipeline(runner, tasks, engines);
        CHECK(saved == task_count);

        size_t max_batch = 0;
        size_t total_dispatched = 0;
        for (size_t bs : eng.queue_batch_sizes) {
            max_batch = std::max(max_batch, bs);
            total_dispatched += bs;
        }
        CHECK(total_dispatched == task_count);
        CHECK(max_batch == expected_max_batch);

        // Clean up large 4x output files immediately to keep temp disk usage tiny.
        fs::remove_all(out_dir, ec);
    };

    // Multi-band resident alignment check (512x1536 @ 4x, tile=256, overlap=16 ->
    // 7 bands, ring_slots=3): estimate must match u8_queue_task_resident_bytes
    // (1x ring_slots, no band_u8_words) rather than 2x ring_slots + band_u8_words.
    {
        ProcessingConfig mb_cfg;
        mb_cfg.tile_size = 256;
        mb_cfg.min_tile_size = 64;
        mb_cfg.tile_overlap = 16;
        mb_cfg.batch_size = 1;
        CoalesceStubEngine mb_eng(4);
        mb_eng.layer_count = 64;
        detail::BatchRunner mb_runner{
            .config = mb_cfg,
            .callbacks = callbacks,
            .cancel = cancel,
            .stop_token = {},
            .model_name_used = model,
            .model_total_size = 0,
            .model_input_channels = 3,
            .model_scale_factor = 4,
            .force = true,
            .overwrite_original = false,
            .backup_original = false,
            .overwrite_policy = OverwritePolicy::Overwrite,
            .batch_start_time = std::chrono::steady_clock::now(),
        };
        detail::PreparedTask mb_task;
        mb_task.width = 512;
        mb_task.height = 1536;
        mb_task.channels = 3;
        const auto est = mb_runner.estimate_u8_queue_task_tiles_and_vram(mb_task, mb_eng);
        const size_t expected_resident = detail::u8_queue_task_resident_bytes(512, 1536, 2048, 6144, 3, 960,
                                                                              /*base_ring_slots=*/3, /*band_count=*/7);
        CHECK(est.resident_bytes == expected_resident);
    }

    // 256px @ 4x (45.19 MiB resident + 324.95 MiB shared RRDB working set):
    // 2 GB, 4 GB, and 8 GB budgets all fit up to kMaxCoalescedTasks (16).
    run_budget_case(256, 4, 2048, 16);
    run_budget_case(256, 4, 4096, 16);
    run_budget_case(256, 4, 8192, 16);

    // 512px @ 4x (186.75 MiB resident + 1159.39 MiB shared RRDB working set):
    // 2 GB (70% ceiling = 1433.6 MiB) fits 1 task; 4 GB fits 9; 8 GB fits 16.
    run_budget_case(512, 4, 2048, 1);
    run_budget_case(512, 4, 4096, 9);
    run_budget_case(512, 4, 8192, 16);

    // 512px @ 4x with compact/SPAN model (layer_count=64, 328.51 MiB working set):
    // 2 GB fits 5 tasks instead of 1.
    run_budget_case(512, 4, 2048, 5, /*model_layers=*/64);

    // 512px @ 2x (47.25 MiB resident + 1159.39 MiB shared RRDB working set):
    // 2 GB fits 5 tasks (previously capped at 1 when working set was multiplied).
    run_budget_case(512, 2, 2048, 5);

    fs::remove_all(tmp, ec);
    std::println("1b. VRAM budget coalescing with shared working set (256px/512px, 2/4/8 GB): OK");
}

#if NCNN_VULKAN
struct SyntheticModelFiles {
    fs::path dir;
    std::string param_path;
    std::string bin_path;

    explicit SyntheticModelFiles(bool multi_layer = false) {
        const auto uniq = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::string tag = multi_layer ? "multilayer_" : "plain_";
        dir = fs::temp_directory_path() / ("upix_test_u8_pool_" + tag + std::to_string(uniq));
        fs::create_directories(dir);
        param_path = (dir / "interp2x.param").string();
        bin_path = (dir / "interp2x.bin").string();

        std::ofstream pf(param_path);
        if (multi_layer) {
            pf << "7767517\n"
               << "7 8\n"
               << "Input            data             0 1 data\n"
               << "Interp           up1              1 1 data up1 0=2 1=2.0 2=2.0\n"
               << "Split            split1           1 2 up1 s0 s1\n"
               << "Pooling          pool1            1 1 s0 p1 0=1 1=3 2=1 3=1\n"
               << "UnaryOp          sq1              1 1 s1 u1 0=4\n"
               << "Eltwise          mix1             2 1 p1 u1 m1 0=1 1=2,0.5,0.5\n"
               << "Clip             clip1            1 1 m1 output 0=0.0 1=1.0\n";
        } else {
            pf << "7767517\n"
               << "2 2\n"
               << "Input            data             0 1 data\n"
               << "Interp           up               1 1 data output 0=1 1=2.0 2=2.0\n";
        }
        pf.close();

        std::ofstream bf(bin_path, std::ios::binary);
        bf.close();
    }

    ~SyntheticModelFiles() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::vector<uint8_t> make_u8_image(int w, int h, int c, int seed) {
    std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * static_cast<size_t>(c));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) +
                                static_cast<size_t>(x)) * static_cast<size_t>(c);
            for (int ch = 0; ch < c; ++ch) {
                buf[idx + static_cast<size_t>(ch)] =
                    static_cast<uint8_t>((x * 13 + y * 29 + ch * 53 + seed * 17) & 0xFF);
            }
        }
    }
    return buf;
}

#if !defined(_WIN32)
int run_stall_child_worker(const char* param_path, const char* bin_path) {
    set_env_var("UPIX_TEST_INJECT_QUEUE_SUBMIT_STALL", "1");
    set_env_var("UPIX_GPU_SUBMIT_WATCHDOG_SECS", "1");
    auto child_eng = create_ncnn_engine();
    if (!child_eng->initialize(DeviceType::GPU_VULKAN).has_value()) {
        return 10;
    }
    if (!child_eng->load_model(param_path, bin_path).has_value()) {
        return 11;
    }
    const std::atomic<bool> no_cancel{false};
    TileConfig tile_cfg;
    tile_cfg.tile_size = 32;
    tile_cfg.overlap = 4;
    tile_cfg.batch_size = 1;
    auto input = make_u8_image(48, 70, 3, 1);
    auto regions = TileProcessor{}.compute_tile_layout(48, 70, tile_cfg);
    std::vector<uint8_t> out(static_cast<size_t>(48 * 2) * static_cast<size_t>(70 * 2) * 3, 0);
    GPUTileTaskU8 task;
    task.input_data = input.data();
    task.output_data = out.data();
    task.input_width = 48;
    task.input_height = 70;
    task.channels = 3;
    task.regions = &regions;
    task.config = tile_cfg;
    auto stall_res = child_eng->process_tiles_gpu_u8_queue({task}, no_cancel);
    if (stall_res.has_value() || stall_res.error().code != kErrSubmitStalled ||
        !stall_res.error().submit_stalled) {
        return 12;
    }
    // Teardown must not hang even though the stalled context was detached and leaked.
    child_eng->unload_model();
    return 0;
}
#endif

void test_vulkan_u8_queue_pooling_and_band_prefix(const char* self_exe) {
    (void)self_exe;
    auto engine = create_ncnn_engine();
    auto devices = engine->list_devices();
    bool has_gpu = false;
    for (const auto& d : devices) {
        if (d.type == DeviceType::GPU_VULKAN) {
            has_gpu = true;
            break;
        }
    }
    if (!has_gpu) {
        std::println("2. Vulkan device tests: SKIP (no Vulkan device available)");
        return;
    }

    SyntheticModelFiles model;
    ScopedEnv save_staging("UPIX_GPU_STAGING_BUDGET_MB");
    set_env_var("UPIX_GPU_STAGING_BUDGET_MB", "32");
    detail::reset_gpu_env_budget_caches();

    auto init_res = engine->initialize(DeviceType::GPU_VULKAN);
    CHECK(init_res.has_value());
    auto load_res = engine->load_model(model.param_path, model.bin_path);
    CHECK(load_res.has_value());
    CHECK(engine->supports_gpu_tile_pipeline_u8_queue());

    const std::atomic<bool> no_cancel{false};
    const int scale = engine->get_scale_factor();
    CHECK(scale == 2);

    // Build 3 images including heights that produce partial trailing bands
    // (rows < band_rows) with tile_size = 32, overlap = 4.
    struct Case {
        int w;
        int h;
        int c;
        int seed;
    };
    const std::vector<Case> cases = {
        {48, 70, 3, 1},
        {40, 50, 3, 2},
        {32, 36, 3, 3},
    };

    TileConfig tile_cfg;
    tile_cfg.tile_size = 32;
    tile_cfg.overlap = 4;
    tile_cfg.batch_size = 1;

    // Compute legacy oracle for each case.
    std::vector<std::vector<uint8_t>> inputs;
    std::vector<std::vector<uint8_t>> expected_outputs;
    std::vector<std::vector<TileRegion>> regions_list;
    for (const auto& cs : cases) {
        inputs.push_back(make_u8_image(cs.w, cs.h, cs.c, cs.seed));
        regions_list.push_back(TileProcessor{}.compute_tile_layout(cs.w, cs.h, tile_cfg));
        std::vector<uint8_t> legacy_out(static_cast<size_t>(cs.w * scale) *
                                        static_cast<size_t>(cs.h * scale) *
                                        static_cast<size_t>(cs.c));
        auto leg_res = engine->process_tiles_gpu_u8(
            inputs.back().data(), legacy_out.data(), cs.w, cs.h, cs.c,
            regions_list.back(), tile_cfg, nullptr, no_cancel);
        CHECK(leg_res.has_value());
        expected_outputs.push_back(std::move(legacy_out));
    }

    // Run 3 consecutive multi-task coalesced calls to exercise lazy init +
    // VkCompute::reset() reuse + staging retention + trailing band prefix slicing.
    for (int round = 0; round < 3; ++round) {
        std::vector<std::vector<uint8_t>> queue_outputs(cases.size());
        std::vector<GPUTileTaskU8> queue_tasks;
        queue_tasks.reserve(cases.size());
        for (size_t i = 0; i < cases.size(); ++i) {
            queue_outputs[i].assign(expected_outputs[i].size(), 0);
            GPUTileTaskU8 task;
            task.input_data = inputs[i].data();
            task.output_data = queue_outputs[i].data();
            task.input_width = cases[i].w;
            task.input_height = cases[i].h;
            task.channels = cases[i].c;
            task.regions = &regions_list[i];
            task.config = tile_cfg;
            if (round == 2) {
                // Exercise row_band_sink on the final round as well.
                task.output_data = nullptr;
                const int ow = cases[i].w * scale;
                const int ch = cases[i].c;
                uint8_t* dst = queue_outputs[i].data();
                task.row_band_sink = [dst, ow, ch](int y_start, int rows,
                                                   const uint8_t* data) {
                    const size_t off = static_cast<size_t>(y_start) * static_cast<size_t>(ow) *
                                       static_cast<size_t>(ch);
                    const size_t bytes = static_cast<size_t>(rows) * static_cast<size_t>(ow) *
                                         static_cast<size_t>(ch);
                    std::memcpy(dst + off, data, bytes);
                };
            }
            queue_tasks.push_back(std::move(task));
        }

        auto q_res = engine->process_tiles_gpu_u8_queue(queue_tasks, no_cancel);
        CHECK(q_res.has_value());
        for (size_t i = 0; i < cases.size(); ++i) {
            CHECK(queue_outputs[i] == expected_outputs[i]);
        }
    }

    // Verify unload_model() tears down pooled state and re-loading works cleanly.
    engine->unload_model();
    CHECK(engine->load_model(model.param_path, model.bin_path).has_value());
    {
        std::vector<uint8_t> out(expected_outputs[0].size(), 0);
        GPUTileTaskU8 task;
        task.input_data = inputs[0].data();
        task.output_data = out.data();
        task.input_width = cases[0].w;
        task.input_height = cases[0].h;
        task.channels = cases[0].c;
        task.regions = &regions_list[0];
        task.config = tile_cfg;
        auto q_res = engine->process_tiles_gpu_u8_queue({task}, no_cancel);
        CHECK(q_res.has_value());
        CHECK(out == expected_outputs[0]);
    }

    // Single-task 3-band ring-wrap regression check (96x176, tile=64, overlap=8
    // -> 3 bands on a 2-slot ring): band 2 must not overwrite band 0's slot.u8
    // inside the same VkCompute before band 0's deferred download completes.
    {
        constexpr int kWrapW = 96;
        constexpr int kWrapH = 176;
        constexpr int kWrapC = 3;
        TileConfig wrap_cfg{64, 8, 1};
        const auto wrap_in = make_u8_image(kWrapW, kWrapH, kWrapC, 7);
        const auto wrap_regions = TileProcessor{}.compute_tile_layout(kWrapW, kWrapH, wrap_cfg);
        const size_t wrap_out_bytes = static_cast<size_t>(kWrapW * scale) *
                                      static_cast<size_t>(kWrapH * scale) *
                                      static_cast<size_t>(kWrapC);
        std::vector<uint8_t> wrap_legacy(wrap_out_bytes, 0);
        CHECK(engine->process_tiles_gpu_u8(
            wrap_in.data(), wrap_legacy.data(), kWrapW, kWrapH, kWrapC,
            wrap_regions, wrap_cfg, nullptr, no_cancel).has_value());
        std::vector<uint8_t> wrap_queue(wrap_out_bytes, 0);
        GPUTileTaskU8 task;
        task.input_data = wrap_in.data();
        task.output_data = wrap_queue.data();
        task.input_width = kWrapW;
        task.input_height = kWrapH;
        task.channels = kWrapC;
        task.regions = &wrap_regions;
        task.config = wrap_cfg;
        CHECK(engine->process_tiles_gpu_u8_queue({task}, no_cancel).has_value());
        CHECK(wrap_queue == wrap_legacy);
    }

    // RGBA-on-RGB channel-stride parity on real Vulkan (2x Interp model):
    //   - direct process_tiles_gpu_u8_queue (in=4, model=3, out=4), non-TTA and TTA
    //   - TileProcessor::process_image_u8 (full-frame & streaming sink)
    //   - NCNNEngineImpl::process_u8 (4-ch input on 3-ch model)
    {
        constexpr int kW = 37;
        constexpr int kH = 29;
        constexpr int kOutW = kW * 2;
        constexpr int kOutH = kH * 2;
        const auto rgba_in = make_u8_image(kW, kH, 4, 41);
        std::vector<uint8_t> rgb_in(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 3u);
        std::vector<uint8_t> alpha_in(static_cast<size_t>(kW) * static_cast<size_t>(kH));
        for (size_t p = 0; p < static_cast<size_t>(kW) * static_cast<size_t>(kH); ++p) {
            rgb_in[p * 3u + 0u] = rgba_in[p * 4u + 0u];
            rgb_in[p * 3u + 1u] = rgba_in[p * 4u + 1u];
            rgb_in[p * 3u + 2u] = rgba_in[p * 4u + 2u];
            alpha_in[p] = rgba_in[p * 4u + 3u];
        }
        std::vector<uint8_t> expected_alpha(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH), 0);
        TileProcessor::bicubic_scale_u8(alpha_in.data(), kW, kH, expected_alpha.data(), kOutW, kOutH);

        for (bool tta : {false, true}) {
            TileConfig cfg_stride;
            cfg_stride.tile_size = 24;
            cfg_stride.overlap = 4;
            cfg_stride.batch_size = 1;
            cfg_stride.tta_mode = tta;
            const auto regions = TileProcessor{}.compute_tile_layout(kW, kH, cfg_stride);

            std::vector<uint8_t> ref_rgb(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 3u, 0);
            GPUTileTaskU8 ref_task;
            ref_task.input_data = rgb_in.data();
            ref_task.output_data = ref_rgb.data();
            ref_task.input_width = kW;
            ref_task.input_height = kH;
            ref_task.channels = 3;
            ref_task.regions = &regions;
            ref_task.config = cfg_stride;
            CHECK(engine->process_tiles_gpu_u8_queue({ref_task}, no_cancel).has_value());
            CHECK(std::any_of(ref_rgb.begin(), ref_rgb.end(), [](uint8_t v) { return v != 0; }));

            std::vector<uint8_t> got_rgba(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 4u, 0xEE);
            GPUTileTaskU8 stride_task = ref_task;
            stride_task.input_data = rgba_in.data();
            stride_task.output_data = got_rgba.data();
            stride_task.input_channels = 4;
            stride_task.output_channels = 4;
            CHECK(engine->process_tiles_gpu_u8_queue({stride_task}, no_cancel).has_value());

            for (size_t p = 0; p < static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH); ++p) {
                CHECK(got_rgba[p * 4u + 0u] == ref_rgb[p * 3u + 0u]);
                CHECK(got_rgba[p * 4u + 1u] == ref_rgb[p * 3u + 1u]);
                CHECK(got_rgba[p * 4u + 2u] == ref_rgb[p * 3u + 2u]);
                CHECK(got_rgba[p * 4u + 3u] == 0u);
            }

            // TileProcessor::process_image_u8 full-frame RGBA parity
            std::vector<uint8_t> tp_rgba(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 4u, 0);
            TileProcessor processor;
            CHECK(processor
                      .process_image_u8(rgba_in.data(), tp_rgba.data(), kW, kH, 4, *engine, cfg_stride, {}, no_cancel,
                                        /*enable_alpha_bicubic=*/true)
                      .has_value());
            for (size_t p = 0; p < static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH); ++p) {
                CHECK(tp_rgba[p * 4u + 0u] == ref_rgb[p * 3u + 0u]);
                CHECK(tp_rgba[p * 4u + 1u] == ref_rgb[p * 3u + 1u]);
                CHECK(tp_rgba[p * 4u + 2u] == ref_rgb[p * 3u + 2u]);
                CHECK(tp_rgba[p * 4u + 3u] == expected_alpha[p]);
            }
        }

        // NCNNEngineImpl::process_u8 direct RGBA-on-RGB fast path
        std::vector<uint8_t> proc_rgba(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 4u, 0);
        CHECK(engine->process_u8(rgba_in.data(), proc_rgba.data(), kW, kH, 4, no_cancel).has_value());
        std::vector<uint8_t> proc_rgb(static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH) * 3u, 0);
        CHECK(engine->process_u8(rgb_in.data(), proc_rgb.data(), kW, kH, 3, no_cancel).has_value());
        CHECK(std::any_of(proc_rgb.begin(), proc_rgb.end(), [](uint8_t v) { return v != 0; }));
        for (size_t p = 0; p < static_cast<size_t>(kOutW) * static_cast<size_t>(kOutH); ++p) {
            CHECK(proc_rgba[p * 4u + 0u] == proc_rgb[p * 3u + 0u]);
            CHECK(proc_rgba[p * 4u + 1u] == proc_rgb[p * 3u + 1u]);
            CHECK(proc_rgba[p * 4u + 2u] == proc_rgb[p * 3u + 2u]);
            CHECK(proc_rgba[p * 4u + 3u] == expected_alpha[p]);
        }
    }

    // Overlapping-chunk multi-layer model test: verifies chunk_cmds[0] and
    // chunk_cmds[1] do not alias intermediate feature maps across concurrent
    // multi-task chunks while sharing read-only input and ring-managed bands.
    {
        SyntheticModelFiles multi_model(/*multi_layer=*/true);
        engine->unload_model();
        CHECK(engine->load_model(multi_model.param_path, multi_model.bin_path).has_value());
        CHECK(engine->supports_gpu_tile_pipeline_u8_queue());
        CHECK(engine->get_scale_factor() == 2);

        const std::vector<Case> multi_cases = {
            {96, 112, 3, 11},
            {80, 96, 3, 23},
            {64, 80, 3, 37},
        };
        TileConfig multi_cfg;
        multi_cfg.tile_size = 32;
        multi_cfg.overlap = 4;
        multi_cfg.batch_size = 1;

        std::vector<std::vector<uint8_t>> multi_inputs;
        std::vector<std::vector<uint8_t>> multi_expected;
        std::vector<std::vector<TileRegion>> multi_regions;
        for (const auto& cs : multi_cases) {
            multi_inputs.push_back(make_u8_image(cs.w, cs.h, cs.c, cs.seed));
            multi_regions.push_back(TileProcessor{}.compute_tile_layout(cs.w, cs.h, multi_cfg));
            std::vector<uint8_t> legacy_out(static_cast<size_t>(cs.w * scale) * static_cast<size_t>(cs.h * scale) *
                                            static_cast<size_t>(cs.c));
            CHECK(engine
                      ->process_tiles_gpu_u8(multi_inputs.back().data(), legacy_out.data(), cs.w, cs.h, cs.c,
                                             multi_regions.back(), multi_cfg, nullptr, no_cancel)
                      .has_value());
            multi_expected.push_back(std::move(legacy_out));
        }

        for (int round = 0; round < 2; ++round) {
            std::vector<std::vector<uint8_t>> queue_outputs(multi_cases.size());
            std::vector<GPUTileTaskU8> queue_tasks;
            queue_tasks.reserve(multi_cases.size());
            for (size_t i = 0; i < multi_cases.size(); ++i) {
                queue_outputs[i].assign(multi_expected[i].size(), 0);
                GPUTileTaskU8 task;
                task.input_data = multi_inputs[i].data();
                task.output_data = queue_outputs[i].data();
                task.input_width = multi_cases[i].w;
                task.input_height = multi_cases[i].h;
                task.channels = multi_cases[i].c;
                task.regions = &multi_regions[i];
                task.config = multi_cfg;
                queue_tasks.push_back(std::move(task));
            }
            CHECK(engine->process_tiles_gpu_u8_queue(queue_tasks, no_cancel).has_value());
            for (size_t i = 0; i < multi_cases.size(); ++i) {
                CHECK(queue_outputs[i] == multi_expected[i]);
            }
        }
    }

    engine->unload_model();
    std::println("2. Vulkan U8 queue pooling, reuse, unload, and trailing band prefix: OK");

#if !defined(_WIN32)
    // Watchdog stall detachment test in an isolated child process (fresh Vulkan
    // instance via execl) so the intentionally leaked stall worker cannot
    // outlive or affect the parent.
    {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            execl(self_exe, self_exe, "--stall-child",
                  model.param_path.c_str(), model.bin_path.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        std::println("3. Vulkan U8 queue watchdog stall detach/leak: OK");
    }
#endif
}
#endif

}  // namespace

int main(int argc, char** argv) {
#if NCNN_VULKAN && !defined(_WIN32)
    if (argc == 4 && std::string(argv[1]) == "--stall-child") {
        return run_stall_child_worker(argv[2], argv[3]);
    }
#else
    (void)argc;
#endif
    test_batch_coalescing_and_fallbacks();
    test_coalesce_vram_budget_shared_working_set();
    test_mixed_queue_scan_coalescing_and_fairness();
#if NCNN_VULKAN
    test_vulkan_u8_queue_pooling_and_band_prefix(argv[0]);
#else
    (void)argv;
#endif
    std::println("test_u8_queue_pool_coalesce: all OK");
    return 0;
}
