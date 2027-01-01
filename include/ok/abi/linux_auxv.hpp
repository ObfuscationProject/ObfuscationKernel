#pragma once

#include "ok/abi/linux_user.hpp"

#include <string_view>

namespace ok::abi::linux_user
{
// i386 AT_SYSINFO is the callable entry inside the RX vDSO.
inline constexpr usize i386_sysinfo_offset = 704, i386_sigreturn_offset = 720, i386_rt_sigreturn_offset = 736;

// Only advertise extensions covered by the user register save/restore paths.
// In particular FXSAVE does not preserve AVX, and e500 SPE is not classic FP.
template <Profile P>
struct AuxvProfile
{
    static constexpr std::string_view platform = P == Profile::i386    ? "i686"
                                                 : P == Profile::arm32 ? "v7l"
                                                 : P == Profile::rv32  ? "riscv32"
                                                 : P == Profile::rv64  ? "riscv64"
                                                                       : Codec<P>::profile.name;
    static constexpr u64 hwcap = []() -> u64
    {
        if constexpr (P == Profile::i386 || P == Profile::x86_64)
        {
            return 0x07800001; // FPU, MMX, FXSR, SSE, SSE2
        }
        if constexpr (P == Profile::aarch64)
        {
            return 3; // FP, ASIMD
        }
        if constexpr (P == Profile::arm32)
        {
            return 0x8b044; // Thumb, VFP, NEON, VFPv3, TLS, D32
        }
        if constexpr (P == Profile::rv32 || P == Profile::rv64)
        {
            return 0x112d; // IMACFD
        }
        if constexpr (P == Profile::loongarch64)
        {
            return 8; // FPU
        }
        if constexpr (P == Profile::ppc)
        {
            return 0x80800000; // 32-bit, SPE
        }
        return 0; // No optional MIPS ASEs.
    }();
    static constexpr u64 minimum_stack = P == Profile::aarch64 ? 5120 : P == Profile::loongarch64 ? 4096 : 2048;

    // The exec snapshot holds only the variable prefix. Reproduce this suffix
    // for procfs without trusting the (writable) initial user stack.
    static constexpr std::array<u64, 12> suffix{8, 0, 16, hwcap, 17, 100, 26, 0, 51, minimum_stack, 0, 0};
};
} // namespace ok::abi::linux_user
