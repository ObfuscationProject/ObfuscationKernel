#pragma once

#include "ok/core/types.hpp"
#include "ok/smp/lock.hpp"

#include <atomic>

namespace ok::sched
{
// CPU 0 publishes before reading either timer queue. A remote writer fences
// after publishing its new head. Either the reader sees it or the first
// writer cancels admission and sends an IPI, even after the final check.
class IdleWindow
{
public:
    void begin()
    {
        state_.store(waiting, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void end()
    {
        state_.store(inactive, std::memory_order_release);
    }

    [[nodiscard]] bool valid() const
    {
        return state_.load(std::memory_order_acquire) == waiting && !wall_changed_.load(std::memory_order_acquire);
    }

    // A device wait can also be driving CPU 0's deadline window.
    [[nodiscard]] bool cancelled() const
    {
        const auto state = state_.load(std::memory_order_acquire);
        return state == notified || (state == waiting && wall_changed_.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool interrupt()
    {
        // UP kernels have no remote writer and i386 has no CMPXCHG.
        if constexpr (!smp::concurrent_locks && !__STDC_HOSTED__)
        {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        u32 expected = waiting;
        return state_.compare_exchange_strong(expected, notified, std::memory_order_acq_rel);
    }

    // Local publication can cancel admission without sending an IPI.
    [[nodiscard]] bool earlier(bool remote)
    {
        if (remote)
        {
            return interrupt();
        }
        if (state_.load(std::memory_order_relaxed) == waiting)
        {
            state_.store(notified, std::memory_order_release);
        }
        return false;
    }

    // A clock step before admission also requires a fresh projection.
    void clock_changed()
    {
        timers_changed_.store(true, std::memory_order_release);
        wall_changed_.store(true, std::memory_order_release);
    }

    // Idle admission and process timers consume the notification separately.
    bool take_timer_change()
    {
        return timers_changed_.exchange(false, std::memory_order_acquire);
    }

    void reviewing_clock()
    {
        wall_changed_.exchange(false, std::memory_order_acquire);
    }

private:
    enum : u32
    {
        inactive,
        waiting,
        notified
    };

    std::atomic<u32> state_{};
    std::atomic<bool> wall_changed_{};
    std::atomic<bool> timers_changed_{};
};

inline constinit IdleWindow idle_window{};
} // namespace ok::sched
