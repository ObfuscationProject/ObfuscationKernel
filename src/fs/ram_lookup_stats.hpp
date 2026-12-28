#pragma once

#if defined(OK_LOCK_DEBUG)
#include "ok/smp/kernel_work.hpp"

namespace ok::fs
{
// Only the owner writes. A carry is the only two-word update.
template <typename Word>
struct RamLookupCounter
{
    std::atomic<Word> low{};
    std::atomic<u32> high{}, sequence{};

    void increment()
    {
        const Word next = low.load(std::memory_order_relaxed) + 1;
        if constexpr (sizeof(Word) == sizeof(u32))
        {
            if (!next)
            {
                const auto start = sequence.load(std::memory_order_relaxed);
                sequence.store(start + 1, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);
                low.store(0, std::memory_order_relaxed);
                high.store(high.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                sequence.store(start + 2, std::memory_order_release);
                return;
            }
        }
        low.store(next, std::memory_order_relaxed);
    }

    [[nodiscard]] u64 read() const
    {
        if constexpr (sizeof(Word) == sizeof(u64))
        {
            return low.load(std::memory_order_relaxed);
        }
        for (;;)
        {
            const auto start = sequence.load(std::memory_order_acquire);
            const auto upper = high.load(std::memory_order_relaxed);
            const auto lower = low.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (!(start & 1) && start == sequence.load(std::memory_order_relaxed))
            {
                return (u64{upper} << 32) | lower;
            }
        }
    }
};

// Disjoint outcomes keep the reported numerator and denominator
// consistent even while another CPU is walking.
struct alignas(64) RamLookupCpu
{
    RamLookupCounter<uptr> rcu_hits{}, change_hits{}, positive_locked{}, other_locked{};
};

inline constinit std::array<RamLookupCpu, smp::max_cpus> ram_lookups{};

inline void record_ram_lookup(RamLookupCounter<uptr> RamLookupCpu::* outcome)
{
    if (smp::bkl_checks_armed.load(std::memory_order_relaxed))
    {
        (ram_lookups[smp::current_cpu()].*outcome).increment();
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
        const u64 hits = cpu.rcu_hits.read() + cpu.change_hits.read();
        const u64 positive = cpu.positive_locked.read();
        const u64 other = cpu.other_locked.read();
        total.components += hits + positive + other;
        total.topology += positive + other;
        total.eligible += hits + positive;
        total.eligible_topology += positive;
    }
    return total;
}
} // namespace ok::fs
#endif
