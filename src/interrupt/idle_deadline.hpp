#pragma once

#include "ok/time/clocksource.hpp"

namespace ok::interrupt
{
struct IdleTimer
{
    u64 hz;
    u64 maximum;
    u32 quantum{1};
    u32 watchdog{static_cast<u32>(maximum)};
    bool narrow{};

    static constexpr IdleTimer generic(u64 frequency)
    {
        return {frequency, ~u64{0}, 1, static_cast<u32>(frequency / 100)};
    }

    static constexpr IdleTimer clint()
    {
        return {10000000, ~u64{0}, 1, 100000};
    }

    static constexpr IdleTimer stable(u64 frequency)
    {
        return {frequency, ~3u, 4, static_cast<u32>(frequency / 100) & ~3u};
    }

    static constexpr IdleTimer malta(u64 frequency)
    {
        return {frequency, 0x7fffffff, 1, 1000000, true};
    }

    static constexpr IdleTimer booke()
    {
        return {400000000, 0x7fffffff, 1, 4000000};
    }
};

struct IdleArm
{
    u64 origin{};
    u64 ticks{};
    bool disarmed{};

    [[nodiscard]] u64 compare() const
    {
        return ticks > ~u64{0} - origin ? 0 : origin + ticks;
    }

    // Bracket each countdown write against the original end.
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
            const auto remaining = static_cast<u32>(ticks - before);
            load((remaining + timer.quantum - 1) / timer.quantum * timer.quantum);
            const u64 after = read() - origin;
            if (after >= ticks)
            {
                return false; // The BookE status clear may have erased the expiry.
            }
            if (after - before <= tolerance)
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

    [[nodiscard]] bool due(u64 now) const
    {
        return target != never && now >= target;
    }

    // Only a narrow clock needs a sample when no software timer is armed.
    u64 ticks(u64 now, IdleTimer timer)
    {
        auto [hz, maximum, quantum, watchdog, narrow] = timer;
        if (target == never && !narrow)
        {
            return 0;
        }
        if (!hz || !quantum || maximum < quantum || due(now))
        {
            return 0;
        }
        if (maximum == never)
        {
            const auto count = time::duration_ticks(target - now, hz);
            return count ? count.value() : 0;
        }
        maximum -= maximum % quantum;
        const u64 interval = maximum * time::nanoseconds_per_second / hz;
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
        return count.value();
    }
};

// A full watchdog remains available before the clock is initialized.
inline IdleArm idle_arm(IdleDeadline* idle, IdleTimer timer, auto sample, auto read)
{
    if (!idle)
    {
        return {read(), timer.watchdog};
    }
    if (idle->target == IdleDeadline::never && !timer.narrow)
    {
        return {.disarmed = true};
    }
    u64 origin{};
    const auto now = sample(origin);
    if (!now || !timer.hz)
    {
        return idle->target == IdleDeadline::never ? IdleArm{read(), timer.watchdog} : IdleArm{};
    }
    return {origin, idle->ticks(now.value(), timer)};
}
} // namespace ok::interrupt
