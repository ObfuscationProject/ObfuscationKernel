// Only these leaf functions enter the RX user image. No kernel references,
// literal tables, TLS or external helpers may survive in this section.
#include "ok/abi/linux_native.hpp"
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

// This text is copied into userspace. Keep even the slow path self-contained.
template <typename Word>
[[gnu::always_inline]] inline int clock_syscall(unsigned id, Word* result)
{
    namespace lu = abi::linux_user;
    constexpr auto profile = lu::configured_native_profile();
    constexpr auto operation = sizeof(Word) == 4   ? lu::Operation::clock_gettime32
                               : sizeof(uptr) == 4 ? lu::Operation::clock_gettime64
                                                   : lu::Operation::clock_gettime;
    constexpr auto number = *lu::Codec<profile>::syscall_number(operation);
#if defined(__x86_64__)
    long value;
    asm volatile("syscall" : "=a"(value) : "a"(number), "D"(id), "S"(result) : "rcx", "r11", "memory", "cc");
#elif defined(__i386__)
    long value;
    asm volatile("int $0x80" : "=a"(value) : "a"(number), "b"(id), "c"(result) : "memory", "cc");
#elif defined(__aarch64__)
    register long value asm("x0") = id;
    register Word* output asm("x1") = result;
    register long nr asm("x8") = number;
    asm volatile("svc #0" : "+r"(value) : "r"(output), "r"(nr) : "memory", "cc");
#elif defined(__arm__)
    register long value asm("r0") = id;
    register Word* output asm("r1") = result;
    register long nr asm("r7") = number;
    asm volatile("svc #0" : "+r"(value) : "r"(output), "r"(nr) : "memory", "cc");
#elif defined(__riscv) || defined(__loongarch64)
    register long value asm("a0") = id;
    register Word* output asm("a1") = result;
    register long nr asm("a7") = number;
#if defined(__riscv)
    asm volatile("ecall" : "+r"(value) : "r"(output), "r"(nr) : "memory");
#else
    asm volatile("syscall 0" : "+r"(value) : "r"(output), "r"(nr) : "memory");
#endif
#elif defined(__mips__)
    register long value asm("$2") = number;
    register long clock asm("$4") = static_cast<int>(id);
    register Word* output asm("$5") = result;
    register long failed asm("$7");
    asm volatile("syscall" : "+r"(value), "=r"(failed) : "r"(clock), "r"(output) : "memory");
    if (failed)
    {
        return -value;
    }
#elif defined(__powerpc__) || defined(__PPC__)
    register long nr asm("r0") = number;
    register long value asm("r3") = id;
    register Word* output asm("r4") = result;
    asm volatile("sc; bns 1f; neg %0,%0; 1:" : "+r"(value) : "r"(output), "r"(nr) : "memory", "cr0", "ctr");
#endif
    return static_cast<int>(value);
}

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
    return read<narrow>(*reinterpret_cast<const Data*>(data_address), id, result, UserCounter{})
               ? clock_syscall(id, result)
               : 0;
}

#if __SIZEOF_POINTER__ == 4 && !defined(OK_ARCH_TARGET_RV32)
extern "C" CLOCK_TEXT int ok_clock32(unsigned id, u32* result)
{
    return read<narrow>(*reinterpret_cast<const Data*>(data_address), id, result, UserCounter{})
               ? clock_syscall(id, result)
               : 0;
}
#endif

extern "C" CLOCK_TEXT void ok_clock_end()
{
}
} // namespace ok::arch::vclock
