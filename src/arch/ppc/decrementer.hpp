#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::ppc
{

inline u64 timebase()
{
    u32 high, low, checked;
    do
    {
        asm volatile("mfspr %0, 269; mfspr %1, 268; mfspr %2, 269" : "=r"(high), "=r"(low), "=r"(checked));
    } while (high != checked);
    return (u64{high} << 32) | low;
}

// Arms the one-shot decrementer (it counts at the timebase rate) and returns
// the timebase value it runs out at. TSR[DIS] is cleared after the count is
// written, so an older count that ran out first does not end the new one
// early. A virtual CPU can lose the host for longer than the count between the
// two writes: the clear would then take this count's only expiry with it, and
// a loop in user mode would never be interrupted again. The timebase tells.
inline u64 arm_decrementer(u32 count)
{
    for (;;)
    {
        const u64 deadline = timebase() + count;
        asm volatile("mtspr 22, %0" : : "r"(count) : "memory");
        asm volatile("mtspr 336, %0\n\tisync" : : "r"(u32{0x08000000}) : "memory");
        if (timebase() < deadline)
        {
            return deadline;
        }
    }
}

} // namespace ok::arch::ppc
