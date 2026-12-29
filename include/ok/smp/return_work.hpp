#pragma once

#include "ok/smp/bringup.hpp"

namespace ok::smp
{
// Only the owner resets, before inspecting the sources for a new turn.
// Exchanges carry every earlier poster through a coalesced notification.
class alignas(64) ReturnWork
{
public:
    void begin()
    {
        publish(0);
    }

    // Queue pushes pair their own reschedule IPI with this exchange.
    bool post_queue()
    {
        return publish(posted) >= sleeping;
    }

    // The source has a paired idle wake, but user code may run indefinitely.
    void post_before_wake()
    {
        notify(publish(posted), running);
    }

    void post()
    {
        notify(publish(posted), sleeping);
    }

    // A prior post keeps a bounded slice. A later one interrupts this entry.
    bool try_user(CpuId cpu = current_cpu())
    {
        if constexpr (concurrent_locks)
        {
            u32 clear = 0;
            return word_.compare_exchange_strong(clear, running + cpu, std::memory_order_seq_cst);
        }
        return !pending();
    }

    void leave_user(CpuId cpu = current_cpu())
    {
        if constexpr (concurrent_locks)
        {
            u32 expected = running + cpu;
            word_.compare_exchange_strong(expected, 0, std::memory_order_seq_cst);
        }
    }

    // A racing post either vetoes the halt or wakes the advertised CPU.
    [[nodiscard]] bool try_idle()
    {
        if constexpr (concurrent_locks)
        {
            u32 clear = 0;
            return word_.compare_exchange_strong(clear, sleeping + current_cpu(), std::memory_order_seq_cst);
        }
        return !pending();
    }

    [[nodiscard]] bool pending() const
    {
        if constexpr (concurrent_locks)
        {
            return word_.load(std::memory_order_seq_cst) == posted;
        }
        return word_.load(std::memory_order_acquire) == posted;
    }

private:
    static constexpr u32 posted = 1, sleeping = 2, running = sleeping + max_cpus;

    static void notify(u32 previous, u32 threshold)
    {
        if constexpr (concurrent_locks)
        {
            if (previous >= threshold)
            {
                const auto cpu = static_cast<CpuId>(previous - (previous >= running ? running : sleeping));
                if (cpu != current_cpu())
                {
                    send_ipi(cpu, ipi_kick);
                }
            }
        }
    }

    u32 publish(u32 value)
    {
        if constexpr (concurrent_locks)
        {
            return word_.exchange(value, std::memory_order_seq_cst);
        }
        else
        {
            // UP runs the check with interrupts masked. No RMW on i386.
            word_.store(value, std::memory_order_release);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            return 0;
        }
    }

    std::atomic<u32> word_{};
};

OK_KERNEL_STATE std::array<ReturnWork, max_cpus> return_work OK_KERNEL_STATE_INIT({});
} // namespace ok::smp
