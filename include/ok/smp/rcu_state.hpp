#pragma once

#include "ok/core/kernel_state.hpp"
#include "ok/smp/cpu.hpp"

#include <string_view>

namespace ok::smp
{

enum class RcuCheck : u8
{
    block,
    transition,
    depth,
    context,
    retire,
    hotplug,
    barrier,
    count
};

inline constexpr std::array<std::string_view, static_cast<usize>(RcuCheck::count)> rcu_check_names{
    "rcu_block_asserts",
    "rcu_switch_asserts",
    "rcu_depth_asserts",
    "rcu_context_asserts",
    "rcu_retire_asserts",
    "rcu_hotplug_asserts",
    "rcu_barrier_asserts"
};

struct alignas(64) RcuCpu
{
    std::atomic<usize> passes{};
    std::atomic<u32> idle{};
    std::atomic<u32> nesting{};
#if defined(OK_LOCK_DEBUG)
    std::atomic<const char*> reader{};
    std::array<std::atomic<uptr>, rcu_check_names.size()> counts{};
    std::atomic<const char*> first_site{};
    std::atomic<const char*> first_reader{};
    bool callback{};
#endif
};

// The lock checker and checkpoints need only the local record, even above rank 49.
template <typename Platform>
struct RcuState
{
    std::array<RcuCpu, max_cpus> cpus{};

    [[nodiscard]] RcuCpu& local()
    {
        return cpus[Platform::cpu()];
    }

    [[nodiscard]] bool reading() const
    {
        return cpus[Platform::cpu()].nesting.load(std::memory_order_relaxed) != 0;
    }

    void violation([[maybe_unused]] RcuCheck check, [[maybe_unused]] const char* site)
    {
#if defined(OK_LOCK_DEBUG)
        auto& self = local();
        auto& count = self.counts[static_cast<usize>(check)];
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        if (self.first_site.load(std::memory_order_relaxed) == nullptr)
        {
            self.first_reader.store(self.reader.load(std::memory_order_relaxed), std::memory_order_relaxed);
            self.first_site.store(site, std::memory_order_release);
        }
#endif
    }

    bool outside(RcuCheck check, const char* site)
    {
        if (!reading())
        {
            return true;
        }
        violation(check, site);
        return false;
    }
};

struct RcuPlatform
{
    static CpuId cpu()
    {
        return current_cpu();
    }

    static u32 online_mask();
};

OK_KERNEL_STATE RcuState<RcuPlatform> rcu_state OK_KERNEL_STATE_INIT({});

inline bool rcu_check([[maybe_unused]] RcuCheck check, [[maybe_unused]] const char* site)
{
#if defined(OK_LOCK_DEBUG) && !defined(OK_NATIVE_MODULE_BUILD)
    return rcu_state.outside(check, site);
#else
    return true;
#endif
}

} // namespace ok::smp
