#pragma once

#if defined(OK_LOCK_DEBUG)
#include "ok/smp/kernel_work.hpp"

namespace ok::fs
{
// Three disjoint outcomes keep the reported numerator and denominator
// consistent even while another CPU is walking.
struct alignas(64) RamLookupCpu
{
    std::atomic<uptr> hits{}, positive_locked{}, other_locked{};
};

inline constinit std::array<RamLookupCpu, smp::max_cpus> ram_lookups{};

inline void record_ram_lookup(std::atomic<uptr> RamLookupCpu::* outcome)
{
    if (smp::bkl_checks_armed.load(std::memory_order_relaxed))
    {
        smp::detail::owner_add(ram_lookups[smp::current_cpu()].*outcome);
    }
}

struct RamLookupTotals
{
    u64 components{}, topology{}, eligible{}, eligible_topology{};
};

inline RamLookupTotals ram_lookup_totals()
{
    RamLookupTotals total{};
    for (const auto& cpu : ram_lookups)
    {
        const u64 hits = cpu.hits.load(std::memory_order_relaxed);
        const u64 positive = cpu.positive_locked.load(std::memory_order_relaxed);
        const u64 other = cpu.other_locked.load(std::memory_order_relaxed);
        total.components += hits + positive + other;
        total.topology += positive + other;
        total.eligible += hits + positive;
        total.eligible_topology += positive;
    }
    return total;
}
} // namespace ok::fs
#endif
