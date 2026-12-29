#pragma once

#include "ok/sched/idle_window.hpp"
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
    if (deadline == sched::DeadlineHeap<sched::deadline_keys>::never)
    {
        return true;
    }
    const auto now = sample();
    return now && now.value() < deadline;
}

// CPU 0 remains the timer owner while a module drives its own wait loop.
inline bool wait_with_deadlines(
    sched::SchedulerState& scheduler,
    u64 limit,
    auto sample,
    auto review,
    auto service,
    auto wait
)
{
    auto& window = sched::idle_window;
    window.begin();
    const auto head = scheduler.earliest_deadline();
    if (review() || !window.valid() || !idle_before_deadline(head, sample))
    {
        window.end();
        service();
        return true;
    }
    const bool waited = wait(head < limit ? head : limit);
    window.end();
    return waited;
}
} // namespace ok::user::native
