#pragma once

#include "ok/interrupt/platform.hpp"

namespace ok::arch::x86
{
// Channel 0 stays periodic across idle and user entry.
struct Pit
{
    static constexpr u16 divisor = 11932;
    static constexpr u64 frequency = 1193182;

    static void periodic(auto write)
    {
        write(0x43, 0x34);
        write(0x40, static_cast<u8>(divisor));
        write(0x40, static_cast<u8>(divisor >> 8));
    }

    static void tick(auto read, auto write, interrupt::TimerWake wake)
    {
        write(0x43, 0x00);
        const u16 low = read(0x40);
        const auto remaining = static_cast<u16>(low | (u16{read(0x40)} << 8));
        const auto late = remaining && remaining <= divisor ? divisor - remaining : 0;
        interrupt::record_timer_latency(wake, late, frequency);
        ok_interrupt_tick();
    }
};
} // namespace ok::arch::x86
