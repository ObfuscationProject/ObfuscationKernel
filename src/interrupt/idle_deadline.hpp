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

struct IdleArm
{
    u64 origin{};
    u32 ticks{};
    bool maintenance{};

    [[nodiscard]] u64 compare() const
    {
        return ticks > ~u64{0} - origin ? 0 : origin + ticks;
    }

    // Bracket each write. A live watchdog suffices only without a software deadline.
    bool countdown(IdleTimer timer, auto read, auto load) const
    {
        const auto tolerance = timer.hz / 100000; // 10 us plus hardware rounding.
        for (unsigned attempt = 0; attempt < 3; ++attempt)
        {
            const u64 before = read() - origin;
            if (before >= ticks)
            {
                return false;
            }
            const auto remaining = ticks - static_cast<u32>(before);
            load((remaining + timer.quantum - 1) / timer.quantum * timer.quantum);
            const u64 after = read() - origin;
            if (after >= ticks)
            {
                return false; // The BookE status clear may have erased the expiry.
            }
            if (maintenance || after - before <= tolerance)
            {
                return true;
            }
        }
        return false;
    }
};

struct IdleDeadline
{
    static constexpr u64 never = ~u64{0};
    u64 target{never};
    bool maintenance{target == never}; // Survives the cap across spurious wakes.

    [[nodiscard]] bool due(u64 now) const
    {
        return target != never && now >= target;
    }

    // Keep the maintenance limit across spurious wakes. The supported
    // counters fit a 32-bit interval, including the Malta Count wrap.
    u32 ticks(u64 now, IdleTimer timer)
    {
        auto [hz, maximum, quantum] = timer;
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
        return static_cast<u32>(count.value());
    }
};

// A full watchdog remains available before the clock is initialized.
inline IdleArm idle_arm(IdleDeadline* idle, IdleTimer timer, auto sample, auto read)
{
    if (!idle)
    {
        return {read(), timer.maximum};
    }
    u64 origin{};
    const auto now = sample(origin);
    if (!now || !timer.hz)
    {
        return idle->target == IdleDeadline::never ? IdleArm{read(), timer.maximum, true} : IdleArm{};
    }
    return {origin, idle->ticks(now.value(), timer), idle->maintenance};
}
} // namespace ok::interrupt
