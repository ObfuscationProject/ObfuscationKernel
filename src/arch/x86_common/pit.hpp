#pragma once

#include "ok/arch/execution.hpp"
#include "ok/core/types.hpp"
#include "ok/interrupt/platform.hpp"

#include <optional>

namespace ok::arch::x86
{
// CPU 0 owns channel 0. Its interrupt sees the mode at each admission window.
class Pit
{
public:
    static constexpr u16 divisor = 11932;
    static constexpr u64 frequency = 1193182;

    static void periodic(auto write)
    {
        program(0x34, divisor, write);
        one_shot_ = false;
        periodic_after_ = 0;
    }

    // An edge from an earlier programming still needs EOI, but carries
    // neither a latency sample nor a user quantum.
    static std::optional<u64> late(auto read, auto write, auto clock)
    {
        if (one_shot_)
        {
            // Latch status and count together. OUT stays high past zero,
            // even when the wrapped count is smaller than the initial load.
            write(0x43, 0xc2);
            const auto status = read(0x40);
            const auto remaining = count(read);
            if ((status & 0xc0) != 0x80)
            {
                return {};
            }
            return static_cast<u16>(0u - remaining);
        }
        if (restoring_)
        {
            return {};
        }
        if (periodic_after_)
        {
            const auto now = clock();
            if (now && now.value() < periodic_after_)
            {
                return {};
            }
            periodic_after_ = 0;
        }
        write(0x43, 0x00);
        const auto remaining = count(read);
        return remaining && remaining <= divisor ? divisor - remaining : 0;
    }

    static void tick(auto read, auto write, auto clock, execution::Trap* user)
    {
        if (const auto delay = late(read, write, clock))
        {
            const auto wake = user ? interrupt::TimerWake::user : interrupt::TimerWake::idle;
            interrupt::record_timer_latency(wake, *delay, frequency);
            ok_interrupt_tick();
        }
        else
        {
            if (user)
            {
                user->kind = execution::TrapKind::interrupt;
            }
            ok_interrupt_wake();
        }
    }

    static bool wait(auto& idle, auto clock, auto read, auto write, auto admit, auto halt, auto drain)
    {
        write(0x43, 0x00);
        const auto remaining = count(read);
        // Charge the latch and both port reads to the absolute wait.
        const auto start = clock();
        const auto ticks = start ? idle.ticks(start.value(), frequency, divisor) : 0;
        if (!ticks)
        {
            return false;
        }
        const bool borrow = ticks < divisor && (!remaining || ticks < remaining);
        bool live = true;
        if (borrow)
        {
            one_shot_ = true;
            program(0x30, static_cast<u16>(ticks), write);
            const auto end = clock();
            live = end && end.value() - start.value() <= 10000;
        }
        const bool sleep = live && admit();
        if (sleep)
        {
            halt();
        }
        if (borrow)
        {
            // Admit a latched IRQ0 under its old mode, then any edge raised
            // by restoration. A controller can still have an edge in flight.
            drain();
            restoring_ = true;
            const auto restored = clock();
            periodic(write);
            if (restored)
            {
                constexpr u64 period = u64{divisor} * 1000000000 / frequency;
                periodic_after_ = restored.value() > ~u64{0} - period ? ~u64{0} : restored.value() + period;
            }
            drain();
            restoring_ = false;
        }
        return sleep;
    }

private:
    static u16 count(auto read)
    {
        const u16 low = read(0x40);
        return static_cast<u16>(low | (u16{read(0x40)} << 8));
    }

    static void program(u8 mode, u16 ticks, auto write)
    {
        write(0x43, mode);
        write(0x40, static_cast<u8>(ticks));
        write(0x40, static_cast<u8>(ticks >> 8));
    }

    static inline constinit bool one_shot_{}, restoring_{};
    static inline constinit u64 periodic_after_{};
};
} // namespace ok::arch::x86
