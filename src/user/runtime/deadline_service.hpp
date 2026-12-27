#pragma once

#include "ok/sched/scheduler.hpp"

namespace ok::user::native
{
// Scans and device service can consume the whole remaining interval.
template <class Clock>
Result<u64> expire_at_sample(
    sched::SchedulerState& scheduler,
    Clock sample,
    std::span<u16, sched::max_processes> processes,
    usize& count
)
{
    auto now = sample();
    if (now)
    {
        count = scheduler.expire_deadlines(now.value(), processes);
    }
    return now;
}

template <class Clock>
bool idle_before_deadline(u64 deadline, Clock sample)
{
    // A zero process key requests bookkeeping on each pass.
    if (deadline == 0 || deadline == sched::DeadlineHeap<sched::deadline_keys>::never)
    {
        return true;
    }
    const auto now = sample();
    return now && now.value() < deadline;
}
} // namespace ok::user::native
