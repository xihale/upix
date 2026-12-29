// app/job_phase.hpp — job lifecycle phase shared by app state and pure policies.
#pragma once

namespace upix::gui {

enum class JobPhase { Idle, Running, Cancelling, Done, PartialFailure, Error, Cancelled };

inline constexpr bool isJobActivePhase(JobPhase phase) noexcept {
    return phase == JobPhase::Running || phase == JobPhase::Cancelling;
}

} // namespace upix::gui
