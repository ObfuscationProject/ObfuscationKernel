#pragma once
#include "ok/abi/linux_user.hpp"
#include "ok/arch/execution.hpp"
#include "ok/sched/pending_signals.hpp"
#include "ok/user/job_control_signals.hpp"

namespace ok::user::native
{
// Classify synchronous traps before attempting demand paging. Some backends
// report alignment and debug exceptions through the data/instruction abort.
template <abi::linux_user::Profile P>
constexpr sched::PendingSignalInfo linux_fault(
    const arch::execution::Trap& trap,
    const arch::execution::UserFrame& frame,
    u32 instruction = 0
)
{
    using Profile = abi::linux_user::Profile;
    constexpr auto bus = job::translate(job::generic, job::linux_numbering<P>, 7);
    const auto pc = frame.pc;
    const auto address = trap.fault_address;
    const auto vector = trap.vector;
    const auto syndrome = trap.error_code;
    const auto info = [](u32 signal, i32 code, u64 addr)
    { return sched::PendingSignalInfo{.signal = signal, .code = code, .value = addr}; };
    const auto fp = [&](usize start, usize n)
    {
        u32 result = 0;
        for (usize i = 0; i < n; ++i)
        {
            const usize offset = abi::linux_user::Codec<P>::profile.big_endian ? i : n - 1 - i;
            result = (result << 8) | frame.fp_state[start + offset];
        }
        return result;
    };
    // From low to high, inexact, underflow, overflow, divide by zero, invalid.
    const auto ieee = [&](u32 flags)
    {
        return info(8, flags & 16 ? 7 : flags & 8 ? 3 : flags & 4 ? 4 : flags & 2 ? 5 : flags & 1 ? 6 : 14, pc);
    };
    if constexpr (P == Profile::i386 || P == Profile::x86_64)
    {
        if (vector == 0)
        {
            return info(8, 1, pc);
        }
        if (vector == 1)
        {
            return info(5, 2, pc);
        }
        // INT3 saves the following IP and Linux reports SI_KERNEL.
        if (vector == 3)
        {
            return info(5, 128, 0);
        }
        if (vector == 6)
        {
            return info(4, 2, pc);
        }
        if (vector == 17)
        {
            return info(bus, 1, 0);
        }
        if (vector == 16 || vector == 19)
        {
            const u32 mxcsr = fp(24, 4);
            const u32 flags = vector == 16 ? fp(2, 2) & ~fp(0, 2) : mxcsr & ~(mxcsr >> 7);
            return info(8, flags & 1 ? 7 : flags & 4 ? 3 : flags & 8 ? 4 : flags & 18 ? 5 : flags & 32 ? 6 : 14, pc);
        }
    }
    if constexpr (P == Profile::arm32)
    {
        const auto status = (syndrome & 15) | ((syndrome >> 6) & 16);
        if (vector == 4 && status == 1)
        {
            return info(bus, 1, address);
        }
        if (vector == 3 && status == 2)
        {
            return info(5, 1, pc);
        }
        if (vector == 1)
        {
            const auto fpscr = fp(256, 4);
            const auto flags = fpscr & (fpscr >> 8) & 31;
            if (flags)
            {
                return info(8, flags & 1 ? 7 : flags & 2 ? 3 : flags & 4 ? 4 : flags & 8 ? 5 : 6, pc);
            }
            return info(4, 1, pc);
        }
    }
    if constexpr (P == Profile::aarch64)
    {
        if (vector == 0x24 && (syndrome & 63) == 0x21)
        {
            return info(bus, 1, address);
        }
        if (vector == 0x22 || vector == 0x26)
        {
            return info(bus, 1, pc);
        }
        if (vector == 0x3c || vector == 0x38)
        {
            return info(5, 1, pc);
        }
        if (vector == 0x32)
        {
            return info(5, 2, pc);
        }
        if (vector == 0x30 || vector == 0x34)
        {
            return info(5, 4, vector == 0x34 ? address : pc);
        }
        if (vector == 0x2c || vector == 0x28)
        {
            return info(
                8,
                syndrome & 1    ? 7
                : syndrome & 2  ? 3
                : syndrome & 4  ? 4
                : syndrome & 8  ? 5
                : syndrome & 16 ? 6
                                : 14,
                pc
            );
        }
        if (vector == 0 || vector == 0xe || vector == 0x18)
        {
            return info(4, 1, pc);
        }
    }
    if constexpr (P == Profile::rv64 || P == Profile::rv32)
    {
        if (vector == 0 || vector == 4 || vector == 6)
        {
            return info(bus, 1, address);
        }
        if (vector == 2)
        {
            return info(4, 1, pc);
        }
        if (vector == 3)
        {
            return info(5, 1, pc);
        }
    }
    if constexpr (P == Profile::loongarch64)
    {
        if (vector == 9)
        {
            return info(bus, 1, address);
        }
        if (vector == 12)
        {
            const auto code = instruction & 0x7fff;
            if (code == 6 || code == 7)
            {
                return info(8, code == 7 ? 1 : 2, pc);
            }
            return info(5, 1, pc);
        }
        if (vector == 13 || vector == 14)
        {
            return info(4, vector == 14 ? 5 : 1, pc);
        }
        if (vector == 18)
        {
            return ieee(fp(256, 4) >> 24);
        }
    }
    if constexpr (P == Profile::mips || P == Profile::mips64)
    {
        if (vector == 4 || vector == 5)
        {
            return info(bus, 1, address);
        }
        if (vector == 9 || vector == 13)
        {
            // MIPS assemblers encode the break code in either half of the field.
            auto code = vector == 9 ? (instruction >> 6) & 0xfffff : (instruction >> 6) & 0x3ff;
            if (code >= 1024)
            {
                code >>= 10;
            }
            if (code == 6 || code == 7)
            {
                return info(8, code == 7 ? 1 : 2, pc);
            }
            return info(5, 1, pc);
        }
        if (vector == 10 || vector == 11)
        {
            return info(4, 1, pc);
        }
        if (vector == 12)
        {
            return info(8, 2, pc);
        }
        if (vector == 15)
        {
            return ieee(fp(256, 4) >> 12);
        }
    }
    if constexpr (P == Profile::ppc)
    {
        if (vector == 5)
        {
            return info(bus, 1, address);
        }
        if (vector == 6)
        {
            if (syndrome & 0x02000000)
            {
                return info(5, 1, pc);
            }
            return info(4, syndrome & 0x04000000 ? 5 : 1, pc);
        }
        if (vector == 16)
        {
            return info(4, 2, pc);
        }
        if (vector == 17 || vector == 18)
        {
            const auto spe = fp(264, 4);
            return info(8, spe & 0x100000 ? 7 : spe & 0x80000 ? 3 : spe & 0x20000 ? 4 : spe & 0x40000 ? 5 : 6, pc);
        }
    }
    return {};
}
} // namespace ok::user::native
