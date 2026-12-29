#pragma once

#include "ok/sched/scheduler.hpp"
#include "ok/smp/process_work.hpp"

namespace ok::user::native
{
// One row follows its process on migration. An exclusive signal transaction
// already excludes every local holder, including during slot recycling.
class TimerOwner final
{
    using Gate = smp::ServingGate<smp::LockRank::timer_owner>;

    struct alignas(smp::concurrent_locks ? 64 : alignof(Gate)) Row
    {
        Gate gate;
    };

    static inline constinit std::array<Row, sched::max_processes> rows_{};
    using Local = smp::ServiceDomain<smp::LockRank::signal>::Local;
    std::optional<Local> admission_;
    Gate::Guard guard_;

public:
    explicit TimerOwner(usize slot)
        : admission_(
              smp::signal_gate.owned_by_current_cpu() ? std::optional<Local>{}
                                                      : std::optional<Local>{std::in_place, smp::signal_gate}
          )
        , guard_(rows_[slot].gate)
    {
        if (!guard_.status())
        {
            __builtin_trap();
        }
    }
};
} // namespace ok::user::native
