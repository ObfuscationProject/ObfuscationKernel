#pragma once
#include "ok/core/types.hpp"

#include <bit>

namespace ok
{
namespace detail
{
template <std::unsigned_integral T>
constexpr i32 lowest_bit_steps(T value)
{
    i32 bit = 0;
    for (i32 step = static_cast<i32>(sizeof(T)) * 4; step; step /= 2)
    {
        if (!(value & static_cast<T>((T{1} << step) - 1)))
        {
            value = static_cast<T>(value >> step);
            bit += step;
        }
    }
    return bit;
}
} // namespace detail

// The number of the lowest set bit of a value that is not zero. RISC-V without
// Zbb has no instruction for it, and std::countr_zero then calls libgcc's
// __ctzdi2, whose medlow table reference does not reach the rv64 kernel's link
// address. scripts/test_lowest_bit.py keeps such calls out of the kernel.
template <std::unsigned_integral T>
constexpr i32 lowest_bit(T value)
{
#if defined(__riscv) && !defined(__riscv_zbb)
    return detail::lowest_bit_steps(value);
#else
    return std::countr_zero(value);
#endif
}
} // namespace ok
