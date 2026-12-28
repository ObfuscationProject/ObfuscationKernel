#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::mips
{

constexpr bool compare_ahead(u32 start, u32 now, u32 period)
{
    return u32{now - start} < period;
}

// Check the CP0 Compare write against the original Count sample.
// The write also clears IP7. Count matches Compare only when it reaches it: a
// virtual CPU that loses the host for longer than the period before the write
// would wait for Count to wrap, 43 s at 100 MHz. Count tells.
inline bool try_arm_compare(u32 start, u32 period, u32& compare)
{
    u32 now;
    compare = start + period;
    asm volatile("mtc0 %0, $11\n\tehb" : : "r"(compare) : "memory");
    asm volatile("mfc0 %0, $9" : "=r"(now));
    return compare_ahead(start, now, period);
}

// User entry and device waits require a live full-length watchdog.
inline u32 arm_compare(u32 period)
{
    u32 compare, start;
    do
    {
        asm volatile("mfc0 %0, $9" : "=r"(start));
    } while (!try_arm_compare(start, period, compare));
    return compare;
}

} // namespace ok::arch::mips
