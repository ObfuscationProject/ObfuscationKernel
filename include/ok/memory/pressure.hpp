#pragma once

#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>

namespace ok::memory
{
#ifdef OK_MEMORY_PRESSURE
constexpr bool pressure_enabled = true;
#else
constexpr bool pressure_enabled = false;
#endif

struct Watermarks
{
    usize low{}, high{};

    static constexpr Watermarks for_frames(usize total)
    {
        const usize low = total < 128 ? 1 : total / 128;
        return {low, low * 2};
    }

    constexpr bool needed(usize available, bool active) const
    {
        return available < (active ? high : low);
    }
};

struct OomPolicy
{
    i16 adjustment{}, floor{};
    bool killed{};
    i32 score{};
    usize pages{};

    Status adjust(i32 value, bool privileged)
    {
        if (value < -1000 || value > 1000)
        {
            return Status::invalid_argument("oom_score_adj is outside -1000..1000");
        }
        if (!privileged && value < floor)
        {
            return Status::permission("cannot lower privileged memory protection floor");
        }
        adjustment = static_cast<i16>(value);
        if (privileged)
        {
            floor = adjustment;
        }
        return {};
    }
};

struct Victim
{
    u64 pid{};
    usize pages{};
    i32 score{};
    u8 tier{};

    void consider(u64 id, usize used, usize capacity, const OomPolicy& policy, u8 protection)
    {
        if (id <= 1 || !used || !capacity || policy.adjustment == -1000 || policy.killed)
        {
            return;
        }
        const i32 points = static_cast<i32>(used >= capacity ? 1000 : u64{used} * 1000 / capacity) + policy.adjustment;
        if (!pid || protection < tier || (protection == tier && (points > score || (points == score && id > pid))))
        {
            *this = {id, used, points, protection};
        }
    }
};

struct StallSample
{
    u64 microseconds{};
    std::array<u32, 3> percent_hundredths{};
};

// Integrate the union of overlapping waits. Bucket boundaries are monotonic seconds.
class MemoryStalls
{
    using Lock = smp::FineLock<smp::LockRank::frame>;
    static constexpr u64 second = 1'000'000'000;

public:
    void transition(u64 now, bool begin)
    {
        const Lock::Guard guard(lock_);
        advance(now);
        if (begin)
        {
            ++waiting_;
        }
        else if (waiting_)
        {
            --waiting_;
        }
    }

    StallSample sample(u64 now)
    {
        const Lock::Guard guard(lock_);
        advance(now);
        StallSample out{total_ / 1000};
        u64 sum{};
        for (usize i = 0; i < 300; ++i)
        {
            sum += recent_[(last_ / second + 300 - i) % 300];
            if (i == 9 || i == 59 || i == 299)
            {
                out.percent_hundredths
                    [i == 9    ? 0
                     : i == 59 ? 1
                               : 2] = static_cast<u32>(sum * 10000 / ((i + 1) * second));
            }
        }
        return out;
    }

private:
    void advance(u64 now)
    {
        if (now <= last_)
        {
            return;
        }
        if (waiting_)
        {
            total_ += now - last_;
        }
        if (now - last_ >= 300 * second)
        {
            recent_.fill(0);
            last_ = (now / second - 299) * second;
        }
        while (last_ < now)
        {
            const auto edge = (last_ / second + 1) * second;
            const auto end = edge > now || edge < last_ ? now : edge;
            if (waiting_)
            {
                recent_[last_ / second % 300] += static_cast<u32>(end - last_);
            }
            last_ = end;
            if (end == edge)
            {
                recent_[end / second % 300] = 0;
            }
        }
    }

    Lock lock_{};
    u64 total_{}, last_{};
    usize waiting_{};
    std::array<u32, 300> recent_{};
};

inline constinit MemoryStalls memory_stalls{};

struct PressureCounters
{
    std::atomic<u32> cached{}, dirty{}, stolen{}, packed{}, zero{}, bins{}, restored{}, kills{}, scanned{};
    std::atomic<bool> writeback{}, urgent{};
};
} // namespace ok::memory
