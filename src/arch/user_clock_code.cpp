// Only these leaf functions enter the RX user image. No kernel references,
// literal tables, TLS or external helpers may survive in this section.
#include "user_clock.hpp"

namespace ok::arch::vclock
{
#if defined(__mips__)
constexpr bool narrow = true;
#else
constexpr bool narrow = false;
#endif

struct UserCounter
{
    [[gnu::always_inline]] u64 operator()() const
    {
#if defined(__x86_64__) || defined(__i386__)
        u32 low, high;
        asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
        return (u64{high} << 32) | low;
#elif defined(__aarch64__)
        u64 value;
        asm volatile("isb; mrs %0, cntvct_el0; isb" : "=r"(value) : : "memory");
        return value;
#elif defined(__arm__)
        u32 low, high;
        asm volatile("isb; mrrc p15, 1, %0, %1, c14; isb" : "=r"(low), "=r"(high) : : "memory");
        return (u64{high} << 32) | low;
#elif defined(__riscv) && __riscv_xlen == 64
        u64 value;
        asm volatile("fence iorw, iorw; rdtime %0; fence iorw, iorw" : "=r"(value) : : "memory");
        return value;
#elif defined(__riscv)
        u32 low, high, check;
        do
        {
            asm volatile("fence iorw, iorw; rdtimeh %0; rdtime %1; rdtimeh %2; fence iorw, iorw"
                         : "=r"(high), "=r"(low), "=r"(check)
                         :
                         : "memory");
        } while (high != check);
        return (u64{high} << 32) | low;
#elif defined(__loongarch64)
        u64 value;
        asm volatile("dbar 0; rdtime.d %0, $zero; dbar 0" : "=r"(value) : : "memory");
        return value;
#elif defined(__mips__)
        u32 value;
        asm volatile("sync; rdhwr %0, $2; sync" : "=r"(value) : : "memory");
        return value;
#elif defined(__powerpc__) || defined(__PPC__)
        u32 low, high, check;
        do
        {
            asm volatile("isync; mfspr %0, 269; mfspr %1, 268; mfspr %2, 269; isync"
                         : "=r"(high), "=r"(low), "=r"(check)
                         :
                         : "memory");
        } while (high != check);
        return (u64{high} << 32) | low;
#endif
    }
};

#define CLOCK_TEXT                                                                                                     \
    __attribute__((                                                                                                    \
        section(".text.ok_user_clock"),                                                                                \
        used,                                                                                                          \
        no_reorder,                                                                                                    \
        noipa,                                                                                                         \
        optimize("no-reorder-blocks-and-partition")                                                                    \
    ))

extern "C" CLOCK_TEXT int ok_clock64(unsigned id, u64* result)
{
    return read<narrow>(*reinterpret_cast<const Data*>(data_address), id, result, UserCounter{});
}

#if __SIZEOF_POINTER__ == 4
extern "C" CLOCK_TEXT int ok_clock32(unsigned id, u32* result)
{
    return read<narrow>(*reinterpret_cast<const Data*>(data_address), id, result, UserCounter{});
}
#endif

extern "C" CLOCK_TEXT void ok_clock_end()
{
}
} // namespace ok::arch::vclock
