#pragma once

// Kernel virtual mappings per profile (GPU plan row 3), selected at build
// time: whether the kernel runs translated with a window of 4 KiB pages it
// can change (ok/memory/kernel_mappings.hpp), and the attribute each request
// gets.
//
//   profile      kernel translation      cached         write-combining         uncached
//   x86_64       window 0xd0000000,      PAT WB         PAT entry 4 = WC        PCD|PWT (UC)
//                64 MiB, global entries
//   aarch64      window 0x80000000,      Normal WB      Normal non-cacheable    Device-nGnRE
//                64 MiB (MMU turned on   (MAIR 1)       (MAIR 2, 0x44)          (MAIR 3, 0x04)
//                for the kernel if off)
//   ppc          window 0x80000000,      WIMGE 0        I (cache-inhibited,     I|G (guarded)
//                TLB0 entries, one per                  not guarded: the
//                page (512 on e500v2)                   Linux "noncached_wc")
//   i386         direct (identity)       RAM cached     uncached (fallback)     MTRR UC for MMIO
//   arm32        direct (MMU off)        all accesses are strongly ordered: uncached
//   rv64, rv32   direct (M-mode, PMAs)   RAM cached     RAM cached, MMIO uncached; WC falls back
//   loongarch64  direct (DA mode, CRMD.DATF/DATM = SUC): uncached
//   mips         direct: KSEG0 cached,   KSEG1 uncached (WC falls back); device ranges below
//                512 MiB only
//   mips64       direct: CKSEG0 cached,  CKSEG1 (pages) or XKPHYS uncached (devices); WC
//                falls back
//
// A direct profile maps only physically contiguous page arrays (a
// discontiguous array needs translation). The table describes the QEMU
// boards the kernel supports.

#include "ok/arch/types.hpp"
#if defined(OK_KERNEL_FREESTANDING)
#include "ok/arch/arch.hpp"
#endif
#include "ok/memory/kernel_mappings.hpp"
#include "ok/smp/cpu.hpp"

#include <array>
#include <atomic>

namespace ok::arch
{

template <Architecture A> struct KernelMappingTraits
{
    using Attribute = memory::MappingAttribute;
    using Kind = memory::MappingKind;
    static constexpr bool x86_64 = A == Architecture::x86_64;
    static constexpr bool aarch64 = A == Architecture::aarch64;
    static constexpr bool ppc = A == Architecture::ppc;
    static constexpr bool mips = A == Architecture::mips || A == Architecture::mips64;

    // A window of 4 KiB kernel pages exists where the kernel runs translated.
    static constexpr bool window = x86_64 || aarch64 || ppc;
    // Its virtual base, free in every address space: x86_64 inside the
    // shared 3..4 GiB directory (boot_pd_high, clear of the I/O APIC and
    // local APIC blocks); aarch64 the third 1 GiB root entry (RAM is the
    // second); ppc above the user window, below the PCI and CCSR entries.
    static constexpr uptr window_base = x86_64 ? uptr{0xd0000000} : aarch64 ? uptr{0x80000000} : ppc ? uptr{0x80000000} : 0;
    // Pages at most; ppc also stops at its TLB0 size.
    static constexpr usize window_pages = x86_64 || aarch64 ? 16384 : ppc ? 1024 : 0;
    // Other CPUs flush through an IPI-driven generation (x86_64); aarch64
    // broadcasts its invalidation; the rest are uniprocessor here.
    static constexpr bool ipi_shootdown = x86_64;

    [[nodiscard]] static constexpr Attribute grant(Attribute requested, Kind kind)
    {
        if constexpr (window)
            return requested;
        else if constexpr (A == Architecture::arm32 || A == Architecture::loongarch64)
            return Attribute::uncached;
        else if constexpr (mips)
            return requested == Attribute::cached && kind == Kind::pages ? Attribute::cached : Attribute::uncached;
        else // i386, rv64, rv32: the memory map decides (MTRRs, PMAs).
            return kind == Kind::pages ? Attribute::cached : Attribute::uncached;
    }

    // MIPS direct aliases.
    static constexpr u64 kseg0 = A == Architecture::mips ? 0x80000000ULL : 0xffffffff80000000ULL;
    static constexpr u64 kseg1 = kseg0 + 0x20000000ULL;
    static constexpr u64 kseg_size = 0x20000000ULL;
    static constexpr u64 xkphys_uncached = 0x9000000000000000ULL; // CCA 2.
};

// The entry a window page holds, decoded (debug and model evidence).
struct KernelWindowEntry
{
    u64 physical{0};
    memory::MappingAttribute attribute{memory::MappingAttribute::cached};
};

#if defined(OK_KERNEL_FREESTANDING)
// The KernelMappingBackend (ok/memory/kernel_mappings.hpp) of the configured
// profile; src/arch/kernel_mappings.cpp implements its half for the profile.
struct KernelMappingOps
{
    using Traits = KernelMappingTraits<configured_architecture()>;
    static constexpr bool window = Traits::window;
    static memory::MappingAttribute grant(memory::MappingAttribute requested, memory::MappingKind kind)
    {
        return Traits::grant(requested, kind);
    }
    static Result<memory::KernelWindow> prepare();
    static void install(uptr va, u64 pa, memory::MappingAttribute attribute);
    static void clear(uptr va);
    static void flush_local(uptr va, usize pages);
    static u64 shootdown();
    static bool flushed(u64 generation);
    static void kick(u64 generation);
    static u64 now_ns();
    static Result<uptr> direct(u64 pa, usize pages, memory::MappingAttribute attribute, memory::MappingKind kind);
    // What the hardware holds for a window page (not_found when unmapped).
    static Result<KernelWindowEntry> lookup(uptr va);
};
static_assert(memory::KernelMappingBackend<KernelMappingOps>);

namespace detail
{
// The x86_64 kernel-mapping flush generation and the last one each CPU
// completed (a CR4.PGE toggle drops every global window entry).
inline constinit std::atomic<u64> kernel_mapping_generation{0};
inline constinit std::array<std::atomic<u64>, ::ok::smp::max_cpus> kernel_mapping_flushed{};
} // namespace detail

// Called on every IPI (smp::receive_ipi): completes this CPU's share of a
// window shootdown. A no-op except on x86_64.
void synchronize_kernel_mappings() noexcept;

#if defined(__x86_64__)
// IA32_PAT with entry 4 (PAT=1, PCD=0, PWT=0) write-combining; entries 0..3
// keep their power-on WB, WT, UC-, UC and entries 5..7 theirs.
inline constexpr u64 kernel_mapping_pat = 0x0007040100070406ULL;
inline constexpr uptr kernel_mapping_cr4_pge = uptr{1} << 7;

// Drops every TLB entry of this CPU, global ones and all PCIDs included.
inline void flush_kernel_mappings_local() noexcept
{
    uptr cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    if ((cr4 & kernel_mapping_cr4_pge) != 0)
        asm volatile("mov %0, %%cr4; mov %1, %%cr4" : : "r"(cr4 & ~kernel_mapping_cr4_pge), "r"(cr4) : "memory");
    else
    {
        uptr cr3;
        asm volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    }
}

// Each CPU's half of the window setup: CR4.PGE (global window entries survive
// address-space switches and are flushed by INVLPG or a PGE toggle) and the
// PAT. No mapping uses PAT entry 4 before, so no cache flush is needed for
// the change. Called on the boot CPU before the first window mapping and by
// every CPU's load_cpu (header-inline: the native probes link
// execution.cpp alone).
inline void prepare_cpu_kernel_mappings() noexcept
{
    uptr cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    if ((cr4 & kernel_mapping_cr4_pge) == 0)
        asm volatile("mov %0, %%cr4" : : "r"(cr4 | kernel_mapping_cr4_pge) : "memory");
    const u64 pat = kernel_mapping_pat;
    asm volatile("wrmsr" : : "c"(0x277u), "a"(static_cast<u32>(pat)), "d"(static_cast<u32>(pat >> 32)) : "memory");
    flush_kernel_mappings_local();
}

// IA32_PAT as it reads (debug evidence).
[[nodiscard]] inline u64 read_kernel_mapping_pat() noexcept
{
    u32 low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x277u));
    return (u64{high} << 32) | low;
}
#endif
#endif

} // namespace ok::arch
