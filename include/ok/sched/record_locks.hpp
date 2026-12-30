#pragma once

#include "ok/sched/resources.hpp"
#include "ok/sched/wait_registration.hpp"

namespace ok::sched
{
struct RecordLock
{
    static constexpr u64 ofd_pid = ~u64{};
    u64 key{}, pid{};
    const void* owner{};
    i64 first{}, last{};
    u16 type{2};
    u32 uid{};

    bool conflicts(const RecordLock& other) const
    {
        return owner != other.owner && key == other.key && (type == 1 || other.type == 1) && first <= other.last
               && other.first <= last;
    }
};

inline constexpr u64 record_wait_key(u64 key)
{
    return 0x4900000000000000ULL | (key & 0x00ffffffffffffffULL);
}

// A replacement may split both ends. Build it off to the side so ENOLCK
// leaves all existing intervals intact. Serialized by ofd_table.
class RecordLocks
{
public:
    static constexpr usize limit = 128;
    static constexpr usize reserved = limit / 4;

    struct Wait
    {
        WaitTicket ticket{};
        RecordLock request{};
    };

    bool empty() const
    {
        return !count_;
    }

    RecordLock conflict(const RecordLock& request) const
    {
        RecordLock result{};
        for (usize i = 0; i < count_; ++i)
        {
            if (locks_[i].conflicts(request) && (!result.owner || locks_[i].first < result.first))
            {
                result = locks_[i];
            }
        }
        return result;
    }

    bool replace(RecordLock request, usize capacity = limit, u32 uid = 0)
    {
        usize n{}, charged{};
        request.uid = uid;
        auto add = [&](RecordLock value)
        {
            if (n == limit)
            {
                return false;
            }
            charged += value.uid == uid;
            scratch_[n++] = value;
            return true;
        };
        for (usize i = 0; i < count_; ++i)
        {
            auto held = locks_[i];
            if (held.key != request.key || held.owner != request.owner)
            {
                if (!add(held))
                {
                    return false;
                }
                continue;
            }
            if (held.type == request.type && held.first - 1 <= request.last && request.first - 1 <= held.last)
            {
                request.uid = held.uid;
                if (held.first < request.first)
                {
                    request.first = held.first;
                }
                if (held.last > request.last)
                {
                    request.last = held.last;
                }
                continue;
            }
            if (held.first > request.last || held.last < request.first)
            {
                if (!add(held))
                {
                    return false;
                }
                continue;
            }
            // Reuse the charge of a wholly replaced interval, even if
            // another UID now holds this description through SCM_RIGHTS.
            if (held.first >= request.first && held.last <= request.last)
            {
                request.uid = held.uid;
            }
            if (held.first < request.first)
            {
                auto left = held;
                left.last = request.first - 1;
                if (!add(left))
                {
                    return false;
                }
            }
            if (held.last > request.last)
            {
                if (held.first < request.first)
                {
                    // The extra half of a split belongs to the caller's budget.
                    held.uid = uid;
                }
                held.first = request.last + 1;
                if (!add(held))
                {
                    return false;
                }
            }
        }
        if (request.type != 2 && !add(request))
        {
            return false;
        }
        if (n > count_ && (n > capacity || (uid && charged > locks_per_uid)))
        {
            return false;
        }
        for (usize i = 0; i < n; ++i)
        {
            locks_[i] = scratch_[i];
        }
        count_ = n;
        return true;
    }

    template <class Owner>
    bool close(const Owner& owner, u64 key)
    {
        usize kept{};
        for (usize i = 0; i < count_; ++i)
        {
            if (locks_[i].owner != &owner || locks_[i].key != key)
            {
                locks_[kept++] = locks_[i];
            }
        }
        const bool released = kept != count_;
        count_ = kept;
        return released;
    }

    // Follow every conflicting owner, including multiple readers. A thread
    // interrupted since it registered no longer contributes an edge.
    template <class Pending>
    bool cycle(const RecordLock& request, Pending pending)
    {
        std::array<const void*, limit + 1> reached{};
        usize total = 1;
        reached[0] = request.owner;
        for (auto& wait : waits)
        {
            if (wait.request.owner && !pending(wait.ticket))
            {
                wait = {};
            }
        }
        if (request.pid == RecordLock::ofd_pid)
        {
            return false; // OFD waits do not participate in deadlock detection.
        }
        auto visit = [&](const RecordLock& wanted)
        {
            for (usize i = 0; i < count_; ++i)
            {
                if (locks_[i].pid != RecordLock::ofd_pid && locks_[i].conflicts(wanted))
                {
                    auto owner = locks_[i].owner;
                    if (owner == request.owner)
                    {
                        return true;
                    }
                    usize j{};
                    while (j < total && reached[j] != owner)
                    {
                        ++j;
                    }
                    if (j == total)
                    {
                        reached[total++] = owner;
                    }
                }
            }
            return false;
        };
        if (visit(request))
        {
            return true;
        }
        for (usize i = 1; i < total; ++i)
        {
            for (const auto& wait : waits)
            {
                if (wait.request.owner == reached[i] && visit(wait.request))
                {
                    return true;
                }
            }
        }
        return false;
    }

    std::array<Wait, limit> waits{};

private:
    usize count_{};
    std::array<RecordLock, limit> locks_{}, scratch_{};
};
} // namespace ok::sched
