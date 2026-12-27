#include "engine_lifecycle.hpp"

#include <optional>
#include <utility>

namespace upix {

std::chrono::seconds EngineIdlePolicy::idle_timeout_from_env() {
    return parse_idle_timeout_from_env(
        "UPIX_COORDINATOR_ENGINE_IDLE_SECS",
        kDefaultIdleTimeout,
        /*max_seconds=*/std::nullopt,
        "Coordinator",
        "keep the engine warm",
        "the local engine stays warm for the process lifetime");
}

IdleEngineSlot::IdleEngineSlot(Factory factory, EngineIdlePolicy policy)
    : factory_(std::move(factory)), policy_(policy) {}

auto IdleEngineSlot::acquire(std::chrono::steady_clock::time_point now) -> std::expected<Engine*, std::string> {
    if (engine_ == nullptr) {
        // A stale last-use time would otherwise make the freshly created
        // engine look idle the moment it returns.
        auto made = factory_();
        if (!made) {
            return std::unexpected(made.error());
        }
        engine_ = std::move(*made);
        ++created_;
    }
    policy_.note_used(now);
    return engine_.get();
}

void IdleEngineSlot::touch(std::chrono::steady_clock::time_point now) {
    if (engine_ != nullptr) {
        policy_.note_used(now);
    }
}

bool IdleEngineSlot::release_if_idle(std::chrono::steady_clock::time_point now) {
    if (engine_ == nullptr || !policy_.expired(now)) {
        return false;
    }
    // Destroying the engine is what actually gives the model weights back.
    engine_.reset();
    return true;
}

} // namespace upix
