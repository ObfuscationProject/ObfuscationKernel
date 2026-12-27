#pragma once
#include "ok/arch/arch.hpp"

#include <atomic>

namespace ok::interrupt
{
// One writer per CPU with interrupts masked. Only carry changes both words.
class SplitEventCounter final
{
public:
    constexpr SplitEventCounter() = default;

    constexpr explicit SplitEventCounter(u64 initial)
        : low_(static_cast<u32>(initial))
        , high_(static_cast<u32>(initial >> 32))
    {
    }

    void increment()
    {
        const u32 next = low_.load(std::memory_order_relaxed) + 1;
        if (next)
        {
            low_.store(next, std::memory_order_relaxed);
            return;
        }
        const auto seq = sequence_.load(std::memory_order_relaxed);
        sequence_.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        low_.store(0, std::memory_order_relaxed);
        high_.store(high_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        sequence_.store(seq + 2, std::memory_order_release);
    }

    [[nodiscard]] u64 read() const
    {
        for (;;)
        {
            const auto before = sequence_.load(std::memory_order_acquire);
            const auto low = low_.load(std::memory_order_relaxed);
            const auto high = high_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (!(before & 1) && before == sequence_.load(std::memory_order_relaxed))
            {
                return (u64{high} << 32) | low;
            }
            arch::ArchOperations::spin_pause();
        }
    }

private:
    std::atomic<u32> low_{}, high_{}, sequence_{};
};

#if __SIZEOF_POINTER__ == 8
class EventCounter final
{
public:
    void increment()
    {
        value_.store(read() + 1, std::memory_order_relaxed);
    }

    [[nodiscard]] u64 read() const
    {
        return value_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<u64> value_{};
};
#else
using EventCounter = SplitEventCounter;
#endif
} // namespace ok::interrupt
