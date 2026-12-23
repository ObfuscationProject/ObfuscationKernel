#pragma once

#include "ok/sched/scheduler.hpp"

namespace ok::user
{
// Copied before recipient callbacks; scheduler compaction cannot revoke it.
struct ProcessSignalSender
{
    sched::ProcessId pid{};
    Credentials credentials{};
    sched::ProcessId group{};
    sched::ProcessId session{}; // SIGCONT may cross credentials within the sender's session.
};

[[nodiscard]] inline ProcessSignalSender process_signal_sender(const sched::ProcessControlBlock& sender)
{
    return {sender.pid(), sender.credentials(), sender.process_group_id(), sender.session_id()};
}

// The boot CPU serializes selection and callbacks. Snapshot only PIDs, never
// borrowed PCB/TCB references. Callbacks re-resolve recipients and own delivery,
// including the signal's job-control effects; every signal number is admitted.
template <u32 MaximumSignal, typename Deliver>
[[nodiscard]] i64 send_process_group_signal(
    sched::SchedulerState& scheduler,
    ProcessSignalSender sender,
    u64 raw_selector,
    u64 raw_signal,
    Deliver&& deliver
)
{
    const auto selector = static_cast<i32>(raw_selector);
    const auto signal = static_cast<i32>(raw_signal);
    if (signal < 0 || signal > static_cast<i32>(MaximumSignal))
    {
        return -22;
    }
    if (selector > 0)
    {
        return -22;
    }
    if (selector == -1)
    {
        return -95;
    }
    // Linux kill_something_info refuses INT_MIN before negating pid_t.
    if (selector == (-2147483647 - 1))
    {
        return -3;
    }
    const auto group = selector == 0 ? sender.group : static_cast<sched::ProcessId>(-static_cast<i64>(selector));
    if (!group)
    {
        return -3;
    }
    // The group is enumerated and signalled under the task table (spec 4.7):
    // a fork publishes its child under it too, so a member forked meanwhile
    // either is signalled here or sees its parent's pending exit and is
    // undone (spec 4.12). Generation takes it only when not held already.
    const bool held = scheduler.task_table_lock().owned_by_current_cpu();
    if (!held)
    {
        scheduler.task_table_lock().lock();
    }

    struct Release
    {
        sched::TaskTableLock* lock;

        ~Release()
        {
            if (lock)
            {
                lock->unlock();
            }
        }
    } release{held ? nullptr : &scheduler.task_table_lock()};

    std::array<sched::ProcessId, sched::max_processes> targets{};
    usize count = 0;
    for (const auto& process : scheduler.processes())
    {
        if (process.process_group_id() == group)
        {
            if (count == targets.size())
            {
                return -12;
            }
            targets[count++] = process.pid();
        }
    }
    i64 result = -3;
    bool accepted = false;
    for (usize index = 0; index < count; ++index)
    {
        const auto delivered = deliver(sender, targets[index], signal);
        accepted |= delivered == 0;
        if (!accepted)
        {
            result = delivered;
        }
    }
    return accepted ? 0 : result;
}
} // namespace ok::user
