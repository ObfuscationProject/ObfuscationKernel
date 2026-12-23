#pragma once

// DMA cache policy per profile (GPU plan row 6), selected at build time:
// whether devices on the profile's QEMU board snoop the CPU caches, and the
// cache work and uncached alias a non-coherent profile needs.
//
//   x86_64, i386       coherent (PCI DMA snoops the caches)
//   aarch64, arm32     coherent: QEMU virt marks its virtio and PCIe nodes
//                      dma-coherent
//   rv64, rv32         coherent (virt, no Zicbom-managed devices)
//   loongarch64        coherent (virt)
//   ppc                coherent (e500: the platform snoops)
//   mips, mips64       not coherent (Malta, no coherence manager): data-cache
//                      lines are written back or invalidated by address, and
//                      coherent buffers use the KSEG1 (CKSEG1) uncached alias
//                      of their KSEG0 (CKSEG0) frames
//
// A board outside this list (bare metal) changes the traits, not the callers.

#include "ok/arch/types.hpp"
#include "ok/memory/module_memory.hpp"

namespace ok::arch
{

template <Architecture A>
struct DmaTraits
{
    static constexpr bool mips = A == Architecture::mips || A == Architecture::mips64;
    static constexpr bool coherent = !mips;
    // The cached direct-map window whose uncached alias lies `uncached_offset`
    // above it (MIPS KSEG0 at 0x80000000 and CKSEG0 at 0xffffffff80000000,
    // 512 MiB each); zero where the profile has no such window.
    static constexpr u64 cached_window = A == Architecture::mips     ? 0x80000000ULL
                                         : A == Architecture::mips64 ? 0xffffffff80000000ULL
                                                                     : 0;
    static constexpr u64 window_size = mips ? 0x20000000ULL : 0;
    static constexpr u64 uncached_offset = window_size;
};

namespace detail
{
// Data-cache line step of the running CPU (MIPS SYNCI_Step); 0 without caches.
[[nodiscard]] inline uptr dma_line_step() noexcept
{
#if defined(OK_KERNEL_FREESTANDING) && defined(__mips__)
    uptr step = 0;
    asm volatile(".set push\n\t.set mips32r2\n\trdhwr %0, $1\n\t.set pop" : "=r"(step));
    return step;
#else
    return 0;
#endif
}

// One data-cache operation on the line holding `address` (MIPS Hit_* cache ops).
inline void dma_line([[maybe_unused]] memory::CacheOperation operation, [[maybe_unused]] uptr address) noexcept
{
#if defined(OK_KERNEL_FREESTANDING) && defined(__mips__)
#if defined(__mips64)
#define OK_DMA_MIPS_ISA ".set mips64r2\n\t"
#else
#define OK_DMA_MIPS_ISA ".set mips32r2\n\t"
#endif
    switch (operation)
    {
        case memory::CacheOperation::writeback: // Hit_Writeback_D
            asm volatile(".set push\n\t" OK_DMA_MIPS_ISA "cache 0x19, 0(%0)\n\t.set pop" ::"r"(address) : "memory");
            break;
        case memory::CacheOperation::invalidate: // Hit_Invalidate_D
            asm volatile(".set push\n\t" OK_DMA_MIPS_ISA "cache 0x11, 0(%0)\n\t.set pop" ::"r"(address) : "memory");
            break;
        case memory::CacheOperation::writeback_invalidate: // Hit_Writeback_Inv_D
            asm volatile(".set push\n\t" OK_DMA_MIPS_ISA "cache 0x15, 0(%0)\n\t.set pop" ::"r"(address) : "memory");
            break;
        case memory::CacheOperation::none:
            break;
    }
#undef OK_DMA_MIPS_ISA
#endif
}
} // namespace detail

// Orders the CPU's memory accesses against a device's view of the buffer.
inline void dma_barrier() noexcept
{
#if defined(OK_KERNEL_FREESTANDING)
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("mfence" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("dsb sy" ::: "memory");
#elif defined(__riscv)
    asm volatile("fence iorw, iorw" ::: "memory");
#elif defined(__loongarch__)
    asm volatile("dbar 0" ::: "memory");
#elif defined(__mips__)
    asm volatile("sync" ::: "memory");
#elif defined(__powerpc__) || defined(__PPC__)
    asm volatile("sync" ::: "memory");
#else
#error "dma_barrier has no implementation for this profile"
#endif
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

// The cache work on [address, address + size) by virtual address; returns the
// lines it touched. An invalidation writes back the partial lines at the
// range's edges instead of dropping bytes the range does not own.
inline usize dma_maintain(memory::CacheOperation operation, uptr address, usize size) noexcept
{
    const uptr step = detail::dma_line_step();
    if (operation == memory::CacheOperation::none || size == 0 || step == 0)
    {
        return 0;
    }
    const uptr end = address + size;
    const uptr first = address & ~(step - 1);
    usize lines = 0;
    for (uptr line = first; line < end; line += step, ++lines)
    {
        auto applied = operation;
        if (operation == memory::CacheOperation::invalidate && (line < address || line + step > end))
        {
            applied = memory::CacheOperation::writeback_invalidate;
        }
        detail::dma_line(applied, line);
    }
    dma_barrier();
    return lines;
}

// The DmaCachePolicy (ok/memory/module_memory.hpp) of profile A.
template <Architecture A>
struct DmaCache
{
    using Traits = DmaTraits<A>;
    static constexpr bool coherent = Traits::coherent;

    static Result<uptr> uncached_alias(uptr address)
    {
        if constexpr (Traits::coherent)
        {
            return address;
        }
        else
        {
            const u64 at = static_cast<u64>(address);
            if (at < Traits::cached_window || at - Traits::cached_window >= Traits::window_size)
            {
                return Status::unsupported("address has no uncached alias");
            }
            return static_cast<uptr>(at + Traits::uncached_offset);
        }
    }

    static Result<uptr> cached_alias(uptr address)
    {
        if constexpr (Traits::coherent)
        {
            return address;
        }
        else
        {
            const u64 at = static_cast<u64>(address);
            const u64 uncached = Traits::cached_window + Traits::uncached_offset;
            if (at < uncached || at - uncached >= Traits::window_size)
            {
                return Status::invalid_argument("address is not an uncached alias");
            }
            return static_cast<uptr>(at - Traits::uncached_offset);
        }
    }

    static void maintain(memory::CacheOperation operation, uptr address, usize size)
    {
        static_cast<void>(dma_maintain(operation, address, size));
    }

    static void barrier()
    {
        dma_barrier();
    }
};

} // namespace ok::arch
