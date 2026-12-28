// Unit tests for per-worker codec thread budgets in GPU batch upscaling:
//   1. `plan_gpu_pipeline_thread_budgets` partitions CPU threads across
//      prepare and save workers (reserving headroom for GPU engine threads)
//      across 2-core, 8-core, 16-core, and 32-core hosts with a floor of 1.
//   2. `ScopedCodecThreadBudget`, `effective_codec_threads`,
//      `resolve_avif_encoder_threads`, and `webp_decode_use_threads` honor
//      per-worker caps, preserve single-image full hardware concurrency when
//      unset, and allow positive `EncoderOptions::avif_threads` to override.
//   3. WebP and (when available) AVIF encode/decode succeed under budget=1,
//      budget=2, explicit `avif_threads` override, and single-image defaults.
//   4. `run_gpu_pipeline` propagates the computed worker budgets into save
//      workers without leaking a budget onto the calling thread.

#include "core/batch.hpp"
#include "core/batch_internal.hpp"
#include "core/config.hpp"
#include "core/distributed/coordinator_internal.hpp"
#include "core/engine.hpp"
#include "utils/codec_threads.hpp"
#include "utils/image.hpp"
#include "utils/image_avif.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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
                px[c] = static_cast<uint8_t>((x * 17 + y * 23 + c * 47 + 11) % 256);
            }
        }
    }
    return img;
}

class StubEngine final : public Engine {
public:
    explicit StubEngine(int scale_factor = 2) : scale_factor_(scale_factor) {}

    auto initialize(DeviceType, int = -1) -> std::expected<void, EngineError> override { return {}; }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&)
        -> std::expected<void, EngineError> override { return {}; }

    auto process(const float* input, float* output, int width, int height,
                 int channels, const std::atomic<bool>&)
        -> std::expected<void, EngineError> override {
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

void test_budget_partitioning_math() {
    // 0-core (unknown hardware_concurrency): falls back to 2+2 workers, floor of 1.
    {
        const auto p = detail::plan_gpu_pipeline_thread_budgets(0, 1);
        CHECK(p.prepare_workers == 2);
        CHECK(p.save_workers == 2);
        CHECK(p.prepare_codec_threads == 1);
        CHECK(p.save_codec_threads == 1);
    }

    // 2-core: floor of 1 thread per worker even when hw_threads < workers + engines.
    {
        const auto p1 = detail::plan_gpu_pipeline_thread_budgets(2, 1);
        CHECK(p1.prepare_workers == 2);
        CHECK(p1.save_workers == 2);
        CHECK(p1.prepare_codec_threads == 1);
        CHECK(p1.save_codec_threads == 1);

        const auto p2 = detail::plan_gpu_pipeline_thread_budgets(2, 2);
        CHECK(p2.prepare_codec_threads == 1);
        CHECK(p2.save_codec_threads == 1);
    }

    // 8-core: 2 prepare + 2 save workers; headroom reserved for GPU engines.
    for (size_t engines : {size_t{1}, size_t{2}}) {
        const auto p = detail::plan_gpu_pipeline_thread_budgets(8, engines);
        CHECK(p.prepare_workers == 2);
        CHECK(p.save_workers == 2);
        CHECK(p.prepare_codec_threads >= 1);
        CHECK(p.save_codec_threads >= 1);
        const size_t aggregate =
            p.prepare_workers * static_cast<size_t>(p.prepare_codec_threads) +
            p.save_workers * static_cast<size_t>(p.save_codec_threads);
        CHECK(aggregate + engines <= 8);
    }

    // 16-core: 4 prepare + 2 save workers; aggregate + engines <= 16.
    for (size_t engines : {size_t{1}, size_t{2}, size_t{4}}) {
        const auto p = detail::plan_gpu_pipeline_thread_budgets(16, engines);
        CHECK(p.prepare_workers == 4);
        CHECK(p.save_workers == 2);
        CHECK(p.prepare_codec_threads >= 1);
        CHECK(p.save_codec_threads >= 1);
        const size_t aggregate =
            p.prepare_workers * static_cast<size_t>(p.prepare_codec_threads) +
            p.save_workers * static_cast<size_t>(p.save_codec_threads);
        CHECK(aggregate + engines <= 16);
    }

    // 32-core: 6 prepare + 4 save workers; aggregate + engines <= 32.
    for (size_t engines : {size_t{1}, size_t{2}, size_t{4}}) {
        const auto p = detail::plan_gpu_pipeline_thread_budgets(32, engines);
        CHECK(p.prepare_workers == 6);
        CHECK(p.save_workers == 4);
        CHECK(p.prepare_codec_threads >= 1);
        CHECK(p.save_codec_threads >= 1);
        const size_t aggregate =
            p.prepare_workers * static_cast<size_t>(p.prepare_codec_threads) +
            p.save_workers * static_cast<size_t>(p.save_codec_threads);
        CHECK(aggregate + engines <= 32);
    }
}

void test_cpu_batch_budget_partitioning_math() {
    // 0-core (unknown hardware_concurrency): floor of 1 for any worker count.
    for (size_t workers : {size_t{0}, size_t{1}, size_t{2}, size_t{4}}) {
        const auto p = detail::plan_cpu_batch_thread_budgets(0, workers);
        CHECK(p.codec_threads_per_worker == 1);
        CHECK(p.resize_threads_per_worker == 1);
    }

    // 2, 4, 8, 16, and 32 hardware threads across worker counts.
    for (unsigned int hw : {2u, 4u, 8u, 16u, 32u}) {
        for (size_t workers : {size_t{1}, size_t{2}, size_t{3}, size_t{4}, size_t{8}, size_t{16}, size_t{32}}) {
            const auto p = detail::plan_cpu_batch_thread_budgets(hw, workers);
            CHECK(p.codec_threads_per_worker >= 1);
            CHECK(p.resize_threads_per_worker == static_cast<size_t>(p.codec_threads_per_worker));
            if (static_cast<size_t>(hw) >= workers) {
                CHECK(workers * static_cast<size_t>(p.codec_threads_per_worker) <= static_cast<size_t>(hw));
                CHECK(p.codec_threads_per_worker == static_cast<int>(static_cast<size_t>(hw) / workers));
            } else {
                CHECK(p.codec_threads_per_worker == 1);
            }
        }
    }
}

void test_coordinator_budget_partitioning_math() {
    constexpr size_t kSlots = detail::kCoordinatorMaxInflightTasks + 1;
    constexpr size_t kHeadroom = detail::kCoordinatorInferenceHeadroom;

    // 0, 2, 4, 8, 16, and 32 hardware threads.
    for (unsigned int hw : {0u, 2u, 4u, 8u, 16u, 32u}) {
        const auto p = detail::plan_coordinator_codec_thread_budgets(hw);
        CHECK(p.worker_slots == kSlots);
        CHECK(p.inference_headroom == kHeadroom);
        CHECK(p.worker_codec_threads >= 1);
        if (static_cast<size_t>(hw) >= kSlots + kHeadroom) {
            const size_t aggregate = p.worker_slots * static_cast<size_t>(p.worker_codec_threads);
            CHECK(aggregate + p.inference_headroom <= static_cast<size_t>(hw));
        } else {
            CHECK(p.worker_codec_threads == 1);
        }
    }

    // Spot-check exact per-worker allocations for default 4 worker slots + 1 headroom.
    CHECK(detail::plan_coordinator_codec_thread_budgets(0).worker_codec_threads == 1);
    CHECK(detail::plan_coordinator_codec_thread_budgets(2).worker_codec_threads == 1);
    CHECK(detail::plan_coordinator_codec_thread_budgets(4).worker_codec_threads == 1);
    CHECK(detail::plan_coordinator_codec_thread_budgets(8).worker_codec_threads == 1);
    CHECK(detail::plan_coordinator_codec_thread_budgets(16).worker_codec_threads == 3);
    CHECK(detail::plan_coordinator_codec_thread_budgets(32).worker_codec_threads == 7);
}

void test_scoped_budget_and_helpers() {
    // Default (single-image / outside batch pool): full hardware concurrency.
    CHECK(current_codec_thread_budget() == 0);
    CHECK(effective_codec_threads(16) == 16);
    CHECK(effective_codec_threads(8) == 8);
    CHECK(effective_codec_threads(0) == kDefaultCodecThreadsFallback);
    CHECK(resolve_avif_encoder_threads(0, 16) == 16);
    CHECK(resolve_avif_encoder_threads(4, 16) == 4);
    CHECK(webp_decode_use_threads(16) == 1);
    CHECK(webp_decode_use_threads(2) == 1);
    CHECK(webp_decode_use_threads(1) == 0);

    // Active budget = 1: AVIF auto drops to 1, explicit opts.avif_threads overrides,
    // and WebP internal threading is disabled (0).
    {
        const ScopedCodecThreadBudget guard(1);
        CHECK(current_codec_thread_budget() == 1);
        CHECK(effective_codec_threads(16) == 1);
        CHECK(resolve_avif_encoder_threads(0, 16) == 1);
        CHECK(resolve_avif_encoder_threads(6, 16) == 6);
        CHECK(webp_decode_use_threads(16) == 0);

        // Nested guard overrides and restores on scope exit.
        {
            const ScopedCodecThreadBudget inner(3);
            CHECK(current_codec_thread_budget() == 3);
            CHECK(effective_codec_threads(16) == 3);
            CHECK(resolve_avif_encoder_threads(0, 16) == 3);
            CHECK(resolve_avif_encoder_threads(8, 16) == 8);
            CHECK(webp_decode_use_threads(16) == 1);
        }

        CHECK(current_codec_thread_budget() == 1);
        CHECK(webp_decode_use_threads(16) == 0);
    }

    // Restored to unset after guard exits.
    CHECK(current_codec_thread_budget() == 0);
    CHECK(effective_codec_threads(16) == 16);
    CHECK(webp_decode_use_threads(16) == 1);

    // Active budget = 2: WebP internal threading is enabled (1).
    {
        const ScopedCodecThreadBudget guard(2);
        CHECK(effective_codec_threads(32) == 2);
        CHECK(resolve_avif_encoder_threads(0, 32) == 2);
        CHECK(resolve_avif_encoder_threads(12, 32) == 12);
        CHECK(webp_decode_use_threads(32) == 1);
    }

    // Thread isolation: a guard on one thread does not affect another thread.
    {
        const ScopedCodecThreadBudget main_guard(1);
        int other_budget = -1;
        int other_effective = -1;
        int other_webp = -1;
        std::thread worker([&]() {
            other_budget = current_codec_thread_budget();
            other_effective = effective_codec_threads(16);
            other_webp = webp_decode_use_threads(16);
        });
        worker.join();
        CHECK(other_budget == 0);
        CHECK(other_effective == 16);
        CHECK(other_webp == 1);
        CHECK(current_codec_thread_budget() == 1);
    }
    CHECK(current_codec_thread_budget() == 0);
}

void test_codec_roundtrips_under_budgets() {
    const Image src = make_pattern(32, 24, 3);

    // WebP round-trip with no budget (single-image), budget=1, and budget=2.
    {
        auto encoded = src.save_to_memory("webp", 85);
        CHECK(encoded.has_value());
        auto decoded_default = Image::load_from_memory(".webp", *encoded);
        CHECK(decoded_default.has_value());
        CHECK(decoded_default->width() == 32 && decoded_default->height() == 24);

        {
            const ScopedCodecThreadBudget guard(1);
            auto decoded_b1 = Image::load_from_memory(".webp", *encoded);
            CHECK(decoded_b1.has_value());
            CHECK(decoded_b1->width() == 32 && decoded_b1->height() == 24);
            auto encoded_b1 = src.save_to_memory("webp", 85);
            CHECK(encoded_b1.has_value());
        }
        {
            const ScopedCodecThreadBudget guard(2);
            auto decoded_b2 = Image::load_from_memory(".webp", *encoded);
            CHECK(decoded_b2.has_value());
            CHECK(decoded_b2->width() == 32 && decoded_b2->height() == 24);
        }
    }

    // AVIF round-trip under budget=1 (auto) and explicit opts.avif_threads > 0.
    if (avif_codec::avif_encode_available()) {
        EncoderOptions auto_opts;
        auto_opts.avif_speed = 10;
        auto_opts.avif_threads = 0;

        EncoderOptions explicit_opts;
        explicit_opts.avif_speed = 10;
        explicit_opts.avif_threads = 2;

        {
            const ScopedCodecThreadBudget guard(1);
            auto enc_auto = avif_codec::save(src, 80, {}, auto_opts);
            CHECK(enc_auto.has_value());
            auto dec_auto = avif_codec::load(*enc_auto);
            CHECK(dec_auto.has_value());
            CHECK(dec_auto->width() == 32 && dec_auto->height() == 24);

            auto enc_explicit = avif_codec::save(src, 80, {}, explicit_opts);
            CHECK(enc_explicit.has_value());
            auto dec_explicit = avif_codec::load(*enc_explicit);
            CHECK(dec_explicit.has_value());
            CHECK(dec_explicit->width() == 32 && dec_explicit->height() == 24);
        }
    }
}

void test_gpu_pipeline_propagates_worker_budgets(const fs::path& tmp) {
    const fs::path in_dir = tmp / "in";
    const fs::path out_dir = tmp / "out";
    fs::create_directories(in_dir);
    fs::create_directories(out_dir);

    std::vector<std::pair<std::string, std::string>> tasks;
    constexpr int kNumImages = 4;
    for (int i = 0; i < kNumImages; ++i) {
        const fs::path in_file = in_dir / ("img_" + std::to_string(i) + ".webp");
        const fs::path out_file = out_dir / ("img_" + std::to_string(i) + ".webp");
        CHECK(make_pattern(24 + i * 2, 20 + i * 2, 3)
                  .save(in_file, 85)
                  .has_value());
        tasks.emplace_back(in_file.string(), out_file.string());
    }

    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.min_tile_size = 16;
    cfg.max_tile_size = 256;
    cfg.tile_overlap = 4;
    cfg.batch_size = 1;
    cfg.output_format = "webp";
    cfg.output_quality = 85;

    std::string model_name = "Stub-x2";
    std::atomic<bool> cancel{false};
    std::mutex mu;
    std::vector<int> observed_save_budgets;
    std::vector<std::pair<std::string, std::string>> errors;

    BatchCallbacks cb;
    cb.on_saved = [&](const std::string&, const SavedTaskInfo&) {
        const int active = current_codec_thread_budget();
        std::lock_guard<std::mutex> lock(mu);
        observed_save_budgets.push_back(active);
    };
    cb.on_error = [&](const std::string& p, const std::string& msg) {
        std::lock_guard<std::mutex> lock(mu);
        errors.emplace_back(p, msg);
    };

    detail::BatchRunner runner{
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

    StubEngine eng0(2);
    std::vector<Engine*> engines = {&eng0};

    const auto expected_plan = detail::plan_gpu_pipeline_thread_budgets(
        std::thread::hardware_concurrency(), engines.size());

    CHECK(current_codec_thread_budget() == 0);
    std::vector<detail::GpuTaskStatus> outcomes;
    const size_t saved_count =
        detail::run_gpu_pipeline(runner, tasks, engines, &outcomes);
    CHECK(current_codec_thread_budget() == 0);

    CHECK(saved_count == static_cast<size_t>(kNumImages));
    CHECK(errors.empty());
    CHECK(observed_save_budgets.size() == static_cast<size_t>(kNumImages));
    for (int budget : observed_save_budgets) {
        CHECK(budget == expected_plan.save_codec_threads);
        CHECK(budget >= 1);
    }
}

void test_cpu_batch_propagates_worker_budgets(const fs::path& tmp) {
    const fs::path in_dir = tmp / "cpu_in";
    const fs::path out_dir = tmp / "cpu_out";
    fs::create_directories(in_dir);
    fs::create_directories(out_dir);

    std::vector<std::pair<std::string, std::string>> tasks;
    constexpr int kNumImages = 4;
    for (int i = 0; i < kNumImages; ++i) {
        const fs::path in_file = in_dir / ("cpu_img_" + std::to_string(i) + ".webp");
        const fs::path out_file = out_dir / ("cpu_img_" + std::to_string(i) + ".webp");
        CHECK(make_pattern(24 + i * 2, 20 + i * 2, 3).save(in_file, 85).has_value());
        tasks.emplace_back(in_file.string(), out_file.string());
    }

    ProcessingConfig cfg;
    cfg.tile_size = 64;
    cfg.min_tile_size = 16;
    cfg.max_tile_size = 256;
    cfg.tile_overlap = 4;
    cfg.batch_size = 1;
    cfg.output_format = "webp";
    cfg.output_quality = 85;

    std::string model_name = "Stub-x2";
    std::atomic<bool> cancel{false};
    std::mutex mu;
    std::vector<int> observed_budgets;
    std::vector<std::pair<std::string, std::string>> errors;

    BatchCallbacks cb;
    cb.on_saved = [&](const std::string&, const SavedTaskInfo&) {
        const int active = current_codec_thread_budget();
        std::lock_guard<std::mutex> lock(mu);
        observed_budgets.push_back(active);
    };
    cb.on_error = [&](const std::string& p, const std::string& msg) {
        std::lock_guard<std::mutex> lock(mu);
        errors.emplace_back(p, msg);
    };

    detail::BatchRunner runner{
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

    StubEngine eng0(2);
    StubEngine eng1(2);
    std::mutex pool_mu;
    std::vector<Engine*> available = {&eng0, &eng1};
    auto acquire = [&]() -> Engine* {
        std::lock_guard<std::mutex> lk(pool_mu);
        Engine* e = available.back();
        available.pop_back();
        return e;
    };
    auto release = [&](Engine* e) {
        std::lock_guard<std::mutex> lk(pool_mu);
        available.push_back(e);
    };

    constexpr size_t kWorkers = 2;
    constexpr unsigned int kSimulatedHw = 8;
    const auto expected = detail::plan_cpu_batch_thread_budgets(kSimulatedHw, kWorkers);
    CHECK(expected.codec_threads_per_worker == 4);

    CHECK(current_codec_thread_budget() == 0);
    const size_t succeeded = detail::run_cpu_batch_workers(runner, tasks, kWorkers, acquire, release, kSimulatedHw);
    CHECK(current_codec_thread_budget() == 0);

    CHECK(succeeded == static_cast<size_t>(kNumImages));
    CHECK(errors.empty());
    CHECK(observed_budgets.size() == static_cast<size_t>(kNumImages));
    for (int budget : observed_budgets) {
        CHECK(budget == expected.codec_threads_per_worker);
        CHECK(budget >= 1);
    }

    // Single-worker path (jobs <= 1) runs on the calling thread with no budget cap.
    observed_budgets.clear();
    const fs::path single_out = out_dir / "single_out.webp";
    CHECK(runner.process_one(tasks[0].first, single_out.string(), eng0) == detail::TaskResult::Success);
    CHECK(current_codec_thread_budget() == 0);
    CHECK(observed_budgets.size() == 1);
    CHECK(observed_budgets[0] == 0);
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_gpu_batch_codec_budgets";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);

    test_budget_partitioning_math();
    test_cpu_batch_budget_partitioning_math();
    test_coordinator_budget_partitioning_math();
    test_scoped_budget_and_helpers();
    test_codec_roundtrips_under_budgets();
    test_gpu_pipeline_propagates_worker_budgets(tmp);
    test_cpu_batch_propagates_worker_budgets(tmp);

    fs::remove_all(tmp, ec);
    std::cout << "OK test_gpu_batch_codec_budgets\n";
    return 0;
}
