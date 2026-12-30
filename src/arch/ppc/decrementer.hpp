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

constexpr bool decrementer_live(u64 start, u64 now, u32 count)
{
    return now - start < count;
}

// TCR.DIE; no automatic reload. Write it before the count: QEMU lowers the
// interrupt for a control or status write that it judged before the count ran
// out, and only what is written before the timebase is read again is checked.
inline void enable_decrementer()
{
    asm volatile("mtspr 340, %0\n\tisync" : : "r"(u32{0x04000000}) : "memory");
}

// The one-shot decrementer counts at the timebase rate.
// TSR[DIS] is cleared after the count is
// written, so an older count that ran out first does not end the new one
// early. A virtual CPU can lose the host for longer than the count between the
// two writes: the clear would then take this count's only expiry with it, and
// a loop in user mode would never be interrupted again. The timebase tells.
inline void load_decrementer(u32 count)
{
    asm volatile("mtspr 22, %0" : : "r"(count) : "memory");
    asm volatile("mtspr 336, %0\n\tisync" : : "r"(u32{0x08000000}) : "memory");
}

inline bool try_arm_decrementer(u32 count, u64& deadline)
{
    const u64 start = timebase();
    deadline = start + count;
    load_decrementer(count);
    return decrementer_live(start, timebase(), count);
}

// User entry and device waits require a live full-length watchdog.
inline u64 arm_decrementer(u32 count)
{
    u64 deadline;
    while (!try_arm_decrementer(count, deadline))
    {
    }
    return deadline;
}

} // namespace ok::arch::ppc
