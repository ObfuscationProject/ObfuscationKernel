#pragma once

#include "ok/time/clocksource.hpp"

namespace ok::interrupt
{
struct IdleTimer
{
    u64 hz;
    u32 maximum;
    u32 quantum{1};

    static constexpr IdleTimer generic(u64 frequency)
    {
        return {frequency, static_cast<u32>(frequency / 100)};
    }

    static constexpr IdleTimer clint()
    {
        return {10000000, 100000};
    }

    static constexpr IdleTimer stable(u64 frequency)
    {
        return {frequency, static_cast<u32>(frequency / 100) & ~3u, 4};
    }

    static constexpr IdleTimer malta(u64 frequency)
    {
        return {frequency, 1000000};
    }

    static constexpr IdleTimer booke()
    {
        return {400000000, 4000000};
    }
};

struct IdleDeadline
{
    static constexpr u64 never = ~u64{0};
    u64 target{never};

    [[nodiscard]] bool due(u64 now) const
    {
        return target != never && now >= target;
    }

    u32 ticks(u64 now, IdleTimer timer)
    {
        return ticks(now, timer.hz, timer.maximum, timer.quantum);
    }

    // Keep the maintenance limit across spurious wakes. The supported
    // counters fit a 32-bit interval, including the Malta Count wrap.
    u32 ticks(u64 now, u64 hz, u32 maximum, u32 quantum = 1)
    {
        if (!hz || !quantum || maximum < quantum || due(now))
        {
            return 0;
        }
        maximum -= maximum % quantum;
        const u64 interval = u64{maximum} * time::nanoseconds_per_second / hz;
        if (interval < never - now && now + interval < target)
        {
            target = now + interval;
            return maximum;
        }
        if (target == never)
        {
            return maximum;
        }
        const auto count = time::duration_ticks(target - now, hz);
        if (!count || count.value() >= maximum)
        {
            return maximum;
        }
        const auto rounded = (count.value() + quantum - 1) / quantum * quantum;
        return static_cast<u32>(rounded);
    }
};
} // namespace ok::interrupt
