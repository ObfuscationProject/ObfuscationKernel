#pragma once

#include "ok/arch/clock.hpp"
#include "ok/sched/task_table.hpp"

namespace ok::smp
{
// One writer per CPU. Reuse the scheduler's split-word seqcount on 32-bit CPUs.
class CpuInterval
{
public:
    void mark(bool entering, u64 now)
    {
        const auto sample = times_.read();
        times_.write({entering ? now : 0, elapsed(sample, now)});
    }

    void mark_now(bool entering)
    {
        const auto now = arch::monotonic_nanoseconds();
        mark(entering, now ? now.value() : 0);
    }

    [[nodiscard]] u64 total(u64 now) const
    {
        return elapsed(times_.read(), now);
    }

private:
    static u64 elapsed(sched::CpuTimes::Sample sample, u64 now)
    {
        return sample.busy_ns + (sample.since_ns && now > sample.since_ns ? now - sample.since_ns : 0);
    }

    sched::CpuTimes times_{};
};

struct CpuTime
{
    CpuInterval user, idle, online;

    void begin_idle_wait()
    {
        idle.mark_now(true);
        waiting_.store(true, std::memory_order_release);
    }

    // Some waits handle the interrupt before returning to their caller.
    void end_idle_wait()
    {
        if (waiting_.load(std::memory_order_acquire))
        {
            waiting_.store(false, std::memory_order_relaxed);
            idle.mark_now(false);
        }
    }

private:
    std::atomic<bool> waiting_{};
};

inline constinit std::array<CpuTime, max_cpus> cpu_time{};
} // namespace ok::smp
