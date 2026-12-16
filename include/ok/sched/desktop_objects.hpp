#pragma once
// Descriptor-backed objects of the Linux desktop ABI (docs/modules/desktop-abi.md):
// epoll instances, eventfd counters and flock advisory locks. They are table
// state of the open file descriptions: SchedulerState keeps one DesktopObjects
// and touches it only under ofd_table, so a description's last release can
// retire its object and purge its epoll registrations and locks in the same
// locked phase that frees the slot. This header is a plain table; it takes no
// lock and wakes nobody.
#include "ok/core/types.hpp"
#include <array>

namespace ok::sched
{
enum class DesktopKind : u8 { none, epoll, eventfd };

struct DesktopHandle
{
    DesktopKind kind{DesktopKind::none};
    u16 slot{};
    u32 generation{};
    [[nodiscard]] explicit operator bool() const { return kind != DesktopKind::none && generation; }
    bool operator==(const DesktopHandle &) const = default;
};

inline constexpr usize max_epoll_objects = 16;
inline constexpr usize max_epoll_entries = 32; // max_process_fds: one registration per descriptor.
inline constexpr usize max_eventfd_objects = 32;
inline constexpr usize max_flock_entries = 64;
inline constexpr u64 eventfd_counter_max = 0xfffffffffffffffeULL;

// One epoll registration (Linux keys it by file and descriptor number).
struct EpollEntry
{
    u16 description{0xffffu};
    i32 fd{-1};
    u32 events{};   // Linux EPOLL* bits as registered.
    u64 data{};     // epoll_data, returned verbatim.
    bool disabled{}; // EPOLLONESHOT after its report, until EPOLL_CTL_MOD.
};
struct EpollObject
{
    bool used{};
    u32 generation{};
    usize count{};
    std::array<EpollEntry, max_epoll_entries> entries{};
};
struct EventfdObject
{
    bool used{};
    u32 generation{};
    u64 counter{};
    bool semaphore{};
};
// A flock lock, owned by an open description (Linux: by the open file).
struct FlockEntry
{
    u64 key{};       // The locked file's identity.
    u16 owner{0xffffu};
    bool exclusive{};
};

class DesktopObjects final
{
  public:
    Result<DesktopHandle> create(DesktopKind kind, u64 initial = 0, bool semaphore = false)
    {
        if (next_generation_ == ~u32{0}) return Status::overflow("desktop object generation exhausted");
        if (kind == DesktopKind::epoll)
        {
            for (usize slot = 0; slot < epolls_.size(); ++slot)
                if (!epolls_[slot].used)
                {
                    epolls_[slot] = {};
                    epolls_[slot].used = true;
                    epolls_[slot].generation = next_generation_++;
                    return DesktopHandle{kind, static_cast<u16>(slot), epolls_[slot].generation};
                }
            return Status::system_file_limit("epoll instance table is full");
        }
        if (kind == DesktopKind::eventfd)
        {
            if (initial > eventfd_counter_max) return Status::invalid_argument("eventfd initial value out of range");
            for (usize slot = 0; slot < eventfds_.size(); ++slot)
                if (!eventfds_[slot].used)
                {
                    eventfds_[slot] = {true, next_generation_++, initial, semaphore};
                    return DesktopHandle{kind, static_cast<u16>(slot), eventfds_[slot].generation};
                }
            return Status::system_file_limit("eventfd table is full");
        }
        return Status::invalid_argument("unknown desktop object kind");
    }
    void release(DesktopHandle handle)
    {
        if (auto *object = epoll(handle)) *object = {};
        else if (auto *counter = eventfd(handle)) *counter = {};
    }
    [[nodiscard]] EpollObject *epoll(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::epoll && handle.slot < epolls_.size() && epolls_[handle.slot].used &&
            epolls_[handle.slot].generation == handle.generation ? &epolls_[handle.slot] : nullptr;
    }
    [[nodiscard]] EventfdObject *eventfd(DesktopHandle handle)
    {
        return handle.kind == DesktopKind::eventfd && handle.slot < eventfds_.size() && eventfds_[handle.slot].used &&
            eventfds_[handle.slot].generation == handle.generation ? &eventfds_[handle.slot] : nullptr;
    }
    [[nodiscard]] const EventfdObject *eventfd(DesktopHandle handle) const
    {
        return const_cast<DesktopObjects *>(this)->eventfd(handle);
    }
    // A description's last release: Linux drops a closed file from every
    // epoll set and releases its locks. Returns the keys whose locks went.
    usize purge_description(u16 description, std::array<u64, max_flock_entries> &released_keys)
    {
        for (auto &object : epolls_)
        {
            if (!object.used) continue;
            for (usize index = 0; index < object.count;)
            {
                if (object.entries[index].description == description) remove_entry(object, index);
                else ++index;
            }
        }
        usize released = 0;
        for (auto &entry : flocks_)
            if (entry.owner == description)
            {
                released_keys[released++] = entry.key;
                entry = {};
            }
        return released;
    }
    static void remove_entry(EpollObject &object, usize index)
    {
        for (usize next = index + 1; next < object.count; ++next) object.entries[next - 1] = object.entries[next];
        object.entries[--object.count] = {};
    }
    // flock: `operation` 1 shared, 2 exclusive, 8 unlock. A conflicting lock
    // of another owner is would_block; the caller parks or reports EAGAIN.
    Status flock(u64 key, u16 owner, u32 operation, bool &released)
    {
        released = false;
        FlockEntry *own = nullptr;
        for (auto &entry : flocks_)
            if (entry.owner == owner && entry.key == key && owner != 0xffffu) own = &entry;
        if (operation == 8)
        {
            if (own) { *own = {}; released = true; }
            return {};
        }
        const bool exclusive = operation == 2;
        for (const auto &entry : flocks_)
            if (entry.owner != 0xffffu && entry.key == key && entry.owner != owner && (exclusive || entry.exclusive))
                return Status::would_block("flock conflicts with another open file's lock");
        if (own)
        {
            released = own->exclusive && !exclusive; // A downgrade admits shared waiters.
            own->exclusive = exclusive;
            return {};
        }
        for (auto &entry : flocks_)
            if (entry.owner == 0xffffu)
            {
                entry = {key, owner, exclusive};
                return {};
            }
        return Status::no_memory("flock table is full");
    }
    [[nodiscard]] usize flock_count() const
    {
        usize count = 0;
        for (const auto &entry : flocks_) count += entry.owner != 0xffffu;
        return count;
    }
    [[nodiscard]] usize live_objects() const
    {
        usize count = 0;
        for (const auto &object : epolls_) count += object.used;
        for (const auto &object : eventfds_) count += object.used;
        return count;
    }

  private:
    std::array<EpollObject, max_epoll_objects> epolls_{};
    std::array<EventfdObject, max_eventfd_objects> eventfds_{};
    std::array<FlockEntry, max_flock_entries> flocks_{};
    u32 next_generation_{1};
};

// Wait channel keys (ThreadWaitReason::device_read; display nodes use keys
// below 2^16): an eventfd's readers and pollers, and a flock key's waiters.
[[nodiscard]] constexpr u64 eventfd_wait_key(DesktopHandle handle)
{
    return 0x4500000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}
[[nodiscard]] constexpr u64 flock_wait_key(u64 key)
{
    return 0x4600000000000000ULL | (key & 0x00ffffffffffffffULL);
}
} // namespace ok::sched
