#include "../../src/arch/second_reference.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using ok::u32;
using ok::u64;
using ok::u8;
using ok::arch::detail::SecondReference;

namespace
{

constexpr u64 ticks_per_second = 160'000'000;
constexpr u64 flag_ticks = ticks_per_second * 244 / 1'000'000;
constexpr u64 poll_ticks = 400; // 2.5 us

// The chip and the counter on one time line. A stall takes the CPU away for
// `length` ticks as soon as `at` is reached.
struct Machine
{
    struct Stall
    {
        u64 at, length;
    };

    u64 now;
    std::vector<Stall> stalls{};
    u64 seconds_offset = 0;
    bool dead = false;

    void spend()
    {
        now += poll_ticks;
        for (auto& stall : stalls)
        {
            if (stall.length != 0 && now >= stall.at)
            {
                now += stall.length;
                stall.length = 0;
            }
        }
    }

    u32 count()
    {
        return static_cast<u32>(now);
    }

    bool updating()
    {
        spend();
        return !dead && now % ticks_per_second >= ticks_per_second - flag_ticks;
    }

    u8 second()
    {
        spend();
        return static_cast<u8>((now / ticks_per_second + seconds_offset) % 60);
    }
};

u32 measure(Machine machine)
{
    return SecondReference<Machine>{machine}.frequency();
}

// Parts per million away from the truth.
u64 error(u32 frequency)
{
    const u64 difference = frequency > ticks_per_second ? frequency - ticks_per_second : ticks_per_second - frequency;
    return difference * 1'000'000 / ticks_per_second;
}

constexpr u64 at(double seconds)
{
    return static_cast<u64>(seconds * ticks_per_second);
}

} // namespace

int main()
{
    // Undisturbed, from any phase, over the minute and the counter's wrap.
    for (u64 phase = 0; phase < 40; ++phase)
    {
        assert(error(measure({.now = at(phase / 40.0)})) <= 10);
        assert(error(measure({.now = at(phase / 40.0), .seconds_offset = 58})) <= 10);
        assert(error(measure({.now = at(26.2 + phase / 40.0)})) <= 10); // 2^32 ticks are 26.8 s.
    }

    // One missed flag made two seconds pass for one, two made three.
    assert(error(measure({.now = at(0.5), .stalls = {{at(1.9), at(0.3)}}})) <= 10);
    assert(error(measure({.now = at(0.5), .stalls = {{at(1.9), at(1.3)}}})) <= 10);

    // Taken away between a flag and its seconds: they belong to a later one.
    for (u64 step = 0; step < 40; ++step)
    {
        const double delay = 0.05 * static_cast<double>(step);
        assert(error(measure({.now = at(0.5), .stalls = {{at(1) - flag_ticks + 2 * poll_ticks, at(delay)}}})) <= 10);
        assert(error(measure({.now = at(0.5), .stalls = {{at(2) - flag_ticks + 2 * poll_ticks, at(delay)}}})) <= 10);
    }

    // A CPU that is taken away all the time, 3 of every 10 ms.
    Machine busy{.now = at(0.5)};
    for (u64 slice = 0; slice < 2000; ++slice)
    {
        busy.stalls.push_back({at(0.5 + static_cast<double>(slice) * 0.01), at(0.003)});
    }
    const u32 rough = measure(busy);
    assert(rough != 0 && error(rough) <= 1'000'000 / 64);

    // Every other flag missed.
    Machine blind{.now = at(0.5)};
    for (u64 second = 2; second < 80; second += 2)
    {
        blind.stalls.push_back({at(static_cast<double>(second) - 0.01), at(0.02)});
    }
    assert(error(measure(blind)) <= 10);

    // A chip that stands still gives no answer.
    assert(measure({.now = at(0.5), .dead = true}) == 0);
    std::puts("second reference: PASS");
}
