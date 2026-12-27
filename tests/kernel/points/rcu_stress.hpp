#pragma once

#include "ok/arch/clock.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/rcu.hpp"

namespace ok::test
{
u64 take_longest_period_ns();
Status stress_barrier(u64 timeout_ns);

namespace rcu_stress
{
struct Version
{
    smp::RcuHead head{};
    std::atomic<u32> sequence{};
};

inline constinit std::array<Version, 64> pool{};
inline constinit std::atomic<Version*> root{};
inline constinit std::atomic<u32> readers{};
inline constinit std::array<std::atomic<u32>, smp::max_cpus> seen{};
inline constinit std::atomic<bool> failed{};
inline constinit u32 callbacks{};

inline bool read(smp::CpuId cpu)
{
    if (!(readers.load(std::memory_order_acquire) & (1u << cpu)))
    {
        return false;
    }
    smp::RcuReadGuard guard;
    if (auto* version = guard.load(root))
    {
        const auto value = version->sequence.load();
        smp::rcu_checkpoint();
        if (!value || value != version->sequence.load())
        {
            failed.store(true);
        }
        seen[cpu].store(value, std::memory_order_release);
    }
    return true;
}

inline void poison(smp::RcuHead* head)
{
    auto* version = reinterpret_cast<Version*>(head);
    if (version->sequence.exchange(0) != ++callbacks)
    {
        failed.store(true);
    }
}

inline void start(u32 mask)
{
    readers.store(mask, std::memory_order_release);
    for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
    {
        if (mask & (1u << cpu))
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
}

inline bool covered(u32 mask, u32 minimum)
{
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((mask & (1u << cpu)) && seen[cpu].load(std::memory_order_acquire) < minimum)
        {
            return false;
        }
    }
    return true;
}

inline bool run(Kernel& kernel, void (*emit)(std::string_view), void (*number)(u64))
{
    constexpr u64 duration = 1'600'000'000;
    constexpr u64 drain = 200'000'000;
    const auto mask = smp::online_mask();
    const auto before = sched::kernel_grace_periods();
    take_longest_period_ns();
    const auto begin = arch::monotonic_nanoseconds();
    bool good = begin.ok();
    u32 published = 1;
    pool[0].sequence.store(published);
    smp::rcu_publish(root, &pool[0]);
    start(mask);
    u32 restarted_at = 0;
    smp::CpuId target = 1;
    while (target < smp::max_cpus && !(mask & (1u << target)))
    {
        ++target;
    }
    while (good && !failed.load())
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() - begin.value() >= duration)
        {
            good = now.ok();
            break;
        }
        for (usize i = 1; i < pool.size(); ++i)
        {
            auto* old = root.load(std::memory_order_relaxed);
            auto& next = pool[published % pool.size()];
            if (next.sequence.exchange(++published) != 0)
            {
                failed.store(true);
                break;
            }
            smp::rcu_publish(root, &next);
            smp::call_rcu(old->head, poison);
            read(0);
        }
        if (!restarted_at && target < smp::max_cpus && now.value() - begin.value() >= duration / 2)
        {
            // Sample before departure. Let the restarted CPU take its ping in idle.
            sched::run_kernel_tasks();
            const bool active = covered(mask, 2);
            const bool stopped = smp::stop_secondary_cpu(kernel, target).ok();
            readers.store(mask & ~(1u << target), std::memory_order_release);
            const bool absent = !smp::rcu_participating(target);
            good = stopped && smp::restart_secondary_cpu(kernel, target).ok() && absent && active
                   && smp::rcu_participating(target) && smp::online_mask() == mask;
            restarted_at = published;
            start(smp::online_mask());
        }
        if (!stress_barrier(drain) || callbacks != published - 1)
        {
            good = false;
        }
    }
    readers.store(0, std::memory_order_release);
    auto* last = root.load(std::memory_order_relaxed);
    smp::rcu_publish(root, nullptr);
    smp::call_rcu(last->head, poison);
    const bool drained = stress_barrier(drain).ok();
    const auto periods = sched::kernel_grace_periods() - before;
    const auto longest = take_longest_period_ns();
    good = good && drained && !failed.load() && callbacks == published && periods > 3 && longest
           && covered(mask, restarted_at + 1) && (target == smp::max_cpus || restarted_at);
    emit("OK_SMP_RCU_STRESS scope=hardware cpus=");
    number(smp::cpu_count(mask));
    emit(" grace_periods=");
    number(periods);
    emit(" callbacks=");
    number(callbacks);
    emit(" longest_us=");
    number((longest + 999) / 1000);
    emit(good ? " result=pass\n" : " result=fail\n");
    return good;
}
} // namespace rcu_stress
} // namespace ok::test
