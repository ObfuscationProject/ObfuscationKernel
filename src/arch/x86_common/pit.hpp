#pragma once

#include "frequency.hpp"
#include "ok/time/clocksource.hpp"

#include <atomic>

namespace ok::arch::x86
{
struct Pit
{
    static constexpr u32 maximum = 65535;
    static constexpr u64 frequency = pit_hz;

    static void stop(auto write)
    {
        write(0x43, 0x30); // Mode 0 holds OUT low until a count is loaded.
    }

    static void once(auto write, u32 count)
    {
        stop(write);
        write(0x40, static_cast<u8>(count));
        write(0x40, static_cast<u8>(count >> 8));
    }
};

struct Shot
{
    static constexpr u64 never = ~u64{0};
    static constexpr u64 slice = 10'000'000;
    u64 target{never};
    u64 limit{never};

    void earlier(u64 next)
    {
        if (next < target)
        {
            target = next;
        }
    }

    // Only real deadlines and outstanding work need a timer.
    u64 delay(u64 now) const
    {
        if (target == never)
        {
            return limit;
        }
        return target <= now ? 0 : target - now < limit ? target - now : limit;
    }

    static u32 count(u64 ns, u64 hz, u32 maximum)
    {
        if (ns == never)
        {
            return 0;
        }
        const auto ticks = time::duration_ticks(ns, hz);
        return !ticks || ticks.value() >= maximum ? maximum : ticks.value() ? static_cast<u32>(ticks.value()) : 1;
    }

    struct Counts
    {
        u32 local{}, pit{};
    };

    static Counts program(u64 ns, u64 local_hz, bool boot)
    {
        // A later independent edge covers a lost local one. A long wait
        // can need another arm when either timer reaches its count limit.
        const auto backup = local_hz && ns < never - slice ? ns + slice : ns;
        return {local_hz ? count(ns, local_hz, ~u32{0}) : 0, boot ? count(backup, pit_hz, Pit::maximum) : 0};
    }

    // A delayed or duplicated edge can end a halt but cannot expire a wait.
    static u64 late(u64 counter, u64 origin, u64 ticks)
    {
        const auto elapsed = counter - origin;
        return elapsed >= ticks && elapsed <= never / 2 ? elapsed - ticks : 0;
    }
};

// Relative limits run from the first arm, never from a repeated syscall.
struct UserShot
{
    Shot armed{};
    bool live{};

    bool matches(Shot next) const
    {
        return live && armed.target == next.target && armed.limit == next.limit;
    }

    void remember(Shot next)
    {
        armed = next;
        live = true;
    }
};

// CPU 0 looks in only while a secondary needs a timeout. Coalesce short
// user entries under one check and retire it when the owner goes quiet.
class TimerWatch
{
public:
    bool start(u64 now)
    {
        active_.store(true, std::memory_order_seq_cst);
        u64 empty = 0;
        const auto later = now < Shot::never - 2 * Shot::slice ? now + 2 * Shot::slice : Shot::never - 1;
        return check_.compare_exchange_strong(empty, later, std::memory_order_seq_cst);
    }

    void stop()
    {
        active_.store(false, std::memory_order_release);
    }

    u64 review(u64 now, auto kick)
    {
        auto next = check_.load(std::memory_order_acquire);
        if (!next || now < next)
        {
            return next ? next : Shot::never;
        }
        // A concurrent start either sees the clear or is covered by this kick.
        check_.store(0, std::memory_order_seq_cst);
        if (active_.load(std::memory_order_seq_cst))
        {
            kick();
        }
        return Shot::never;
    }

private:
    std::atomic<u64> check_{};
    std::atomic<bool> active_{};
};

inline Rate local_rate(u64 tsc, u64 cycles, u32 ticks, u64 uncertainty)
{
    if (!tsc || !cycles || cycles < tsc / 500 || cycles > tsc / 5 || ticks < 16 || ticks == ~u32{0}
        || tsc > ~u64{0} / ticks || uncertainty > cycles / 100)
    {
        return {};
    }
    const u64 hz = ticks * tsc / cycles;
    if (hz < 1000 || hz > 4'000'000'000)
    {
        return {};
    }
    return {hz, "lapic.16", false, 1 + 1'000'000 / ticks + uncertainty * 1'000'000 / cycles};
}

// A busy host takes the CPU between two reads, which spoils a 2 ms window but
// not one of 32 ms. No attempt starts that could end more than 100 ms after
// the first; without a rate the machine keeps only its boot CPU.
inline Rate calibrate_local(u64 tsc, auto counter, auto start, auto elapsed)
{
    const u64 limit = tsc / 10, longest = tsc / 500 * 16;
    const auto first = counter();
    for (u64 window = tsc / 500, turns = 2'000'000;;)
    {
        const auto before = counter();
        if (!window || before - first + window > limit)
        {
            return {};
        }
        start();
        const auto begin = counter();
        auto end = begin;
        for (u64 n = 0; end - begin < window && n < turns; ++n)
        {
            end = counter();
        }
        const u32 ticks = elapsed();
        const auto after = counter();
        if (const auto rate = local_rate(tsc, end - begin, ticks, (begin - before) + (after - end)); rate.hz)
        {
            return rate;
        }
        if (end - begin < window)
        {
            return {}; // The counter stands still.
        }
        if (window < longest)
        {
            window *= 2;
            turns *= 2;
        }
    }
}
} // namespace ok::arch::x86
