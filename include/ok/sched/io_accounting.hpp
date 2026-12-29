#pragma once

#include "ok/smp/cpu.hpp"

#include <array>

namespace ok::sched
{
struct IoTotals
{
    u64 rchar{}, wchar{}, syscr{}, syscw{}, read_bytes{}, write_bytes{}, cancelled_write_bytes{};

    void add(const IoTotals& other)
    {
        rchar += other.rchar;
        wchar += other.wchar;
        syscr += other.syscr;
        syscw += other.syscw;
        read_bytes += other.read_bytes;
        write_bytes += other.write_bytes;
        cancelled_write_bytes += other.cancelled_write_bytes;
    }
};

// The thread alone publishes. Readers can sample a running thread even on
// profiles without a lock-free double word.
class ThreadIo final
{
    struct Counter
    {
        u32 low{}, high{};

        u64 read() const
        {
            return __atomic_load_n(&low, __ATOMIC_RELAXED) | (u64{__atomic_load_n(&high, __ATOMIC_RELAXED)} << 32);
        }

        void add(u64 amount)
        {
            const auto value = read() + amount;
            __atomic_store_n(&low, static_cast<u32>(value), __ATOMIC_RELAXED);
            __atomic_store_n(&high, static_cast<u32>(value >> 32), __ATOMIC_RELAXED);
        }
    };

public:
    void complete(bool writing, i64 result)
    {
        const auto start = __atomic_load_n(&sequence_, __ATOMIC_RELAXED);
        __atomic_store_n(&sequence_, start + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        calls_[writing].add(1);
        if (result > 0)
        {
            bytes_[writing].add(result);
        }
        __atomic_store_n(&sequence_, start + 2, __ATOMIC_RELEASE);
    }

    [[nodiscard]] IoTotals read() const
    {
        for (;;)
        {
            const auto start = __atomic_load_n(&sequence_, __ATOMIC_ACQUIRE);
            IoTotals sample{bytes_[0].read(), bytes_[1].read(), calls_[0].read(), calls_[1].read()};
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (!(start & 1) && start == __atomic_load_n(&sequence_, __ATOMIC_RELAXED))
            {
                return sample;
            }
        }
    }

private:
    u32 sequence_{};
    Counter bytes_[2]{}, calls_[2]{};
};
} // namespace ok::sched
