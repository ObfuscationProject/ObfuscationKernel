#pragma once
#include "ok/sched/wait_registration.hpp"
#include "ok/smp/lock.hpp"
#include "ok/user/native_shared_file_handle.hpp"
#include "ok/user/user.hpp"

namespace ok::ipc::sysv
{
struct Limits
{
    static constexpr usize page = 4096, segment_pages = 32768, shmmni = 16, attachments = 128;
    static constexpr usize semmsl = 32, semmni = 16, semmns = semmsl * semmni, semopm = 32, undo = 128;
    static constexpr i32 semvmx = 32767;
    static constexpr usize msgmax = 2048, msgmnb = 8192, msgmni = 16, messages = 64, waiters = 32;
};

struct ShmLimits
{
    usize shmmax{}, shmall{}, per_uid{};

    static constexpr ShmLimits from_pool(usize user_pages)
    {
        const auto maximum = user_pages / 4 < Limits::segment_pages ? user_pages / 4 : Limits::segment_pages;
        const auto total = maximum * Limits::shmmni;
        return {maximum * Limits::page, user_pages / 2 < total ? user_pages / 2 : total, user_pages / 3};
    }
};

enum class Kind : u8
{
    shm,
    sem,
    msg
};

struct Actor
{
    u64 pid{};
    u32 uid{}, gid{};
    const user::GroupList* groups{};

    bool privileged{uid == user::root_uid};
    u32 real_uid{uid};

    bool member(u32 id) const
    {
        return gid == id || (groups && groups->contains(id));
    }
};

struct Permission
{
    i32 key{}, id{};
    u32 uid{}, gid{}, cuid{}, cgid{}, mode{};
    u64 change{};

    bool owns(Actor a) const
    {
        return a.privileged || a.uid == uid || a.uid == cuid;
    }

    bool permits(Actor a, u32 want) const
    {
        const auto shift = a.uid == uid || a.uid == cuid ? 6 : a.member(gid) || a.member(cgid) ? 3 : 0;
        return a.privileged || ((mode >> shift) & want) == want;
    }
};

struct Segment : Permission
{
    user::native::SharedFileHandle file{};
    usize bytes{}, attached{}, pending{}, resident{};
    u32 charged_uid{};
    u64 creator{}, last{}, attach_time{}, detach_time{};

    bool removed() const
    {
        return mode & 01000;
    }

    usize pages() const
    {
        return (bytes + Limits::page - 1) / Limits::page;
    }
};

struct Attachment
{
    const void* space{};
    uptr base{};
    u64 pid{};
    i32 id{};
    std::array<u64, Limits::segment_pages / 64> present{};

    bool mapped(usize i) const
    {
        return present[i / 64] & (u64{1} << (i % 64));
    }
};

struct Set : Permission
{
    usize count{};
    u64 operation{};
    std::array<u16, Limits::semmsl> values{};
    std::array<u32, Limits::semmsl> pids{};
};

struct Adjustment
{
    u64 pid{};
    i32 id{};
    std::array<i32, Limits::semmsl> deltas{};
};

struct Queue : Permission
{
    usize bytes{}, count{}, limit{Limits::msgmnb};
    u64 sent{}, received{}, sender{}, receiver{};
};

struct Payload
{
    i64 type{};
    usize size{};
    std::array<u8, Limits::msgmax> data{};
};

struct Message
{
    i32 queue{};
    u64 order{};
    Payload payload{};
};

struct Change
{
    u16 number{};
    i16 delta{};
    u16 flags{};
};
enum class Action : u8
{
    alter,
    send,
    receive
};

struct Request
{
    Action action{};
    i32 id{};
    u64 pid{};
    u32 flags{};
    usize count{};
    std::array<Change, Limits::semopm> changes{};
    Payload payload{};
    uptr output{};
    u64 deadline{};
};

struct Waiter
{
    sched::WaitTicket ticket{};
    u64 order{};
    Request request{};
    usize blocked{};
    bool done{};
    i64 result{};
};

// 0x53 and 0x54 are the file request channels, 0x57 message queue readiness.
inline constexpr u64 wait_prefix = u64{0x56} << 56;

constexpr bool wait_key(u64 key)
{
    return key >> 56 == wait_prefix >> 56;
}

inline constexpr i64 blocked = -4096;
inline constexpr u32 nowait = 04000, undo_flag = 010000, noerror = 010000, except = 020000, copy = 040000;

template <class Object, usize N>
struct Table
{
    std::array<Object, N> slots{};
    std::array<u16, N> generations{};

    Object* find(i32 id)
    {
        const auto index = static_cast<u32>(id) & 0x7fff;
        return id > 0 && index < N && slots[index].id == id ? &slots[index] : nullptr;
    }

    template <class Init>
    i64 get(Actor a, i32 key, u32 flags, u64 time, Init init)
    {
        usize free = N;
        for (usize i = 0; i < N; ++i)
        {
            auto& entry = slots[i];
            if (!entry.id)
            {
                if (free == N)
                {
                    free = i;
                }
                continue;
            }
            if (!key || entry.key != key)
            {
                continue;
            }
            if ((flags & 03000) == 03000)
            {
                return -17;
            }
            const auto access = (flags | flags >> 3 | flags >> 6) & 7;
            if (!entry.permits(a, access))
            {
                return -13;
            }
            const auto error = init(entry, false);
            return error ? error : entry.id;
        }
        if (key && !(flags & 01000))
        {
            return -2;
        }
        if (free == N)
        {
            return -28;
        }
        auto& slot = slots[free];
        slot = {};
        const auto error = init(slot, true);
        if (error)
        {
            return error;
        }
        auto& generation = generations[free];
        generation = static_cast<u16>(generation % 65535 + 1);
        slot.id = static_cast<i32>((static_cast<u32>(generation) << 15) | free);
        slot.key = key;
        slot.uid = slot.cuid = a.uid;
        slot.gid = slot.cgid = a.gid;
        slot.mode = flags & 0777;
        slot.change = time;
        return slot.id;
    }

    i32 highest() const
    {
        for (usize i = N; i > 0; --i)
        {
            if (slots[i - 1].id)
            {
                return static_cast<i32>(i - 1);
            }
        }
        return 0;
    }
};

struct Service
{
    using Lock = smp::FineLock<smp::LockRank::sysv>;
    Lock lock{};
    Table<Segment, Limits::shmmni> segments{};
    Table<Set, Limits::semmni> sets{};
    Table<Queue, Limits::msgmni> queues{};
    std::array<Attachment, Limits::attachments> mappings{};
    std::array<Message, Limits::messages> messages{};
    std::array<Waiter, Limits::waiters> waits{};
    std::array<Adjustment, Limits::undo> adjustments{};
    ShmLimits limits{};
    usize pages{};
    u64 order{};

    i64 semget(Actor a, i32 key, i32 n, u32 flags, u64 time)
    {
        if (n < 0 || static_cast<usize>(n) > Limits::semmsl)
        {
            return -22;
        }
        return sets.get(
            a,
            key,
            flags,
            time,
            [&](Set& s, bool create)
            {
                if (create)
                {
                    s.count = n;
                }
                return !s.count || static_cast<usize>(n) > s.count ? -22 : 0;
            }
        );
    }

    i64 msgget(Actor a, i32 key, u32 flags, u64 time)
    {
        return queues.get(a, key, flags, time, [](Queue&, bool) { return 0; });
    }

    template <class Files>
    i64 shmget(Actor a, i32 key, usize size, u32 flags, u64 time, Files& files)
    {
        if (flags & 04000)
        {
            return -95; // No huge pages.
        }
        if (size > limits.shmmax)
        {
            return -22;
        }
        return segments.get(
            a,
            key,
            flags,
            time,
            [&](Segment& s, bool create)
            {
                if (!create)
                {
                    return size > s.bytes ? -22 : 0;
                }
                if (!size)
                {
                    return -22;
                }
                s.bytes = size;
                if (s.pages() > limits.shmall - pages)
                {
                    return -28;
                }
                usize charged{};
                for (const auto& segment : segments.slots)
                {
                    if (segment.id && segment.charged_uid == a.real_uid)
                    {
                        charged += segment.pages();
                    }
                }
                if (charged + s.pages() > limits.per_uid)
                {
                    return -28;
                }
                s.charged_uid = a.real_uid;
                auto reservation = files.reserve("sysv", a.uid, a.gid);
                if (!reservation)
                {
                    return -12;
                }
                auto file = reservation.value().publish();
                if (!file)
                {
                    return -12;
                }
                if (!files.initialize_segment(file.value(), s.pages()))
                {
                    static_cast<void>(files.release_description(file.value()));
                    return -12;
                }
                s.file = file.value();
                s.creator = a.pid;
                pages += s.pages();
                return 0;
            }
        );
    }

    template <class Files>
    void reap(Segment& s, Files& files)
    {
        if (s.removed() && !s.attached && !s.pending)
        {
            // The shared-file ledger retains any refused frame retirement.
            static_cast<void>(files.release_description(s.file));
            pages -= s.pages();
            s = {};
        }
    }

    Attachment* reserve(Segment& s)
    {
        for (auto& m : mappings)
        {
            if (!m.id)
            {
                m.id = s.id;
                ++s.pending;
                return &m;
            }
        }
        return nullptr;
    }

    void attach(Attachment& m, Segment& s, const void* space, uptr base, u64 pid, u64 time)
    {
        m.space = space;
        m.base = base;
        m.pid = pid;
        const auto count = s.pages();
        for (usize i = 0; i < count / 64; ++i)
        {
            m.present[i] = ~u64{};
        }
        if (count % 64)
        {
            m.present[count / 64] = (u64{1} << (count % 64)) - 1;
        }
        --s.pending;
        ++s.attached;
        s.attach_time = time;
        s.last = pid;
    }

    template <class Files>
    void unmap(const void* space, uptr address, usize size, u64 pid, u64 time, Files& files)
    {
        // A segment owns at least one page through its final detach.
        if (!pages)
        {
            return;
        }
        for (auto& m : mappings)
        {
#ifdef OK_SYSV_UNMAP_VISIT
            OK_SYSV_UNMAP_VISIT();
#endif
            if (!m.id || m.space != space)
            {
                continue;
            }
            auto& s = *segments.find(m.id);
            if (size)
            {
                const auto count = s.pages();
                if (address >= m.base + count * Limits::page || address + size <= m.base)
                {
                    continue;
                }
                const auto first = address > m.base ? (address - m.base) / Limits::page : 0;
                const auto end = (address + size - m.base) / Limits::page;
                for (usize i = first; i < count && i < end; ++i)
                {
                    m.present[i / 64] &= ~(u64{1} << (i % 64));
                }
                bool remaining = false;
                for (usize i = 0; i < (count + 63) / 64; ++i)
                {
                    remaining |= m.present[i] != 0;
                }
                if (remaining)
                {
                    continue;
                }
            }
            s.last = pid ? pid : m.pid;
            m = {};
            --s.attached;
            s.detach_time = time;
            reap(s, files);
        }
    }

    bool inherit(const void* parent, const void* child, u64 pid, u64 time)
    {
        usize need{}, free{};
        for (auto& m : mappings)
        {
            need += m.id && m.space == parent;
            free += !m.id;
        }
        if (need > free)
        {
            return false;
        }
        for (auto& m : mappings)
        {
            if (m.id && m.space == parent)
            {
                auto& s = *segments.find(m.id);
                auto* inherited = reserve(s);
                *inherited = m;
                inherited->space = child;
                inherited->pid = pid;
                --s.pending;
                ++s.attached;
                s.last = pid;
                s.attach_time = time;
            }
        }
        return true;
    }

    void clear_undo(i32 id, i32 number = -1)
    {
        for (auto& row : adjustments)
        {
            if (row.id == id)
            {
                if (number < 0)
                {
                    row = {};
                }
                else
                {
                    row.deltas[number] = 0;
                    bool any{};
                    for (auto d : row.deltas)
                    {
                        any |= d != 0;
                    }
                    if (!any)
                    {
                        row = {};
                    }
                }
            }
        }
    }

    // Try against private values so even repeated references are atomic.
    i64 alter(Request& r, usize& index, u64 time, bool commit)
    {
        auto* set = sets.find(r.id);
        if (!set)
        {
            return -43;
        }
        auto values = set->values;
        Adjustment* saved = nullptr;
        Adjustment* free = nullptr;
        for (auto& row : adjustments)
        {
            if (row.id == r.id && row.pid == r.pid)
            {
                saved = &row;
            }
            if (!row.id)
            {
                free = &row;
            }
        }
        Adjustment next = saved ? *saved : Adjustment{r.pid, r.id};
        for (index = 0; index < r.count; ++index)
        {
            const auto [number, delta, flags] = r.changes[index];
            if (number >= set->count)
            {
                return -27;
            }
            const i32 value = values[number] + delta;
            if (delta == 0 ? value != 0 : value < 0)
            {
                return flags & nowait ? -11 : blocked;
            }
            if (value > Limits::semvmx)
            {
                return -34;
            }
            values[number] = static_cast<u16>(value);
            if (flags & undo_flag)
            {
                auto& d = next.deltas[number];
                d -= delta;
                if (d < -Limits::semvmx || d > Limits::semvmx)
                {
                    return -34;
                }
            }
        }
        bool needed{};
        for (auto d : next.deltas)
        {
            needed |= d != 0;
        }
        if (needed && !saved && !free)
        {
            return -12;
        }
        if (!commit)
        {
            return 0;
        }
        if (needed)
        {
            *(saved ? saved : free) = next;
        }
        else if (saved)
        {
            *saved = {};
        }
        set->values = values;
        set->operation = time;
        for (usize i = 0; i < r.count; ++i)
        {
            set->pids[r.changes[i].number] = r.pid;
        }
        return 0;
    }

    i64 message(Request& r, u64 time, bool commit)
    {
        auto* q = queues.find(r.id);
        if (!q)
        {
            return -43;
        }
        if (r.action == Action::send)
        {
            if (r.payload.size + q->bytes > q->limit || q->count >= q->limit)
            {
                return r.flags & nowait ? -11 : blocked;
            }
            for (auto& m : messages)
            {
                if (!m.queue)
                {
                    if (commit)
                    {
                        m.queue = r.id;
                        m.order = ++order;
                        m.payload = r.payload;
                        q->bytes += m.payload.size;
                        ++q->count;
                        q->sent = time;
                        q->sender = r.pid;
                    }
                    return 0;
                }
            }
            return -12;
        }
        Message* selected = nullptr;
        const auto type = r.payload.type;
        const bool copying = r.flags & copy;
        if (copying && (!(r.flags & nowait) || (r.flags & except)))
        {
            return -22;
        }
        if (copying)
        {
            u64 cursor{};
            if (type < 0 || static_cast<u64>(type) >= q->count)
            {
                return -42;
            }
            for (i64 n = 0; n <= type; ++n)
            {
                selected = nullptr;
                for (auto& m : messages)
                {
                    if (m.queue == r.id && m.order > cursor && (!selected || m.order < selected->order))
                    {
                        selected = &m;
                    }
                }
                cursor = selected->order;
            }
        }
        else
        {
            for (auto& m : messages)
            {
                if (m.queue != r.id)
                {
                    continue;
                }
                const auto t = m.payload.type;
                if (type > 0 && ((type == t) == bool(r.flags & except)))
                {
                    continue;
                }
                if (type < 0 && static_cast<u64>(t) > 0 - static_cast<u64>(type))
                {
                    continue;
                }
                if (!selected || (type < 0 && t < selected->payload.type)
                    || ((type >= 0 || t == selected->payload.type) && m.order < selected->order))
                {
                    selected = &m;
                }
            }
        }
        if (!selected)
        {
            return r.flags & nowait ? -42 : blocked;
        }
        if (selected->payload.size > r.count && !(r.flags & noerror))
        {
            return -7;
        }
        const auto size = selected->payload.size < r.count ? selected->payload.size : r.count;
        if (commit)
        {
            r.payload = selected->payload;
            r.payload.size = size;
            if (!copying)
            {
                q->bytes -= selected->payload.size;
                --q->count;
                q->receiver = r.pid;
                q->received = time;
                selected->queue = 0;
            }
        }
        return static_cast<i64>(size);
    }

    i64 attempt(Request& r, usize& index, u64 time, bool commit)
    {
        return r.action == Action::alter ? alter(r, index, time, commit) : message(r, time, commit);
    }

    Waiter* waiter(u64 pid, u64 tid)
    {
        for (auto& w : waits)
        {
            if (w.order && w.ticket.owner == pid && w.ticket.thread == tid)
            {
                return &w;
            }
        }
        return nullptr;
    }

    template <typename Retire>
    void cancel(u64 pid, u64 tid, Retire retire)
    {
        for (auto& w : waits)
        {
            if (w.order && w.ticket.owner == pid && (!tid || w.ticket.thread == tid))
            {
                if (!w.done)
                {
                    retire(w.ticket);
                }
                w.order = 0;
            }
        }
    }

    void cancel(u64 pid, u64 tid = 0)
    {
        cancel(pid, tid, [](sched::WaitTicket) {});
    }

    template <class Wake>
    void pump(u64 time, Wake wake)
    {
        // Oldest satisfiable request first. A successful vector may unblock
        // an older zero-wait or a sender on the same queue.
        for (;;)
        {
            Waiter* best = nullptr;
            for (auto& w : waits)
            {
                if (!w.order || w.done || (best && w.order >= best->order))
                {
                    continue;
                }
                if (attempt(w.request, w.blocked, time, false) != blocked)
                {
                    best = &w;
                }
            }
            if (!best)
            {
                return;
            }
            if (!wake(best->ticket))
            {
                best->done = true;
                best->result = -11;
                continue;
            }
            best->result = attempt(best->request, best->blocked, time, true);
            best->done = true;
        }
    }

    void exit(u64 pid, u64 time)
    {
        cancel(pid);
        for (auto& row : adjustments)
        {
            if (row.id && row.pid == pid)
            {
                if (auto* set = sets.find(row.id))
                {
                    for (usize i = 0; i < set->count; ++i)
                    {
                        if (row.deltas[i])
                        {
                            const i32 next = set->values[i] + row.deltas[i];
                            set->values[i] = next < 0 ? 0 : next > Limits::semvmx ? Limits::semvmx : next;
                            set->pids[i] = pid;
                        }
                    }
                    set->operation = time;
                }
                row = {};
            }
        }
    }
};

inline constinit Service objects{};
} // namespace ok::ipc::sysv
