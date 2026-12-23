#pragma once

// Every CPU's share of a kernel window shootdown (GPU plan row 3,
// ok/arch/kernel_mappings.hpp), header-inline: smp::receive_ipi calls it and
// the native probes link the execution backends without the mapping layer.

#include "ok/core/types.hpp"
#include "ok/smp/cpu.hpp"

#include <array>
#include <atomic>

namespace ok::arch
{

#if defined(OK_KERNEL_FREESTANDING) && defined(__x86_64__)
inline constexpr uptr kernel_mapping_cr4_pge = uptr{1} << 7;

namespace detail
{
// The flush generation unmaps advance and the last one each CPU completed.
inline constinit std::atomic<u64> kernel_mapping_generation{0};
inline constinit std::array<std::atomic<u64>, ::ok::smp::max_cpus> kernel_mapping_flushed{};
} // namespace detail

// Drops every TLB entry of this CPU, global ones and all PCIDs included.
inline void flush_kernel_mappings_local() noexcept
{
    uptr cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    if ((cr4 & kernel_mapping_cr4_pge) != 0)
    {
        asm volatile("mov %0, %%cr4; mov %1, %%cr4" : : "r"(cr4 & ~kernel_mapping_cr4_pge), "r"(cr4) : "memory");
    }
    else
    {
        uptr cr3;
        asm volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    }
}
#endif

// Completes this CPU's share of the latest window shootdown: x86_64 drops
// its global entries once per generation (entries were cleared before the
// generation advanced, so the flush covers them). A no-op elsewhere: aarch64
// invalidates by broadcast, the other profiles have no window or one CPU.
inline void synchronize_kernel_mappings() noexcept
{
#if defined(OK_KERNEL_FREESTANDING) && defined(__x86_64__)
    const auto cpu = ::ok::smp::current_cpu();
    if (cpu >= ::ok::smp::max_cpus)
    {
        return;
    }
    const auto generation = detail::kernel_mapping_generation.load(std::memory_order_acquire);
    if (detail::kernel_mapping_flushed[cpu].load(std::memory_order_relaxed) >= generation)
    {
        return;
    }
    flush_kernel_mappings_local();
    detail::kernel_mapping_flushed[cpu].store(generation, std::memory_order_release);
#endif
}

} // namespace ok::arch
