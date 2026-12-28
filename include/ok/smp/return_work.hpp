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

    // The source already has a paired wake after publication.
    void post_before_wake()
    {
        publish(posted);
    }

    void post()
    {
        const auto previous = publish(posted);
        if constexpr (concurrent_locks)
        {
            if (previous >= sleeping && previous - sleeping != current_cpu())
            {
                send_ipi(static_cast<CpuId>(previous - sleeping), ipi_kick);
            }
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
    static constexpr u32 posted = 1, sleeping = 2;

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
