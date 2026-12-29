// Unit tests for share/core/gpu_deep_idle.{hpp,cpp}:
//   - trim_process_memory() executes cleanly after transient heap allocations
//   - live_engine_count() tracks Engine construction and destruction
//   - deep_idle_force_release_gpu() refuses teardown while any Engine is alive
//   - deep_idle_force_release_gpu() tears down the global Vulkan stack once all
//     engines are destroyed, is idempotent, and re-arms on subsequent init.
//
// Built as `test_gpu_force_release`.
#include "core/engine.hpp"
#include "core/gpu_deep_idle.hpp"
#include "core/ncnn_engine_impl.hpp"
#include "utils/image_internal.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <vector>
#include <expected>

#if NCNN_VULKAN
#include <gpu.h>
#endif

using namespace upix;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::println(stderr, "FAIL {}:{}: {}", __FILE__, __LINE__, #cond); \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

namespace {

class DummyEngine final : public Engine {
public:
    auto initialize(DeviceType preferred, int = -1) -> std::expected<void, EngineError> override {
        device_ = preferred;
        return {};
    }
    auto list_devices() -> std::vector<DeviceCapability> override { return {}; }
    auto load_model(const std::string&, const std::string&) -> std::expected<void, EngineError> override { return {}; }
    auto process(const float*, float*, int, int, int,
                 const std::atomic<bool>&) -> std::expected<void, EngineError> override {
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    auto current_device() const -> DeviceType override { return device_; }
    bool is_initialized() const override { return true; }
    auto model_name() const -> std::string override { return "dummy"; }

private:
    DeviceType device_ = DeviceType::CPU;
};

void test_trim_process_memory_noop_safe() {
    {
        std::vector<uint8_t> transient(4 * 1024 * 1024, 0x5A);
        CHECK(transient.size() == 4 * 1024 * 1024);
    }
    detail::png_worker_pool_touch_inline_slot_for_test(128 * 1024);
    const auto before_stats = detail::png_worker_pool_stats();
    CHECK(before_stats.inline_slot_initialized);
    CHECK(before_stats.inline_slot_scratch_capacity >= 128 * 1024);

    const uint64_t before_count = trim_process_memory_count();
    trim_process_memory();
    CHECK(trim_process_memory_count() == before_count + 1);

    const auto after_stats = detail::png_worker_pool_stats();
    CHECK(!after_stats.inline_slot_initialized);
    CHECK(after_stats.inline_slot_scratch_capacity == 0);
}

void test_force_release_before_gpu_stack_init() {
    CHECK(live_engine_count() == 0);
    CHECK(!is_gpu_stack_torn_down());
    CHECK(!deep_idle_force_release_gpu());
    CHECK(!is_gpu_stack_torn_down());
}

void test_live_engine_guard_blocks_force_release() {
    CHECK(live_engine_count() == 0);
    {
        DummyEngine engine;
        CHECK(live_engine_count() == 1);
        {
#if NCNN_VULKAN
            std::lock_guard<std::mutex> lock(detail::g_vulkan_init_mutex);
#endif
            note_gpu_stack_present();
        }
        CHECK(!is_gpu_stack_torn_down());
        CHECK(!deep_idle_force_release_gpu());
        CHECK(!is_gpu_stack_torn_down());
    }
    CHECK(live_engine_count() == 0);
}

void test_force_release_after_engine_destroyed() {
    CHECK(live_engine_count() == 0);
#if NCNN_VULKAN
    int gpu_count = 0;
    {
        std::lock_guard<std::mutex> lock(detail::g_vulkan_init_mutex);
        ncnn::create_gpu_instance();
        gpu_count = ncnn::get_gpu_count();
        if (gpu_count > 0) {
            note_gpu_stack_present();
        }
    }
    if (gpu_count > 0) {
        CHECK(!is_gpu_stack_torn_down());
        CHECK(deep_idle_force_release_gpu());
        CHECK(is_gpu_stack_torn_down());
        // Idempotent when already torn down.
        CHECK(deep_idle_force_release_gpu());
        CHECK(is_gpu_stack_torn_down());

        // Subsequent GPU init re-arms cleanly.
        {
            std::lock_guard<std::mutex> lock(detail::g_vulkan_init_mutex);
            ncnn::create_gpu_instance();
            CHECK(ncnn::get_gpu_count() > 0);
            note_gpu_stack_present();
        }
        CHECK(!is_gpu_stack_torn_down());
        CHECK(deep_idle_force_release_gpu());
        CHECK(is_gpu_stack_torn_down());
    } else {
        CHECK(!deep_idle_force_release_gpu());
    }
#else
    CHECK(!deep_idle_force_release_gpu());
    CHECK(!is_gpu_stack_torn_down());
#endif
}

}  // namespace

int main() {
    test_trim_process_memory_noop_safe();
    test_force_release_before_gpu_stack_init();
    test_live_engine_guard_blocks_force_release();
    test_force_release_after_engine_destroyed();
    std::println("test_gpu_force_release: PASS");
    return 0;
}
