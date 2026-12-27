#pragma once
// Descriptor-backed objects of the Linux desktop ABI (docs/modules/desktop-abi.md):
// epoll instances, eventfd counters, timerfd timers, signalfd masks and flock
// advisory locks. They are table
// state of the open file descriptions: SchedulerState keeps one DesktopObjects
// and touches it only under ofd_table, so a description's last release can
// retire its object and purge its epoll registrations and locks in the same
// locked phase that frees the slot. This header is a plain table; it takes no
// lock and wakes nobody.
#include "ok/core/types.hpp"
#include "ok/sched/signal_mask.hpp"

#include <array>

namespace ok::sched
{
enum class DesktopKind : u8
{
    none,
    epoll,
    eventfd,
    timerfd,
    signalfd
};

struct DesktopHandle
{
    DesktopKind kind{DesktopKind::none};
    u16 slot{};
    u32 generation{};

    [[nodiscard]] explicit operator bool() const
    {
        return kind != DesktopKind::none && generation;
    }

    bool operator==(const DesktopHandle&) const = default;
};

inline constexpr usize max_epoll_objects = 16;
inline constexpr usize max_epoll_entries = 64; // max_process_fds: one registration per descriptor.
inline constexpr usize max_eventfd_objects = 32;
inline constexpr usize max_flock_entries = 64;
inline constexpr usize system_flock_entries = max_flock_entries / 4;
inline constexpr usize locks_per_uid = 32;
inline constexpr usize max_timerfd_objects = 64; // One per window: a client repeats keys with it.
inline constexpr usize max_signalfd_objects = 16;
inline constexpr u64 eventfd_counter_max = 0xfffffffffffffffeULL;
// Linux EP_MAX_NESTS: a chain of instances has at most four links. poll() of
// its first instance evaluates one level more than epoll_wait() there.
inline constexpr usize max_epoll_nesting = 4;
inline constexpr usize max_epoll_depth = max_epoll_nesting + 1;

// Bit 63 distinguishes a recorded edge from an unreported registration.
inline constexpr u64 epoll_edge_valid = u64{1} << 63;

// One epoll registration (Linux keys it by file and descriptor number).
struct EpollEntry
{
    u16 description{0xffffu};
    i32 fd{-1};
    u32 events{};    // Linux EPOLL* bits as registered.
    bool disabled{}; // EPOLLONESHOT after its report, until EPOLL_CTL_MOD.
    u64 data{};      // epoll_data, returned verbatim.
    u64 edge{};      // Last reported stamp with epoll_edge_valid set.
};

struct EpollObject
{
    bool used{};
    u16 description{0xffffu};
    u32 generation{};
    u32 revision{}; // Registration changes and descendant expirations: new edges.
    u32 retired{};  // Entries reported or closed: an owner's copy is stale, no new edge.
    usize count{};
    std::array<EpollEntry, max_epoll_entries> entries{};

    // What a parked owner compares its registrations with.
    [[nodiscard]] u32 snapshot() const
    {
        return revision + retired;
    }
};

struct EventfdObject
{
    bool used{};
    u32 generation{};
    u64 counter{};
    bool semaphore{};
};

// A timerfd: times are monotonic nanoseconds (CLOCK_MONOTONIC and
// CLOCK_BOOTTIME run on the monotonic clock; a CLOCK_REALTIME timer takes
// relative times only). Expirations are accounted lazily by expire().
struct TimerfdObject
{
    bool used{};
    u32 generation{};
    i32 clock{};
    u64 next{};        // Next expiration; 0 disarmed.
    u64 interval{};    // 0: one-shot.
    u64 expirations{}; // Unread expirations.
    u64 total{};       // Every expiration ever: the EPOLLET stamp.

    bool expire(u64 now)
    {
        if (!next || now < next)
        {
            return false;
        }
        u64 count = 1;
        if (interval)
        {
            count += (now - next) / interval;
            next += count * interval;
        }
        else
        {
            next = 0;
        }
        expirations += count;
        total += count;
        return true;
    }
};

struct SignalfdObject
{
    bool used{};
    u32 generation{};
    SignalMask mask{};
};

// A flock lock, owned by an open description (Linux: by the open file).
struct FlockEntry
{
    u64 key{}; // The locked file's identity.
    u16 owner{0xffffu};
    bool exclusive{};
    u32 uid{};
};

class DesktopObjects final
{
public:
    Result<DesktopHandle> create(DesktopKind kind, u64 initial = 0, bool semaphore = false)
    {
        if (next_generation_ == ~u32{0})
        {
            return Status::overflow("desktop object generation exhausted");
        }
        if (kind == DesktopKind::epoll)
        {
            for (usize slot = 0; slot < epolls_.size(); ++slot)
            {
                if (!epolls_[slot].used)
                {
                    epolls_[slot] = {};
                    epolls_[slot].used = true;
                    epolls_[slot].generation = next_generation_++;
                    return DesktopHandle{kind, static_cast<u16>(slot), epolls_[slot].generation};
                }
            }
            return Status::system_file_limit("epoll instance table is full");
        }
        if (kind == DesktopKind::eventfd)
        {
            if (initial > eventfd_counter_max)
            {
                return Status::invalid_argument("eventfd initial value out of range");
            }
            for (usize slot = 0; slot < eventfds_.size(); ++slot)
            {
                if (!eventfds_[slot].used)
                {
                    eventfds_[slot] = {true, next_generation_++, initial, semaphore};
                    return DesktopHandle{kind, static_cast<u16>(slot), eventfds_[slot].generation};
                }
            }
            return Status::system_file_limit("eventfd table is full");
        }
        if (kind == DesktopKind::timerfd)
        {
            for (usize slot = 0; slot < timerfds_.size(); ++slot)
            {
                if (!timerfds_[slot].used)
                {
                    timerfds_[slot] = {};
                    timerfds_[slot].used = true;
                    timerfds_[slot].generation = next_generation_++;
                    timerfds_[slot].clock = static_cast<i32>(initial);
                    return DesktopHandle{kind, static_cast<u16>(slot), timerfds_[slot].generation};
                }
            }
            return Status::system_file_limit("timerfd table is full");
        }
        if (kind == DesktopKind::signalfd)
        {
            for (usize slot = 0; slot < signalfds_.size(); ++slot)
            {
                if (!signalfds_[slot].used)
                {
                    signalfds_[slot] = {};
                    signalfds_[slot].used = true;
                    signalfds_[slot].generation = next_generation_++;
                    return DesktopHandle{kind, static_cast<u16>(slot), signalfds_[slot].generation};
                }
            }
            return Status::system_file_limit("signalfd table is full");
        }
        return Status::invalid_argument("unknown desktop object kind");
    }

    void release(DesktopHandle handle)
    {
        if (auto* object = epoll(handle))
        {
            *object = {};
        }
        else if (auto* counter = eventfd(handle))
        {
            *counter = {};
        }
        else if (auto* timer = timerfd(handle))
        {
            *timer = {};
        }
        else if (auto* signals = signalfd(handle))
        {
            *signals = {};
        }
    }

    [[nodiscard]] TimerfdObject* timerfd(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::timerfd && handle.slot < timerfds_.size() && timerfds_[handle.slot].used
                       && timerfds_[handle.slot].generation == handle.generation
                   ? &timerfds_[handle.slot]
                   : nullptr;
    }

    [[nodiscard]] SignalfdObject* signalfd(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::signalfd && handle.slot < signalfds_.size() && signalfds_[handle.slot].used
                       && signalfds_[handle.slot].generation == handle.generation
                   ? &signalfds_[handle.slot]
                   : nullptr;
    }

    [[nodiscard]] EpollObject* epoll(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::epoll && handle.slot < epolls_.size() && epolls_[handle.slot].used
                       && epolls_[handle.slot].generation == handle.generation
                   ? &epolls_[handle.slot]
                   : nullptr;
    }

    // Whether the instance in slot `parent` may watch the one in `child`
    // (Linux ep_loop_check): no loop, and the longest chain through the new
    // link within max_epoll_nesting, whichever end was built first.
    // `slot_of` maps a description to its instance, or to max_epoll_objects.
    template <class SlotOf>
    [[nodiscard]] bool nesting_allowed(usize parent, usize child, SlotOf&& slot_of) const
    {
        static_assert(max_epoll_objects <= 16);
        if (parent >= max_epoll_objects || child >= max_epoll_objects)
        {
            return false;
        }
        std::array<u16, max_epoll_objects> below{}, above{};
        for (usize slot = 0; slot < epolls_.size(); ++slot)
        {
            for (usize i = 0; epolls_[slot].used && i < epolls_[slot].count; ++i)
            {
                if (const usize watched = slot_of(epolls_[slot].entries[i].description); watched < max_epoll_objects)
                {
                    below[slot] = static_cast<u16>(below[slot] | (1u << watched));
                    above[watched] = static_cast<u16>(above[watched] | (1u << slot));
                }
            }
        }
        // The links from `start` to the far end, or past the limit when the
        // chain is too long or meets the other instance.
        const auto links = [](const auto& edges, usize start, usize other)
        {
            u16 level = static_cast<u16>(1u << start);
            for (usize count = 0; count <= max_epoll_nesting; ++count)
            {
                if (level & (1u << other))
                {
                    break;
                }
                u16 next = 0;
                for (usize slot = 0; slot < max_epoll_objects; ++slot)
                {
                    next = static_cast<u16>(next | ((level >> slot) & 1 ? edges[slot] : 0));
                }
                if (!next)
                {
                    return count;
                }
                level = next;
            }
            return max_epoll_nesting;
        };
        return links(above, parent, child) + 1 + links(below, child, parent) <= max_epoll_nesting;
    }

    [[nodiscard]] EventfdObject* eventfd(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::eventfd && handle.slot < eventfds_.size() && eventfds_[handle.slot].used
                       && eventfds_[handle.slot].generation == handle.generation
                   ? &eventfds_[handle.slot]
                   : nullptr;
    }

    [[nodiscard]] const EventfdObject* eventfd(DesktopHandle handle) const
    {
        return const_cast<DesktopObjects*>(this)->eventfd(handle);
    }

    void expire(u16 description, TimerfdObject& timer, u64 now)
    {
        if (timer.expire(now))
        {
            notify_parents(description);
        }
    }

    void changed(EpollObject& object)
    {
        ++object.revision;
        notify_parents(object.description);
    }

    // A description's last release: Linux drops a closed file from every
    // epoll set and releases its locks. Returns the keys whose locks went.
    usize purge_description(u16 description, std::array<u64, max_flock_entries>& released_keys)
    {
        for (auto& object : epolls_)
        {
            if (!object.used)
            {
                continue;
            }
            for (usize index = 0; index < object.count;)
            {
                if (object.entries[index].description == description)
                {
                    remove_entry(object, index);
                    ++object.retired;
                }
                else
                {
                    ++index;
                }
            }
        }
        usize released = 0;
        for (auto& entry : flocks_)
        {
            if (entry.owner == description)
            {
                released_keys[released++] = entry.key;
                entry = {};
            }
        }
        return released;
    }

    static void remove_entry(EpollObject& object, usize index)
    {
        for (usize next = index + 1; next < object.count; ++next)
        {
            object.entries[next - 1] = object.entries[next];
        }
        object.entries[--object.count] = {};
    }

    // flock: `operation` 1 shared, 2 exclusive, 8 unlock. A conflicting lock
    // of another owner is would_block; the caller parks or reports EAGAIN.
    Status flock(u64 key, u16 owner, u32 operation, bool& released, usize capacity = max_flock_entries, u32 uid = 0)
    {
        released = false;
        usize charged{};
        FlockEntry* own = nullptr;
        for (auto& entry : flocks_)
        {
            charged += entry.owner != 0xffffu && entry.uid == uid;
            if (entry.owner == owner && entry.key == key && owner != 0xffffu)
            {
                own = &entry;
            }
        }
        if (operation == 8)
        {
            if (own)
            {
                *own = {};
                released = true;
            }
            return {};
        }
        const bool exclusive = operation == 2;
        for (const auto& entry : flocks_)
        {
            if (entry.owner != 0xffffu && entry.key == key && entry.owner != owner && (exclusive || entry.exclusive))
            {
                // Linux drops the shared lock before a conflicting upgrade.
                if (own)
                {
                    *own = {};
                    released = true;
                }
                return Status::would_block("flock conflicts with another open file's lock");
            }
        }
        if (own)
        {
            released = own->exclusive && !exclusive; // A downgrade admits shared waiters.
            own->exclusive = exclusive;
            return {};
        }
        if (uid && charged >= locks_per_uid)
        {
            return Status::no_memory("flock user limit");
        }
        for (usize i = 0; i < capacity; ++i)
        {
            auto& entry = flocks_[i];
            if (entry.owner == 0xffffu)
            {
                entry = {key, owner, exclusive, uid};
                return {};
            }
        }
        return Status::no_memory("flock table is full");
    }

    [[nodiscard]] usize flock_count() const
    {
        usize count = 0;
        for (const auto& entry : flocks_)
        {
            count += entry.owner != 0xffffu;
        }
        return count;
    }

    [[nodiscard]] usize live_objects() const
    {
        usize count = 0;
        for (const auto& object : epolls_)
        {
            count += object.used;
        }
        for (const auto& object : eventfds_)
        {
            count += object.used;
        }
        for (const auto& object : timerfds_)
        {
            count += object.used;
        }
        for (const auto& object : signalfds_)
        {
            count += object.used;
        }
        return count;
    }

private:
    // Visit each ancestor once even if several paths lead to the same file.
    void notify_parents(u16 description)
    {
        std::array<u16, max_epoll_objects + 1> pending{description};
        std::array<bool, max_epoll_objects> seen{};
        usize end = 1;
        for (usize next = 0; next < end; ++next)
        {
            for (usize slot = 0; slot < epolls_.size(); ++slot)
            {
                auto& parent = epolls_[slot];
                if (!parent.used || seen[slot])
                {
                    continue;
                }
                for (usize i = 0; i < parent.count; ++i)
                {
                    const auto& entry = parent.entries[i];
                    if (!entry.disabled && entry.description == pending[next])
                    {
                        ++parent.revision;
                        seen[slot] = true;
                        pending[end++] = parent.description;
                        break;
                    }
                }
            }
        }
    }

    std::array<EpollObject, max_epoll_objects> epolls_{};
    std::array<EventfdObject, max_eventfd_objects> eventfds_{};
    std::array<TimerfdObject, max_timerfd_objects> timerfds_{};
    std::array<SignalfdObject, max_signalfd_objects> signalfds_{};
    std::array<FlockEntry, max_flock_entries> flocks_{};
    u32 next_generation_{1};
};

// Wait channel keys (ThreadWaitReason::device_read; display nodes use keys
// below 2^16). A control operation wakes even an empty epoll instance.
[[nodiscard]] constexpr u64 epoll_wait_key(DesktopHandle handle)
{
    return 0x4a00000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}

[[nodiscard]] constexpr u64 eventfd_wait_key(DesktopHandle handle)
{
    return 0x4500000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}

[[nodiscard]] constexpr u64 flock_wait_key(u64 key)
{
    return 0x4600000000000000ULL | (key & 0x00ffffffffffffffULL);
}

// A timerfd's readers and pollers: settime wakes it (expirations come from
// the deadline the waiter armed); a signalfd's readers re-evaluate on a timer.
[[nodiscard]] constexpr u64 timerfd_wait_key(DesktopHandle handle)
{
    return 0x4700000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}

[[nodiscard]] constexpr u64 signalfd_wait_key(DesktopHandle handle)
{
    return 0x4800000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}
} // namespace ok::sched
