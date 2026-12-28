// The lowest set bit (ok/core/lowest_bit.hpp): the instruction and the steps
// that replace it on RISC-V without Zbb agree for every bit and width.
#include "ok/core/lowest_bit.hpp"

#include <cstdio>
#include <cstdlib>

using namespace ok;

template <class T>
void every_bit()
{
    for (i32 bit = 0; bit < static_cast<i32>(sizeof(T) * 8); ++bit)
    {
        const T lowest = static_cast<T>(T{1} << bit);
        const T above = static_cast<T>(static_cast<T>(~T{0}) << bit);
        for (const T value : {lowest, above, static_cast<T>(lowest | (T{1} << (sizeof(T) * 8 - 1)))})
        {
            if (lowest_bit(value) != bit || detail::lowest_bit_steps(value) != bit)
            {
                std::fprintf(stderr, "bit %d of a %zu-byte value\n", bit, sizeof(T));
                std::abort();
            }
        }
    }
}

int main()
{
    static_assert(lowest_bit(u32{8}) == 3 && detail::lowest_bit_steps(u64{1} << 40) == 40);
    every_bit<u8>();
    every_bit<u16>();
    every_bit<u32>();
    every_bit<u64>();
    std::puts("PASS lowest set bit: every bit of every width, by instruction and by steps");
}
