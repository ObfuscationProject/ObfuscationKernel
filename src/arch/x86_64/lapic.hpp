#pragma once

#include "ok/arch/direct.hpp"
#include "ok/core/types.hpp"

// The xAPIC register page. boot.S maps its 2 MiB uncached in the device
// window, and user spaces inherit that supervisor mapping, so the trap path
// acknowledges on any translation. Local timers also work with an 8259
// routing external interrupts through LINT0.
namespace ok::arch::x86::lapic
{

inline constexpr uptr base = 0xfee00000;
inline constexpr u32 timer_vector = 0xef;
inline constexpr u32 ipi_vector = 0xf0;
inline constexpr u32 spurious_vector = 0xff;

enum Register : u32
{
    id = 0x20,
    task_priority = 0x80,
    eoi = 0xb0,
    request_32_63 = 0x210, // IRR bits for vectors 32..63.
    request_64_95 = 0x220,
    spurious = 0xf0,
    icr_low = 0x300,
    icr_high = 0x310,
    lvt_timer = 0x320,
    lvt_lint0 = 0x350,
    lvt_lint1 = 0x360,
    lvt_error = 0x370,
    timer_initial = 0x380,
    timer_current = 0x390,
    timer_divide = 0x3e0,
};

inline constexpr u32 lvt_masked = 1u << 16;
inline constexpr u32 delivery_extint = 0x700;
inline constexpr u32 delivery_nmi = 0x400;
inline constexpr u32 software_enable = 0x100;
inline constexpr u32 delivery_pending = 1u << 12;

inline volatile u32& reg(Register offset) noexcept
{
    return *reinterpret_cast<volatile u32*>(pc_device_offset + base + offset);
}

// Not for spurious interrupts, which set no in-service bit.
inline void end_of_interrupt() noexcept
{
    reg(eoi) = 0;
}

} // namespace ok::arch::x86::lapic
