// Multi-GPU batch unit tests:
//   1. Per-GPU VRAM admission budgeting (`plan_multi_gpu_workers`) ensures a
//      lower-VRAM secondary GPU is capped independently without constraining a
//      higher-VRAM primary GPU.
//   2. Multi-device recovery planning (`plan_multi_gpu_recovery`) isolates a
//      failed GPU when healthy GPUs remain and preserves single-engine fallback
//      when only one GPU was active or every GPU failed.
//   3. `run_gpu_pipeline` dispatches tasks concurrently across multiple engines
//      over the shared work-stealing queue and records accurate
//      `outcome_engine_indices` when one device injects a transient failure.
//
// Built as `test_multi_gpu_batch` (pure unit test, no Vulkan hardware needed).

#include "core/batch_internal.hpp"
#include "core/engine.hpp"
#include "utils/image.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <print>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::println(stderr, "FAIL line {}: {}", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

class MultiGpuStubEngine : public upix::Engine {
public:
    explicit MultiGpuStubEngine(int scale = 2, bool fail_transient = false)
        : scale_(scale), fail_transient_(fail_transient) {}

    auto initialize(upix::DeviceType /*preferred*/, int /*gpu_id*/ = -1)
        -> upix::expected<void, upix::EngineError> override {
        return {};
    }
    auto list_devices() -> std::vector<upix::DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&)
        -> upix::expected<void, upix::EngineError> override {
        return {};
    }
    auto process(const float* in, float* out, int w, int h, int c,
                 const std::atomic<bool>& /*cancel*/)
        -> upix::expected<void, upix::EngineError> override {
        ++calls_;
        if (delay_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        if (fail_transient_) {
            return std::unexpected(upix::EngineError{
                210, "simulated VK_ERROR_DEVICE_LOST", /*transient_gpu=*/true});
        }
        const int ow = w * scale_;
        const int oh = h * scale_;
        for (int y = 0; y < oh; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < ow; ++x) {
                const int sx = x / scale_;
                const size_t src = (static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx)) * static_cast<size_t>(c);
                const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(ow) + static_cast<size_t>(x)) * static_cast<size_t>(c);
                for (int ch = 0; ch < c; ++ch) {
                    out[dst + static_cast<size_t>(ch)] = in[src + static_cast<size_t>(ch)];
                }
            }
        }
        return {};
    }
    auto process_u8(const uint8_t* in, uint8_t* out, int w, int h, int c,
                    const std::atomic<bool>& /*cancel*/,
                    std::function<void(const upix::ProcessingProgress&)> /*progress_callback*/)
        -> upix::expected<void, upix::EngineError> override {
        ++calls_;
        if (delay_ms_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        if (fail_transient_) {
            return std::unexpected(upix::EngineError{
                210, "simulated VK_ERROR_DEVICE_LOST", /*transient_gpu=*/true});
        }
        const int ow = w * scale_;
        const int oh = h * scale_;
        for (int y = 0; y < oh; ++y) {
            const int sy = y / scale_;
            for (int x = 0; x < ow; ++x) {
                const int sx = x / scale_;
                const size_t src = (static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx)) * static_cast<size_t>(c);
                const size_t dst = (static_cast<size_t>(y) * static_cast<size_t>(ow) + static_cast<size_t>(x)) * static_cast<size_t>(c);
                for (int ch = 0; ch < c; ++ch) {
                    out[dst + static_cast<size_t>(ch)] = in[src + static_cast<size_t>(ch)];
                }
            }
        }
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> upix::DeviceType override {
        return upix::DeviceType::GPU_VULKAN;
    }
    auto is_initialized() const -> bool override { return true; }
    auto model_name() const -> std::string override { return "stub"; }
    auto get_scale_factor() const -> int override { return scale_; }
    auto model_input_channels() const -> int override { return 3; }

    int delay_ms_ = 0;
    std::atomic<int> calls_{0};

private:
    int scale_ = 2;
    bool fail_transient_ = false;
};

auto make_test_png(const fs::path& path, int w, int h) -> bool {
    fs::create_directories(path.parent_path());
    upix::Image img(w, h, 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 3;
            img.data()[idx + 0] = static_cast<uint8_t>((x * 13) & 0xFF);
            img.data()[idx + 1] = static_cast<uint8_t>((y * 17) & 0xFF);
            img.data()[idx + 2] = 96;
        }
    }
    return img.save(path, 90).has_value();
}

void test_per_gpu_vram_admission() {
    std::vector<std::pair<std::string, std::string>> tasks;
    for (int i = 0; i < 8; ++i) {
        tasks.emplace_back("in_" + std::to_string(i) + ".png",
                           "out_" + std::to_string(i) + ".png");
    }
    auto fake_sniffer = [](const fs::path&) -> std::pair<uint32_t, uint32_t> {
        return {1920, 1080};
    };

    // Heterogeneous GPUs: GPU 0 has 16 GiB VRAM, GPU 1 has 1.5 GiB VRAM.
    // With explicit `-j 4`, GPU 1 must be capped to 1 worker by VRAM without
    // constraining GPU 0 (which fits 4 workers).
    const std::vector<upix::detail::GpuDeviceBudgetInput> devices{
        {.gpu_id = 0, .budget_mb = 16384, .banded_queue = true},
        {.gpu_id = 1, .budget_mb = 1500, .banded_queue = true},
    };
    const auto plans = upix::detail::plan_multi_gpu_workers(
        devices, tasks, /*worker_overhead_mb=*/400, /*param_bytes=*/16384,
        /*scale=*/4, /*est_tile_size=*/256, /*est_overlap=*/16,
        /*requested_jobs=*/4, /*jobs_explicit=*/true, fake_sniffer);
    CHECK(plans.size() == 2);
    if (plans.size() == 2) {
        CHECK(plans[0].gpu_id == 0);
        CHECK(plans[1].gpu_id == 1);
        CHECK(plans[0].workers == 4);
        CHECK(!plans[0].capped_by_vram);
        CHECK(plans[1].workers == 1);
        CHECK(plans[1].capped_by_vram);
    }

    // Auto mode (`jobs_explicit = false`) with smaller frames: high-VRAM GPU
    // picks 2 workers while tight-VRAM GPU stays at 1 worker.
    auto small_sniffer = [](const fs::path&) -> std::pair<uint32_t, uint32_t> {
        return {512, 512};
    };
    const auto auto_plans = upix::detail::plan_multi_gpu_workers(
        devices, tasks, /*worker_overhead_mb=*/400, /*param_bytes=*/16384,
        /*scale=*/2, /*est_tile_size=*/128, /*est_overlap=*/16,
        /*requested_jobs=*/1, /*jobs_explicit=*/false, small_sniffer);
    CHECK(auto_plans.size() == 2);
    if (auto_plans.size() == 2) {
        CHECK(auto_plans[0].workers == 2);
        CHECK(auto_plans[1].workers == 1);
    }

    // Task-count clamping: 2 tasks across 2 GPUs gives 1 worker each;
    // 2 tasks across 3 GPUs gives 1, 1, 0.
    std::vector<std::pair<std::string, std::string>> two_tasks{
        {"a.png", "out_a.png"},
        {"b.png", "out_b.png"},
    };
    const auto clamped_two = upix::detail::plan_multi_gpu_workers(
        devices, two_tasks, /*worker_overhead_mb=*/200, /*param_bytes=*/16384,
        /*scale=*/2, /*est_tile_size=*/128, /*est_overlap=*/16,
        /*requested_jobs=*/4, /*jobs_explicit=*/true, small_sniffer);
    CHECK(clamped_two.size() == 2);
    if (clamped_two.size() == 2) {
        CHECK(clamped_two[0].workers + clamped_two[1].workers == 2);
        CHECK(clamped_two[0].workers == 1 && clamped_two[1].workers == 1);
    }

    const std::vector<upix::detail::GpuDeviceBudgetInput> three_devices{
        {.gpu_id = 0, .budget_mb = 16384, .banded_queue = true},
        {.gpu_id = 1, .budget_mb = 16384, .banded_queue = true},
        {.gpu_id = 2, .budget_mb = 16384, .banded_queue = true},
    };
    const auto clamped_three = upix::detail::plan_multi_gpu_workers(
        three_devices, two_tasks, /*worker_overhead_mb=*/200, /*param_bytes=*/16384,
        /*scale=*/2, /*est_tile_size=*/128, /*est_overlap=*/16,
        /*requested_jobs=*/2, /*jobs_explicit=*/true, small_sniffer);
    CHECK(clamped_three.size() == 3);
    if (clamped_three.size() == 3) {
        CHECK(clamped_three[0].workers == 1);
        CHECK(clamped_three[1].workers == 1);
        CHECK(clamped_three[2].workers == 0);
    }
    std::println("1. per-GPU VRAM admission budgeting: OK");
}

void test_multi_gpu_recovery_planning() {
    // Single-GPU failure preserves single-engine fallback.
    {
        const std::vector<int> active{0, 0};
        const std::vector<int> failed{0};
        const auto plan = upix::detail::plan_multi_gpu_recovery(active, failed);
        CHECK(plan.use_single_engine_fallback);
        CHECK(plan.healthy_gpu_ids.empty());
        CHECK(plan.failed_gpu_ids == std::vector<int>({0}));
        CHECK(plan.rebuild_gpu_ids == std::vector<int>({0}));
    }

    // Multi-GPU partial failure isolates the failed GPU and rebuilds healthy GPUs.
    {
        const std::vector<int> active{0, 0, 1, 2};
        const std::vector<int> failed{1, 1};
        const auto plan = upix::detail::plan_multi_gpu_recovery(active, failed);
        CHECK(!plan.use_single_engine_fallback);
        CHECK(plan.failed_gpu_ids == std::vector<int>({1}));
        CHECK(plan.healthy_gpu_ids == std::vector<int>({0, 2}));
        CHECK(plan.rebuild_gpu_ids == std::vector<int>({0, 2}));
    }

    // All GPUs failed -> single-engine fallback on primary GPU.
    {
        const std::vector<int> active{1, 2};
        const std::vector<int> failed{2, 1};
        const auto plan = upix::detail::plan_multi_gpu_recovery(active, failed);
        CHECK(plan.use_single_engine_fallback);
        CHECK(plan.healthy_gpu_ids.empty());
        CHECK(plan.failed_gpu_ids == std::vector<int>({1, 2}));
        CHECK(plan.rebuild_gpu_ids == std::vector<int>({1}));
    }
    std::println("2. multi-device recovery planning: OK");
}

void test_multi_engine_pipeline_and_device_isolation() {
    const fs::path tmp = fs::temp_directory_path() / "upix_test_multi_gpu_batch";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    std::vector<std::pair<std::string, std::string>> tasks;
    for (int i = 0; i < 6; ++i) {
        const fs::path in = tmp / "in" / ("img_" + std::to_string(i) + ".png");
        const fs::path out = tmp / "out" / ("img_" + std::to_string(i) + ".png");
        CHECK(make_test_png(in, 16, 16));
        tasks.emplace_back(in.string(), out.string());
    }

    upix::ProcessingConfig cfg;
    cfg.tile_size = 16;
    cfg.min_tile_size = 16;
    cfg.tile_overlap = 0;

    upix::BatchCallbacks callbacks;
    std::atomic<bool> cancel{false};
    const std::string model = "stub";
    upix::detail::BatchRunner runner{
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
        .overwrite_policy = upix::OverwritePolicy::Overwrite,
        .batch_start_time = std::chrono::steady_clock::now(),
    };

    // Part A: 2 healthy engines pull concurrently from the shared queue.
    {
        MultiGpuStubEngine eng0(2, /*fail_transient=*/false);
        MultiGpuStubEngine eng1(2, /*fail_transient=*/false);
        eng0.delay_ms_ = 10;
        eng1.delay_ms_ = 10;
        std::vector<upix::Engine*> engines{&eng0, &eng1};
        std::vector<upix::detail::GpuTaskStatus> outcomes;
        std::vector<std::string> errors;
        std::vector<int> failed_eng_idx;
        const size_t saved = upix::detail::run_gpu_pipeline(
            runner, tasks, engines, &outcomes, &errors, &failed_eng_idx);
        CHECK(saved == tasks.size());
        CHECK(eng0.calls_.load() > 0);
        CHECK(eng1.calls_.load() > 0);
        CHECK(eng0.calls_.load() + eng1.calls_.load() == static_cast<int>(tasks.size()));
    }

    // Part B: Engine 1 (GPU #1) fails with a transient Vulkan error while
    // Engine 0 (GPU #0) succeeds; outcome_engine_indices identifies GPU #1,
    // recovery isolates GPU #1, and retrying on GPU #0 finishes all tasks.
    {
        fs::remove_all(tmp / "out", ec);
        MultiGpuStubEngine eng0(2, /*fail_transient=*/false);
        MultiGpuStubEngine eng1(2, /*fail_transient=*/true);
        eng0.delay_ms_ = 15;
        std::vector<upix::Engine*> engines{&eng0, &eng1};
        std::vector<upix::detail::GpuTaskStatus> outcomes;
        std::vector<std::string> errors;
        std::vector<int> failed_eng_idx;

        const size_t round1_saved = upix::detail::run_gpu_pipeline(
            runner, tasks, engines, &outcomes, &errors, &failed_eng_idx);
        CHECK(outcomes.size() == tasks.size());
        CHECK(failed_eng_idx.size() == tasks.size());

        std::vector<std::pair<std::string, std::string>> retryable;
        std::vector<int> failed_gpu_ids;
        const std::vector<int> active_gpu_ids{0, 1};
        for (size_t i = 0; i < outcomes.size(); ++i) {
            if (outcomes[i] == upix::detail::GpuTaskStatus::FailedRetryable) {
                retryable.push_back(tasks[i]);
                CHECK(failed_eng_idx[i] == 1);
                failed_gpu_ids.push_back(active_gpu_ids[static_cast<size_t>(failed_eng_idx[i])]);
            }
        }
        CHECK(!retryable.empty());
        const auto plan = upix::detail::plan_multi_gpu_recovery(active_gpu_ids, failed_gpu_ids);
        CHECK(!plan.use_single_engine_fallback);
        CHECK(plan.failed_gpu_ids == std::vector<int>({1}));
        CHECK(plan.rebuild_gpu_ids == std::vector<int>({0}));

        // Retry only the failed tasks on healthy GPU #0.
        std::vector<upix::Engine*> healthy_engines{&eng0};
        const size_t round2_saved = upix::detail::run_gpu_pipeline(
            runner, retryable, healthy_engines, &outcomes, &errors, &failed_eng_idx);
        CHECK(round1_saved + round2_saved == tasks.size());
    }

    fs::remove_all(tmp, ec);
    std::println("3. multi-engine pipeline dispatch and device isolation: OK");
}

}  // namespace

int main() {
    test_per_gpu_vram_admission();
    test_multi_gpu_recovery_planning();
    test_multi_engine_pipeline_and_device_isolation();

    if (g_failures > 0) {
        std::println(stderr, "test_multi_gpu_batch: {} failure(s)", g_failures);
        return 1;
    }
    std::println("test_multi_gpu_batch: all OK");
    return 0;
}
