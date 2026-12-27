// Long-lived engine lifecycle policy (core/distributed/engine_lifecycle):
// the GUI process hosted two full copies of the model weights — one in the
// Coordinator's lazily created engine (kept warm forever) and one (or more) in
// the local batch EnginePool. The idle-release policy is the pure, injectable
// half of the fix: a clock-fed decision plus a factory so the release/recreate
// path can be exercised without ncnn, Vulkan or a real model.
#include "core/distributed/engine_lifecycle.hpp"
#include "core/distributed/coordinator.hpp"

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <deque>
#include <vector>
#include <expected>

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__,    \
                         #expr);                                                    \
            std::exit(1);                                                           \
        }                                                                           \
    } while (0)

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Tp = Clock::time_point;

// Minimal Engine implementation: nothing is decoded, nothing is inferred, it
// only has to exist, report a device and get destroyed.
class FakeEngine final : public upix::Engine {
public:
    FakeEngine(std::shared_ptr<int> live_count, char* destroyed)
        : live_count_(std::move(live_count)), destroyed_(destroyed) {
        ++*live_count_;
    }
    ~FakeEngine() override {
        --*live_count_;
        if (destroyed_ != nullptr) *destroyed_ = 1;
    }

    auto initialize(upix::DeviceType preferred, int = -1) -> std::expected<void, upix::EngineError> override {
        device_ = preferred;
        return {};
    }
    auto list_devices() -> std::vector<upix::DeviceCapability> override { return {}; }
    auto load_model(const std::string& param_path,
                    const std::string& bin_path) -> std::expected<void, upix::EngineError> override {
        (void)param_path;
        (void)bin_path;
        return {};
    }
    auto process(const float*, float*, int, int, int,
                 const std::atomic<bool>&) -> std::expected<void, upix::EngineError> override {
        return {};
    }
    auto benchmark(int) -> float override { return 1.0f; }
    void unload_model() override {}
    upix::DeviceType current_device() const override { return device_; }
    bool is_initialized() const override { return true; }
    std::string model_name() const override { return "fake-model"; }

private:
    std::shared_ptr<int> live_count_;
    char* destroyed_ = nullptr;
    upix::DeviceType device_ = upix::DeviceType::CPU;
};

struct Harness {
    std::shared_ptr<int> live = std::make_shared<int>(0);
    // One flag per created engine (std::deque so the addresses stay stable).
    std::deque<char> destroyed;
    int create_calls = 0;
    bool fail_create = false;
    upix::IdleEngineSlot slot;

    explicit Harness(std::chrono::seconds idle_timeout)
        : slot(
              [this]() -> std::expected<std::unique_ptr<upix::Engine>, std::string> {
                  ++create_calls;
                  if (fail_create) {
                      return std::unexpected("fake engine unavailable");
                  }
                  destroyed.push_back(0);
                  return std::make_unique<FakeEngine>(live, &destroyed.back());
              },
              upix::EngineIdlePolicy(idle_timeout)) {}
};

} // namespace

int main() {
    const Tp t0{};

    // ---- 1. A disabled policy (timeout <= 0) keeps the engine warm forever:
    // the pre-policy behavior, and the escape hatch for users who want a
    // steady-state warm engine.
    {
        Harness h(0s);
        CHECK(!h.slot.policy().enabled());
        CHECK(!h.slot.policy().remaining(t0).has_value());
        CHECK(h.slot.acquire(t0).has_value());
        CHECK(h.slot.has_engine());
        CHECK(*h.live == 1);
        CHECK(!h.slot.release_if_idle(t0 + 24h));
        CHECK(h.slot.has_engine());
        CHECK(*h.live == 1);
        CHECK(h.create_calls == 1);
        CHECK(h.slot.policy().sweep_interval() == 0ms);
    }

    // ---- 2. Release only after the idle window has actually elapsed, and the
    // engine object (its weights) really gets destroyed.
    {
        Harness h(120s);
        // remaining() reports the exact deadline for event-driven waiters and
        // stays empty for a never-used/disabled policy.
        CHECK(!upix::EngineIdlePolicy(120s).remaining(t0).has_value());
        CHECK(h.slot.acquire(t0).has_value());
        CHECK(h.slot.policy().remaining(t0) == std::chrono::milliseconds{120000});
        CHECK(h.slot.policy().remaining(t0 + 30s) == std::chrono::milliseconds{90000});
        CHECK(h.slot.policy().remaining(t0 + 120s) == std::chrono::milliseconds{0});
        CHECK(h.slot.policy().remaining(t0 + 500s) == std::chrono::milliseconds{0});
        CHECK(!h.slot.release_if_idle(t0 + 119s));
        CHECK(h.slot.has_engine());
        CHECK(*h.live == 1);
        CHECK(h.slot.release_if_idle(t0 + 120s));
        CHECK(!h.slot.has_engine());
        CHECK(*h.live == 0);
        CHECK(h.destroyed.size() == 1 && h.destroyed[0] != 0);
        // Releasing twice is a no-op, not a second destruction.
        CHECK(!h.slot.release_if_idle(t0 + 3600s));
        CHECK(h.create_calls == 1);
    }

    // ---- 3. The next use after a release recreates the engine (the model is
    // reloaded by the owner), so remote submissions keep working.
    {
        Harness h(60s);
        CHECK(h.slot.acquire(t0).has_value());
        CHECK(h.slot.release_if_idle(t0 + 60s));
        CHECK(!h.slot.has_engine());
        auto again = h.slot.acquire(t0 + 61s);
        CHECK(again.has_value());
        CHECK(*again != nullptr);
        CHECK(h.slot.has_engine());
        CHECK(*h.live == 1);
        CHECK(h.create_calls == 2);
        // The fresh engine gets a full idle window of its own.
        CHECK(!h.slot.release_if_idle(t0 + 61s + 59s));
        CHECK(h.slot.release_if_idle(t0 + 61s + 60s));
        CHECK(*h.live == 0);
    }

    // ---- 4. Activity extends the window: a long inference must not be
    // released one timeout after it *started*.
    {
        Harness h(60s);
        CHECK(h.slot.acquire(t0).has_value());
        h.slot.touch(t0 + 50s);  // e.g. inference still running / just finished
        CHECK(!h.slot.release_if_idle(t0 + 100s));
        CHECK(h.slot.has_engine());
        CHECK(h.slot.release_if_idle(t0 + 110s));
        CHECK(!h.slot.has_engine());
    }

    // ---- 5. touch() with no engine (already released) is harmless.
    {
        Harness h(60s);
        h.slot.touch(t0);
        CHECK(!h.slot.has_engine());
        CHECK(!h.slot.release_if_idle(t0 + 1000s));
    }

    // ---- 6. Factory failure surfaces as an error and leaves no engine behind
    // (a retry can still succeed — one bad initialization must not poison the
    // coordinator).
    {
        Harness h(60s);
        h.fail_create = true;
        auto failed = h.slot.acquire(t0);
        CHECK(!failed.has_value());
        CHECK(!failed.error().empty());
        CHECK(!h.slot.has_engine());
        h.fail_create = false;
        CHECK(h.slot.acquire(t0).has_value());
        CHECK(h.slot.has_engine());
        CHECK(*h.live == 1);
    }

    // ---- 7. Sweep cadence: a quarter of the timeout, clamped to [1s, 15s], so
    // the reaper wakes close to the deadline without spinning.
    {
        CHECK(upix::EngineIdlePolicy(120s).sweep_interval() == 15s);
        CHECK(upix::EngineIdlePolicy(60s).sweep_interval() == 15s);
        CHECK(upix::EngineIdlePolicy(8s).sweep_interval() == 2s);
        CHECK(upix::EngineIdlePolicy(2s).sweep_interval() == 1s);
        CHECK(upix::EngineIdlePolicy(1s).sweep_interval() == 1s);
        CHECK(upix::EngineIdlePolicy(-5s).sweep_interval() == 0ms);
        CHECK(upix::EngineIdlePolicy::kDefaultIdleTimeout >= 60s);
    }

#ifndef _WIN32
    // ---- 8. Environment knob (UPIX_COORDINATOR_ENGINE_IDLE_SECS): unset/empty
    // -> default, 0 -> disabled, positive -> that many seconds, garbage ->
    // default instead of a random window.
    {
        unsetenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() ==
              upix::EngineIdlePolicy::kDefaultIdleTimeout);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "", 1);
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() ==
              upix::EngineIdlePolicy::kDefaultIdleTimeout);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "0", 1);
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() == 0s);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "300", 1);
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() == 300s);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "not-a-number", 1);
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() ==
              upix::EngineIdlePolicy::kDefaultIdleTimeout);
        setenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS", "-30", 1);
        CHECK(upix::EngineIdlePolicy::idle_timeout_from_env() ==
              upix::EngineIdlePolicy::kDefaultIdleTimeout);
        unsetenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
    }
#endif

    // ---- 9. Coordinator wiring: the env knob (or the default) is what the
    // reaper will use, and set_engine_idle_timeout() overrides it. Constructing
    // the coordinator must NOT create an engine (it is still lazy).
    {
        unsetenv("UPIX_COORDINATOR_ENGINE_IDLE_SECS");
        upix::Coordinator coordinator;
        CHECK(coordinator.engine_idle_timeout() ==
              upix::EngineIdlePolicy::kDefaultIdleTimeout);
        coordinator.set_engine_idle_timeout(5s);
        CHECK(coordinator.engine_idle_timeout() == 5s);
        coordinator.set_engine_idle_timeout(0s);
        CHECK(coordinator.engine_idle_timeout() == 0s);
    }

    std::println("test_engine_lifecycle: all checks passed");
    return 0;
}
