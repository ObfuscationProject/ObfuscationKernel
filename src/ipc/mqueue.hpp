#pragma once
#include "ok/sched/resources.hpp"
#include "ok/user/user.hpp"

namespace ok::sched
{
class SchedulerState;
} // namespace ok::sched

namespace ok::sched::mqueue
{
static_assert(smp::LockRank::ofd_table < smp::LockRank::mqueue && smp::LockRank::mqueue < smp::LockRank::page_pool);
using Lock = smp::FineLock<smp::LockRank::mqueue>;
inline constinit Lock lock{};
using Page = std::array<u8, FilePages::page_size>;

constexpr usize pages_for(usize bytes)
{
    return (bytes + sizeof(Page) - 1) / sizeof(Page);
}

inline constinit usize pages{};

#if defined(OK_ENABLE_TEST_POINTS) && !defined(OK_KERNEL_FREESTANDING)
inline constinit i32 fail_after = -1;
#endif

inline bool refuse_allocation()
{
#if defined(OK_ENABLE_TEST_POINTS) && !defined(OK_KERNEL_FREESTANDING)
    if (!fail_after)
    {
        return true;
    }
    if (fail_after > 0)
    {
        --fail_after;
    }
#endif
    return false;
}

template <class T>
T* allocate(FilePages* pool)
{
    if (pages >= total_bytes / sizeof(Page) || refuse_allocation())
    {
        return nullptr;
    }
    auto* result = acquire_file_page<T>(pool);
    if (result)
    {
        ++pages;
    }
    return result;
}

template <class T>
void release(FilePages* pool, T* pointer)
{
    if (pointer)
    {
        release_file_page(pool, pointer);
        --pages;
    }
}

template <usize Bytes>
struct Storage
{
    std::array<Page*, pages_for(Bytes)> blocks{};

    bool reserve(FilePages* pool, usize size)
    {
        for (usize i = 0; i < pages_for(size); ++i)
        {
            if (!(blocks[i] = allocate<Page>(pool)))
            {
                clear(pool);
                return false;
            }
        }
        return true;
    }

    void clear(FilePages* pool)
    {
        for (auto& block : blocks)
        {
            release(pool, std::exchange(block, nullptr));
        }
    }

    template <class Copy>
    bool transfer(usize start, usize length, Copy copy)
    {
        for (usize done = 0; done < length;)
        {
            const auto offset = (start + done) % sizeof(Page);
            const auto part = std::min(length - done, sizeof(Page) - offset);
            if (!copy(blocks[(start + done) / sizeof(Page)]->data() + offset, done, part))
            {
                return false;
            }
            done += part;
        }
        return true;
    }
};

struct Message
{
    u32 priority{};
    u16 length{}, slot{};
};

struct Cookie
{
    static constexpr usize size = 32;
    RouteDump::Packet* packet{};
    u16 description{invalid_description};
};

void deliver(SchedulerState&, Cookie, bool fired);

struct Queue
{
    const SchedulerState* scheduler{};
    FilePages* pool{};
    DesktopHandle handle{};
    FixedString<256> name{};

    struct Registration
    {
        const ProcessResources* owner{};
        u64 subscriber{}, value{};
        u32 notify{}, signal{};
        Cookie cookie{};
    } registration{};

    u32 uid{}, gid{}, creator{}, mode{}, maximum{}, size{}, count{}, bytes{}, opens{};
    Storage<msg_max * msgsize_max> storage{};
    std::array<Message, msg_max> order{};

    void push(Message message)
    {
        usize i = count++;
        while (i && order[i - 1].priority < message.priority)
        {
            order[i] = order[i - 1];
            --i;
        }
        order[i] = message;
        bytes += message.length;
    }

    void pop()
    {
        auto message = order[0];
        bytes -= message.length;
        --count;
        for (usize i = 0; i < count; ++i)
        {
            order[i] = order[i + 1];
        }
        order[count] = message;
    }

    usize charge() const
    {
        return (1 + pages_for(maximum * size)) * sizeof(Page);
    }
};

inline constinit std::array<Queue*, queues_max> table{};
inline constinit u32 generation{};

inline Queue* find(DesktopHandle handle)
{
    auto* q = handle.slot < table.size() ? table[handle.slot] : nullptr;
    return q && q->handle == handle ? q : nullptr;
}

inline u16 readiness(DesktopHandle handle)
{
    const Lock::Guard hold(lock);
    const auto* q = find(handle);
    return q ? ((q->count ? 1 : 0) | (q->count < q->maximum ? 4 : 0)) : 8;
}

inline void reclaim(Queue& q)
{
    if (q.opens || q.name.size())
    {
        return;
    }
    // A hosted scheduler may be discarded with live registrations.
    if (q.registration.cookie.packet)
    {
        release_file_page(q.pool, q.registration.cookie.packet);
    }
    table[q.handle.slot] = nullptr;
    q.storage.clear(q.pool);
    release(q.pool, &q);
}

inline void close(DesktopHandle handle, bool rollback = false)
{
    const Lock::Guard guard(lock);
    if (auto* q = find(handle))
    {
        if (rollback)
        {
            q->name.clear();
        }
        --q->opens;
        reclaim(*q);
    }
}

inline void drain(const SchedulerState* owner)
{
    const Lock::Guard hold(lock);
    for (auto* q : table)
    {
        if (q && q->scheduler == owner && !q->opens)
        {
            q->name.clear();
            reclaim(*q);
        }
    }
}

inline u64 reserved(u32 uid)
{
    u64 charge{};
    for (const auto* q : table)
    {
        if (q && q->creator == uid)
        {
            charge += q->charge();
        }
    }
    return charge;
}

inline i64 open(
    const SchedulerState* scheduler,
    FilePages* pool,
    const user::Credentials& credentials,
    const user::GroupList& groups,
    const FixedString<256>& name,
    u32 access,
    bool create,
    bool exclusive,
    u32 mode,
    i64 maximum,
    i64 size,
    u64 limit,
    DesktopHandle& handle,
    bool& created
)
{
    const Lock::Guard guard(lock);
    usize vacant = table.size();

    for (usize i = 0; i < table.size(); ++i)
    {
        auto* q = table[i];
        if (!q)
        {
            vacant = i;
            continue;
        }
        if (q->scheduler != scheduler)
        {
            continue;
        }
        if (q->name.view() != name.view())
        {
            continue;
        }
        if (create && exclusive)
        {
            return -17;
        }
        const auto shift = credentials.euid == q->uid                                ? 6
                           : (credentials.egid == q->gid || groups.contains(q->gid)) ? 3
                                                                                     : 0;
        const u32 needed = access == 0 ? 4 : access == 1 ? 2 : 6;
        if (credentials.euid && ((q->mode >> shift) & needed) != needed)
        {
            return -13;
        }
        ++q->opens;
        handle = q->handle;
        return 0;
    }
    if (!create)
    {
        return -2;
    }
    if (maximum <= 0 || size <= 0 || maximum > static_cast<i64>(msg_max) || size > static_cast<i64>(msgsize_max))
    {
        return -22;
    }
    if (vacant == table.size() || generation == ~u32{})
    {
        return -28;
    }
    if (reserved(credentials.uid) + (1 + pages_for(maximum * size)) * sizeof(Page) > limit)
    {
        return -24;
    }
    auto* q = allocate<Queue>(pool);
    if (!q)
    {
        return -12;
    }
    if (!q->storage.reserve(pool, maximum * size))
    {
        release(pool, q);
        return -12;
    }
    q->scheduler = scheduler;
    q->pool = pool;
    q->name = name;
    q->creator = credentials.uid;
    q->uid = credentials.euid;
    q->gid = credentials.egid;
    q->mode = mode;
    q->opens = 1;
    q->maximum = maximum;
    q->size = size;
    for (u16 i = 0; i < maximum; ++i)
    {
        q->order[i].slot = i;
    }
    q->handle = {DesktopKind::mqueue, static_cast<u16>(vacant), ++generation};
    handle = q->handle;
    created = true;
    table[vacant] = q;
    return 0;
}

inline i64 unlink(const SchedulerState* scheduler, std::string_view name, u32 uid)
{
    const Lock::Guard guard(lock);
    for (auto* q : table)
    {
        if (!q || q->scheduler != scheduler || q->name.view() != name)
        {
            continue;
        }
        if (uid && uid != q->uid)
        {
            return -1;
        }
        q->name.clear();
        reclaim(*q);
        return 0;
    }
    return -2;
}
} // namespace ok::sched::mqueue
