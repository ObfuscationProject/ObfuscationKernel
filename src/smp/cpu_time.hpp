#pragma once

#include "ok/arch/clock.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>

namespace ok::smp
{
// The owner changes mode with interrupts masked. Readers may be remote.
class alignas(64) CpuTime
{
public:
    enum class Mode : u32
    {
        offline,
        system,
        user,
        idle
    };

    struct Totals
    {
        u64 user{}, system{}, idle{};
    };

    constexpr CpuTime(Mode mode = Mode::offline)
        : mode_(mode)
    {
    }

    template <typename Clock>
    u64 transition(Mode next, Clock clock)
    {
        const auto start = sequence_.load(std::memory_order_relaxed);
        sequence_.store(start + 1, std::memory_order_relaxed);
        // Publish the odd sequence before sampling the transition time.
        std::atomic_thread_fence(concurrent_locks ? std::memory_order_seq_cst : std::memory_order_release);
        const auto now = clock();
        const auto since = since_.load();
        if (now >= since)
        {
            const auto mode = mode_.load(std::memory_order_relaxed);
            if (mode != Mode::offline)
            {
                auto& counter = mode == Mode::user ? user_ : mode == Mode::system ? system_ : idle_;
                counter.store(counter.load() + (now - since));
            }
            since_.store(now);
        }
        mode_.store(next, std::memory_order_relaxed);
        sequence_.store(start + 2, std::memory_order_release);
        return now;
    }

    void transition(Mode next)
    {
        transition(next, read_clock);
    }

    void begin_idle_wait()
    {
        transition(Mode::idle);
    }

    // The interrupt and the wait return may both report the same wake.
    void end_idle_wait()
    {
        if (mode_.load(std::memory_order_relaxed) == Mode::idle)
        {
            transition(Mode::system);
        }
    }

    template <typename Clock>
    [[nodiscard]] Totals sample(Clock clock) const
    {
        for (;;)
        {
            const auto before = sequence_.load(std::memory_order_acquire);
            if (!(before & 1))
            {
                auto totals = accumulated();
                const auto mode = mode_.load(std::memory_order_relaxed);
                const auto since = since_.load();
                const auto now = clock();
                std::atomic_thread_fence(std::memory_order_acquire);
                if (sequence_.load(std::memory_order_relaxed) == before)
                {
                    charge(totals, mode, now > since ? now - since : 0);
                    return totals;
                }
            }
            arch::ArchOperations::spin_pause();
        }
    }

    [[nodiscard]] Totals sample() const
    {
        return sample(read_clock);
    }

private:
    struct Split
    {
        std::atomic<u32> low{}, high{};

        void store(u64 value)
        {
#ifdef OK_CPU_TIME_STORE
            OK_CPU_TIME_STORE();
#endif
            low.store(static_cast<u32>(value), std::memory_order_relaxed);
            high.store(static_cast<u32>(value >> 32), std::memory_order_relaxed);
        }

        u64 load() const
        {
            return low.load(std::memory_order_relaxed) | u64{high.load(std::memory_order_relaxed)} << 32;
        }
    };

    static u64 read_clock()
    {
        const auto now = arch::monotonic_nanoseconds();
        return now ? now.value() : 0;
    }

    Totals accumulated() const
    {
        return {user_.load(), system_.load(), idle_.load()};
    }

    static void charge(Totals& totals, Mode mode, u64 elapsed)
    {
        switch (mode)
        {
            case Mode::user:
                totals.user += elapsed;
                break;
            case Mode::system:
                totals.system += elapsed;
                break;
            case Mode::idle:
                totals.idle += elapsed;
                break;
            case Mode::offline:
                break;
        }
    }

    std::atomic<u32> sequence_{};
    std::atomic<Mode> mode_;
    Split since_{}, user_{}, system_{}, idle_{};
};

inline constinit std::array<CpuTime, max_cpus> cpu_time{CpuTime::Mode::system};
} // namespace ok::smp
