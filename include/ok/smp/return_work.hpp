#pragma once

#include "ok/smp/lock.hpp"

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

    void post()
    {
        publish(1);
    }

    [[nodiscard]] bool pending() const
    {
        if constexpr (concurrent_locks)
        {
            return word_.load(std::memory_order_seq_cst) != 0;
        }
        return word_.load(std::memory_order_acquire) != 0;
    }

private:
    void publish(u32 value)
    {
        if constexpr (concurrent_locks)
        {
            word_.exchange(value, std::memory_order_seq_cst);
        }
        else
        {
            // UP runs the check with interrupts masked. No RMW on i386.
            word_.store(value, std::memory_order_release);
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
    }

    std::atomic<u32> word_{};
};

OK_KERNEL_STATE std::array<ReturnWork, max_cpus> return_work OK_KERNEL_STATE_INIT({});
} // namespace ok::smp
