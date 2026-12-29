#pragma once

#include "ok/smp/cpu.hpp"

#include <concepts>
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

enum class RcuMode : u32
{
    kernel,
    user,
    idle
};

struct alignas(64) RcuCpu
{
    // A period samples the pass and mode in one modification order.
    static constexpr u32 mode_mask = 3, sampled = 4, increment = 8;
    std::atomic<u32> passes{};
    bool joined{};     // CPU 0 is permanent.
    u64 incarnation{}; // Coordinator lock.
    std::atomic<u32> nesting{};
#if defined(OK_LOCK_DEBUG)
    std::atomic<const char*> reader{}, last_checkpoint{};
    std::array<std::atomic<uptr>, rcu_check_names.size()> counts{};
    std::atomic<const char*> first_site{};
    std::atomic<const char*> first_reader{};
#endif
    bool callback{};
};

template <typename P>
concept RcuPolicy = requires {
    { P::cpu() } -> std::convertible_to<CpuId>;
    { P::concurrent } -> std::convertible_to<bool>;
    { P::kick() } -> std::same_as<void>;
#if defined(OK_LOCK_DEBUG)
    { P::now_ns() } -> std::same_as<u64>;
#endif
};

// The lock checker and checkpoints need only the local record, even above rank 49.
template <RcuPolicy Platform>
struct RcuState
{
    static constexpr usize capacity = Platform::concurrent ? max_cpus : 1;
    std::array<RcuCpu, capacity> cpus{};

    [[nodiscard]] RcuCpu& local()
    {
        return cpus[Platform::cpu()];
    }

    [[nodiscard]] bool reading() const
    {
        return cpus[Platform::cpu()].nesting.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] bool active()
    {
        return (local().passes.load(std::memory_order_relaxed) & RcuCpu::mode_mask) == 0;
    }

private:
    // Only the owner advances the counter. A coordinator can set the sample
    // bit between the load and exchange: that exchange still follows its sample.
    void pass(RcuCpu& cpu, u32 previous, RcuMode mode, [[maybe_unused]] const char* site)
    {
#if defined(OK_LOCK_DEBUG)
        cpu.last_checkpoint.store(site, std::memory_order_relaxed);
#endif
        const u32 next = ((previous | (RcuCpu::increment - 1)) + 1) | static_cast<u32>(mode);
        if constexpr (Platform::concurrent)
        {
            cpu.passes.exchange(next, std::memory_order_seq_cst);
        }
        else
        {
            cpu.passes.store(next, std::memory_order_relaxed);
        }
    }

public:
    void report(const char* site = __builtin_FUNCTION())
    {
        auto& cpu = local();
        const auto previous = cpu.passes.load(std::memory_order_relaxed);
        if (!cpu.nesting.load(std::memory_order_relaxed) && !(previous & RcuCpu::mode_mask))
        {
            pass(cpu, previous, RcuMode::kernel, site);
        }
    }

    void checkpoint(const char* site = __builtin_FUNCTION())
    {
        if constexpr (Platform::concurrent)
        {
            if (local().passes.load(std::memory_order_relaxed) & RcuCpu::sampled)
            {
                report(site);
            }
        }
    }

    bool enter(RcuMode mode, const char* site = __builtin_FUNCTION())
    {
        auto& cpu = local();
        if (cpu.nesting.load(std::memory_order_relaxed))
        {
            violation(RcuCheck::transition, site);
            return false;
        }
        const auto previous = cpu.passes.load(std::memory_order_relaxed);
        if ((previous & RcuCpu::mode_mask) || mode == RcuMode::kernel)
        {
            violation(RcuCheck::context, site);
            return false;
        }
        pass(cpu, previous, mode, site);
        return true;
    }

    // A trap can resume before the entry wrapper handles its return or error.
    void resume(const char* site = __builtin_FUNCTION())
    {
        auto& cpu = local();
        const auto previous = cpu.passes.load(std::memory_order_relaxed);
        if (previous & RcuCpu::mode_mask)
        {
            pass(cpu, previous, RcuMode::kernel, site);
        }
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

struct RcuStall
{
    u64 period{}, elapsed_ns{};
    CpuId cpu{};
    u32 depth{};
    const char* reader{};
    const char* checkpoint{};
};

namespace detail
{
// Standalone models and isolated probes can link without the task service.
#if defined(OK_ISOLATED_EXECUTION_PROBE) || (!defined(OK_KERNEL_FREESTANDING) && !defined(OK_NATIVE_MODULE_BUILD))
#define OK_RCU_HOOK __attribute__((weak))
#else
#define OK_RCU_HOOK
#endif
void rcu_checkpoint(const char* site = __builtin_FUNCTION()) OK_RCU_HOOK;
[[nodiscard]] bool rcu_check(RcuCheck check, const char* site) OK_RCU_HOOK;
[[nodiscard]] bool rcu_enter(RcuMode mode, const char* site = __builtin_FUNCTION()) OK_RCU_HOOK;
void rcu_resume(const char* site = __builtin_FUNCTION()) OK_RCU_HOOK;
#undef OK_RCU_HOOK
} // namespace detail

#if defined(OK_ISOLATED_EXECUTION_PROBE) || (!defined(OK_KERNEL_FREESTANDING) && !defined(OK_NATIVE_MODULE_BUILD))
inline void rcu_checkpoint(const char* site = __builtin_FUNCTION())
{
    if (detail::rcu_checkpoint)
    {
        detail::rcu_checkpoint(site);
    }
}

[[nodiscard]] inline bool rcu_check(RcuCheck check, const char* site)
{
    return !detail::rcu_check || detail::rcu_check(check, site);
}

[[nodiscard]] inline bool rcu_enter(RcuMode mode, const char* site = __builtin_FUNCTION())
{
    return !detail::rcu_enter || detail::rcu_enter(mode, site);
}

inline void rcu_resume(const char* site = __builtin_FUNCTION())
{
    if (detail::rcu_resume)
    {
        detail::rcu_resume(site);
    }
}

#else
using detail::rcu_check;
using detail::rcu_checkpoint;
using detail::rcu_enter;
using detail::rcu_resume;
#endif

inline void require_outside_reader(RcuCheck check, const char* site)
{
    if (!rcu_check(check, site))
    {
        __builtin_trap();
    }
}

struct RcuDiagnostics
{
    std::array<uptr, rcu_check_names.size()> counts{};
    const char* first_site{};
    const char* first_reader{};
};

#if defined(OK_LOCK_DEBUG)
[[nodiscard]] RcuDiagnostics rcu_diagnostics(CpuId cpu);
#if defined(OK_ENABLE_TEST_POINTS)
void reset_local_rcu_diagnostics();
#endif
#endif
} // namespace ok::smp
