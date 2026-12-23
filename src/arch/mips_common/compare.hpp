#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::mips
{

// Arms the CP0 timer `period` counts from now and returns the Compare value;
// the write also clears IP7. Count matches Compare only when it reaches it: a
// virtual CPU that loses the host for longer than the period before the write
// would wait for Count to wrap, 43 s at 100 MHz. Count tells.
inline u32 arm_compare(u32 period)
{
    for (;;)
    {
        u32 start, now;
        asm volatile("mfc0 %0, $9" : "=r"(start));
        const u32 compare = start + period;
        asm volatile("mtc0 %0, $11\n\tehb" : : "r"(compare) : "memory");
        asm volatile("mfc0 %0, $9" : "=r"(now));
        if (u32{now - start} < period)
        {
            return compare;
        }
    }
}

} // namespace ok::arch::mips
