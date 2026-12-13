#include "ok/arch/code_publication.hpp"

namespace ok::arch
{

void publish_kernel_code([[maybe_unused]] uptr begin, [[maybe_unused]] usize size) noexcept
{
    if (size == 0)
        return;
#if defined(__x86_64__) || defined(__i386__)
    // x86 keeps instruction fetch coherent with stores; the caller's jump into
    // the new code serializes this CPU.
    asm volatile("" ::: "memory");
#elif defined(__aarch64__)
    u64 ctr = 0;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uptr line = uptr{4} << ((ctr >> 16) & 0xf);
    for (uptr address = begin & ~(line - 1); address < begin + size; address += line)
        asm volatile("dc cvau, %0" ::"r"(address) : "memory");
    asm volatile("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb" ::: "memory");
#elif defined(__arm__)
    u32 ctr = 0;
    asm volatile("mrc p15, 0, %0, c0, c0, 1" : "=r"(ctr));
    const uptr line = uptr{4} << ((ctr >> 16) & 0xf);
    for (uptr address = begin & ~(line - 1); address < begin + size; address += line)
        asm volatile("mcr p15, 0, %0, c7, c11, 1" ::"r"(address) : "memory"); // DCCMVAU
    asm volatile("dsb\n\t"
                 "mcr p15, 0, %0, c7, c1, 0\n\t" // ICIALLUIS
                 "mcr p15, 0, %0, c7, c1, 6\n\t" // BPIALLIS
                 "dsb\n\t"
                 "isb" ::"r"(0)
                 : "memory");
#elif defined(__riscv)
    asm volatile("fence rw, rw\n\tfence.i" ::: "memory");
#elif defined(__loongarch__)
    asm volatile("dbar 0\n\tibar 0" ::: "memory");
#elif defined(__mips__)
    uptr step = 0;
    asm volatile(".set push\n\t.set mips32r2\n\trdhwr %0, $1\n\t.set pop" : "=r"(step));
    if (step != 0)
    {
        for (uptr address = begin & ~(step - 1); address < begin + size; address += step)
            asm volatile(".set push\n\t.set mips32r2\n\tsynci 0(%0)\n\t.set pop" ::"r"(address) : "memory");
    }
    uptr scratch = 0;
#if defined(__mips64)
    asm volatile(".set push\n\t.set mips64r2\n\tsync\n\tdla %0, 1f\n\tjr.hb %0\n\t.set pop\n1:" : "=&r"(scratch) :: "memory");
#else
    asm volatile(".set push\n\t.set mips32r2\n\tsync\n\tla %0, 1f\n\tjr.hb %0\n\t.set pop\n1:" : "=&r"(scratch) :: "memory");
#endif
#elif defined(__powerpc__) || defined(__PPC__)
    constexpr uptr line = 32;
    const uptr first = begin & ~(line - 1);
    for (uptr address = first; address < begin + size; address += line)
        asm volatile("dcbst 0, %0" ::"r"(address) : "memory");
    asm volatile("sync" ::: "memory");
    for (uptr address = first; address < begin + size; address += line)
        asm volatile("icbi 0, %0" ::"r"(address) : "memory");
    asm volatile("sync\n\tisync" ::: "memory");
#else
#error "publish_kernel_code has no implementation for this profile"
#endif
}

} // namespace ok::arch
