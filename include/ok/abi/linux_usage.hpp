#pragma once

#include "ok/abi/linux_user.hpp"
#include "ok/sched/scheduler.hpp"

namespace ok::abi::linux_user
{
// Linux rusage is two old timevals and fourteen longs, even on time64.
struct UsageRecord
{
    std::array<u8, 18 * 8> bytes{};
    usize width;
    bool big;

    void put(usize word, u64 value)
    {
        for (usize i = 0; i < width; ++i)
        {
            bytes[word * width + i] = static_cast<u8>(value >> (8 * (big ? width - 1 - i : i)));
        }
    }

    void usage(sched::CpuUsage time)
    {
        put(0, time.user / 1000000000);
        put(1, time.user % 1000000000 / 1000);
        put(2, time.system / 1000000000);
        put(3, time.system % 1000000000 / 1000);
    }

    static constexpr u64 ticks(u64 ns)
    {
        return ns / 10000000;
    }

    void times(sched::CpuUsage self, sched::CpuUsage children)
    {
        put(0, ticks(self.user));
        put(1, ticks(self.system));
        put(2, ticks(children.user));
        put(3, ticks(children.system));
    }
};

template <Profile Target>
requires SupportedProfile<Target>
struct UsageCodec
{
    static constexpr usize index = static_cast<usize>(Target);
    static constexpr u32 getrusage = std::array<u32, 10>{77, 98, 165, 77, 165, 165, 165, 4077, 5096, 77}[index];
    static constexpr u32 times = std::array<u32, 10>{43, 100, 153, 43, 153, 153, 153, 4043, 5098, 43}[index];
};
} // namespace ok::abi::linux_user
