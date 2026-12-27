#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::x86
{
// Channel 0 belongs to CPU 0. Its interrupt runs with the same state visible
// through the interrupt window, before periodic service is restored.
class Pit
{
public:
    static constexpr u16 divisor = 11932;
    static constexpr u64 frequency = 1193182;

    static void periodic(auto write)
    {
        program(0x34, divisor, write);
        one_shot_ = 0;
    }

    static u16 count(auto read, auto write)
    {
        write(0x43, 0x00);
        const u16 low = read(0x40);
        return static_cast<u16>(low | (u16{read(0x40)} << 8));
    }

    static u64 late(auto read, auto write)
    {
        const auto remaining = count(read, write);
        if (one_shot_)
        {
            // Mode 0 continues down through zero. A pending periodic edge
            // can arrive before the new count runs out.
            return remaining > one_shot_ ? 65536u - remaining : 0;
        }
        return remaining && remaining <= divisor ? divisor - remaining : 0;
    }

    static bool wait(u32 ticks, auto read, auto write, auto admit, auto halt)
    {
        if (!ticks)
        {
            return false;
        }
        bool borrowed = false;
        if (ticks < divisor)
        {
            // Leave an earlier periodic edge and the controller routing alone.
            const auto remaining = count(read, write);
            if (!remaining || ticks < remaining)
            {
                one_shot_ = static_cast<u16>(ticks);
                program(0x30, one_shot_, write);
                borrowed = true;
            }
        }
        const bool sleep = admit();
        if (sleep)
        {
            halt();
        }
        if (borrowed)
        {
            // A device, an IPI or a failed final check can beat the one-shot.
            periodic(write);
        }
        return sleep;
    }

private:
    static void program(u8 mode, u16 ticks, auto write)
    {
        write(0x43, mode);
        write(0x40, static_cast<u8>(ticks));
        write(0x40, static_cast<u8>(ticks >> 8));
    }

    static inline constinit u16 one_shot_{};
};
} // namespace ok::arch::x86
