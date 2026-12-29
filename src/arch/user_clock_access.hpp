#pragma once

#include "clock_counter.hpp"
#include "ok/arch/clock.hpp"
#include "ok/smp/bringup.hpp"

#if defined(__x86_64__) || defined(__i386__)
#include "x86_common/frequency.hpp"
#endif

namespace ok::arch::vclock
{
inline bool enable_counter()
{
    if (!clock_frequency() || (sizeof(uptr) == 4 && clock_frequency() > 0xffffffffu))
    {
        return false;
    }
#if defined(__x86_64__) || defined(__i386__)
    // Even adjusted APs can trail the shared floor. Hotplug only restarts
    // CPUs in started_mask, so an admitted UP image stays single-CPU.
    uptr cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    return x86::user_tsc(x86::cpuid, ok::smp::started_mask(), cr4);
#elif defined(__aarch64__)
    u64 control;
    asm volatile("mrs %0, cntkctl_el1" : "=r"(control));
    control |= 2;
    asm volatile("msr cntkctl_el1, %0; isb; mrs %0, cntkctl_el1" : "+r"(control) : : "memory");
    return control & 2;
#elif defined(__arm__)
    // The retained board boots with zero virtual offset. Verify the two
    // counters overlap before using the physical epoch in virtual reads.
    u32 control, low, high;
    asm volatile("mrc p15, 0, %0, c14, c1, 0" : "=r"(control));
    control |= 2;
    asm volatile("mcr p15, 0, %0, c14, c1, 0; isb; mrc p15, 0, %0, c14, c1, 0" : "+r"(control) : : "memory");
    const auto before = detail::read_clock_counter();
    asm volatile("isb; mrrc p15, 1, %0, %1, c14" : "=r"(low), "=r"(high) : : "memory");
    return (control & 2) && ((u64{high} << 32) | low) - before <= detail::read_clock_counter() - before;
#elif defined(__mips__)
    // The Malta r2 profiles expose Count through hardware register 2.
    u32 control;
    asm volatile("mfc0 %0, $7" : "=r"(control));
    control |= 4;
    asm volatile("mtc0 %0, $7; ehb; mfc0 %0, $7" : "+r"(control) : : "memory");
    if (!(control & 4))
    {
        return false;
    }
    const auto before = static_cast<u32>(detail::read_clock_counter());
    u32 user;
    asm volatile("rdhwr %0, $2" : "=r"(user) : : "memory");
    return user - before <= static_cast<u32>(detail::read_clock_counter()) - before;
#else
    // RISC-V entry sets both counteren.TIME bits. BookE TB and LoongArch
    // stable-counter reads are user instructions on the retained boards.
    return true;
#endif
}
} // namespace ok::arch::vclock
