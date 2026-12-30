#pragma once
// Descriptor-backed objects of the Linux desktop ABI (docs/modules/desktop-abi.md):
// epoll instances, eventfd counters, timerfd timers, signalfd masks and flock
// advisory locks. They are table
// state of the open file descriptions: SchedulerState keeps one DesktopObjects
// and touches it only under ofd_table, so a description's last release can
// retire its object and purge its epoll registrations and locks in the same
// locked phase that frees the slot. This header is a plain table; it takes no
// lock and wakes nobody.
#include "ok/core/lowest_bit.hpp"
#include "ok/core/types.hpp"
#include "ok/sched/file_limits.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/sched/signal_mask.hpp"

#include <array>
#include <atomic>
#include <bit>

namespace ok::sched
{
enum class DesktopKind : u8
{
    none,
    epoll,
    eventfd,
    timerfd,
    signalfd,
    inotify,
    mqueue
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

inline constexpr usize max_epoll_objects = 32;              // Event queues use up to 24 (user/runtime/event_queue.cpp).
inline constexpr usize max_epoll_entries = max_process_fds; // max_process_fds: one registration per descriptor.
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
    u64 edge{};      // Producer serial, or the last delivered stamp on the scan list.
};

// Stable nodes have separate order, lookup and watched-description chains.
struct EpollObject;

// One pair of channel links per watched description, shared by every alias.
struct EpollChannel
{
    EpollChannel *next{}, **back{};
    u64 key{};
    u16 description{};
    u8 reason{};

    void detach()
    {
        if (back)
        {
            *back = next;
            if (next)
            {
                next->back = back;
            }
            back = nullptr;
        }
    }
};

struct EpollSource
{
    std::array<EpollChannel, 2> channels{};
    usize registrations{};

    void detach()
    {
        for (auto& link : channels)
        {
            link.detach();
        }
    }
};

struct EpollRegistration
{
    EpollEntry entry{};
    EpollObject* owner{};
    EpollRegistration *reverse{}, **back{}, *collision{}, **bucket{};
    u64 order{};
    EpollSource* source{};
    u64 turn{};
    u32 modification{};
    u16 index{}, previous{}, next{};
    u16 before{0xffff}, after{0xffff};
    bool scan{};
    bool waiting{};
    u8 timer{0xff}, child{0xff};
};

struct EpollTicket
{
    u64 order{};
    u32 modification{};
    u16 index{};
    bool scan{};
    u8 instance{};
    u32 generation{};
};

struct EpollCursor
{
    u64 after{};
    u16 last{0xffff};
    bool more{};
    bool delivery{};
    bool scan_only{};
    u64 cutoff{};
    u16 ready{0xffff}, scan{0xffff};
    u32 generation{};
};

#ifdef OK_HOSTED_LOCK_MODEL
inline thread_local usize epoll_node_visits{}, epoll_deadline_steps{};
#endif

struct EpollObject
{
    static constexpr u16 none = 0xffff;
    static constexpr usize width = 32;

    struct Page
    {
        std::array<EpollRegistration, width> nodes{};
        u32 free{~u32{0}};
        FilePages* pool{};
    };

    bool used{};
    u16 description{0xffffu};
    u32 generation{};
    u32 revision{}; // Registration changes and descendant expirations: new edges.
    u32 retired{};  // Entries reported or closed: an owner's copy is stale, no new edge.
    usize count{};
    u16 head{none}, tail{none};

    struct List
    {
        u16 first{none}, last{none};
    };

    List ready{}, scan_list{};

    struct Timer
    {
        u64 deadline{}, serial{};
        List quiet{};
        u16 description{none}, enabled{};
        bool wall{};
    };

    std::array<Timer, max_timerfd_objects> timers{};
    // A leaf holds slot + 1. Updating one timer touches six ancestors per clock.
    static_assert(std::has_single_bit(max_timerfd_objects) && max_timerfd_objects < 255);
    std::array<std::array<u8, 2 * max_timerfd_objects>, 2> winners{};
    std::array<u16, max_epoll_objects> children{};

    u16 earliest(bool wall) const
    {
        const auto winner = winners[wall][1];
        return winner ? timers[winner - 1].description : none;
    }

    void update(u8 slot, bool wall, bool armed)
    {
        auto& tree = winners[wall];
        usize i = max_timerfd_objects + slot;
        tree[i] = armed ? slot + 1 : 0;
        while ((i /= 2))
        {
#ifdef OK_HOSTED_LOCK_MODEL
            ++epoll_deadline_steps;
#endif
            const auto a = tree[2 * i], b = tree[2 * i + 1];
            tree[i] = !b || (a && timers[a - 1].deadline <= timers[b - 1].deadline) ? a : b;
        }
    }

    void schedule(u8 slot, u64 deadline, bool wall)
    {
        auto& timer = timers[slot];
        if (timer.deadline && (timer.wall != wall || !deadline))
        {
            update(slot, timer.wall, false);
        }
        timer.deadline = deadline;
        timer.wall = wall;
        if (deadline)
        {
            update(slot, wall, true);
        }
    }

    void disable(EpollRegistration& node)
    {
        if (node.child != 0xff)
        {
            --children[node.child];
            node.child = 0xff;
        }
        if (node.timer != 0xff)
        {
            if (!--timers[node.timer].enabled)
            {
                schedule(node.timer, 0, false);
            }
            node.timer = 0xff;
        }
    }

    u64 edge(const EpollRegistration& node) const
    {
        return node.timer == 0xff ? node.entry.edge : timers[node.timer].serial;
    }

    bool quiet(const EpollRegistration& node) const
    {
        return node.waiting && node.entry.edge == edge(node);
    }

    // Quiet aliases already form a chain. Reserve their turns together and
    // number the successors as the waiter visits or removes each predecessor.
    void expire(u8 slot)
    {
        auto& timer = timers[slot];
        ++timer.serial;
        if (auto* first = at(timer.quiet.first))
        {
            first->turn = turns + 1;
            turns += max_epoll_entries;
            first->before = ready.last;
            if (auto* last = at(ready.last))
            {
                last->after = first->index;
            }
            else
            {
                ready.first = first->index;
            }
            ready.last = timer.quiet.last;
            timer.quiet = {};
        }
    }

    void rest(EpollRegistration& node)
    {
        if (node.timer != 0xff && (node.entry.events & (1 | 0x40)) && !node.entry.disabled)
        {
            auto& timer = timers[node.timer];
            node.entry.edge = timer.serial;
            node.waiting = true;
            auto& list = timer.quiet;
            node.after = list.first;
            if (auto* first = at(list.first))
            {
                first->before = node.index;
            }
            else
            {
                list.last = node.index;
            }
            list.first = node.index;
        }
    }

    u64 turns{};
    u64 sequence{};
    std::array<Page*, (max_epoll_entries + width - 1) / width> pages{};
    std::array<EpollRegistration*, 64> buckets{};

    // Not a private base: hosted tests that open private members would turn
    // the type into an aggregate over it.
    EpollObject() = default;
    EpollObject(const EpollObject&) = delete;
    EpollObject& operator=(const EpollObject&) = delete;

    ~EpollObject()
    {
        for (auto* p : pages)
        {
            if (p)
            {
                release_file_page(p->pool, p);
            }
        }
    }

    EpollRegistration* at(u16 id) const
    {
#ifdef OK_HOSTED_LOCK_MODEL
        ++epoll_node_visits;
#endif
        auto* page = id < max_epoll_entries ? pages[id / width] : nullptr;
        return page && !(page->free & (1u << (id % width))) ? &page->nodes[id % width] : nullptr;
    }

    EpollRegistration* current(EpollTicket ticket) const
    {
        auto* node = at(ticket.index);
        return generation == ticket.generation && node && node->order == ticket.order
                       && node->modification == ticket.modification && !node->entry.disabled
                   ? node
                   : nullptr;
    }

    auto& bucket(u16 target, i32 fd)
    {
        // Descriptors made in pairs advance both numbers evenly; the product
        // spreads them over the buckets.
        return buckets[((target * 31u + static_cast<u32>(fd)) * 0x9e3779b1u >> 16) % buckets.size()];
    }

    EpollRegistration* find(u16 target, i32 fd)
    {
        for (auto* p = bucket(target, fd); p; p = p->collision)
        {
            if (p->entry.description == target && p->entry.fd == fd)
            {
                return p;
            }
        }
        return nullptr;
    }

    Status add(FilePages* pool, EpollRegistration*& reverse, EpollEntry entry)
    {
        usize i = pages.size();
        for (usize slot = 0; slot < pages.size(); ++slot)
        {
            auto* page = pages[slot];
            if (!page)
            {
                if (i == pages.size())
                {
                    i = slot;
                }
            }
            else if (page->free && slot * width + lowest_bit(page->free) < max_epoll_entries)
            {
                i = slot;
                break;
            }
        }
        if (i == pages.size())
        {
            return Status::no_space("epoll instance registration table is full");
        }
        auto*& page = pages[i];
        if (!page)
        {
            page = acquire_file_page<Page>(pool);
            if (!page)
            {
                return Status::no_memory("epoll page unavailable");
            }
            page->pool = pool;
        }
        const usize bit = lowest_bit(page->free);
        page->free &= page->free - 1;
        auto& node = page->nodes[bit];
        auto& chain = bucket(entry.description, entry.fd);
        node = {
            entry,
            this,
            reverse,
            &reverse,
            chain,
            &chain,
            ++sequence,
            nullptr,
            0,
            0,
            static_cast<u16>(i * width + bit),
            tail,
            none
        };
        if (chain)
        {
            chain->bucket = &node.collision;
        }
        if (reverse)
        {
            reverse->back = &node.reverse;
        }
        chain = reverse = &node;
        if (tail == none)
        {
            head = node.index;
        }
        else
        {
            at(tail)->next = node.index;
        }
        tail = node.index;
        ++count;
        return {};
    }

    void queue(EpollRegistration& node)
    {
        if (node.turn || node.entry.disabled)
        {
            return;
        }
        auto& list = node.scan ? scan_list : ready;
        node.turn = ++turns;
        node.before = list.last;
        if (auto* tail = at(list.last))
        {
            tail->after = node.index;
        }
        else
        {
            list.first = node.index;
        }
        list.last = node.index;
    }

    EpollRegistration* successor(const EpollRegistration& node) const
    {
        auto* next = at(node.after);
        if (node.turn && next && !next->turn)
        {
            next->turn = node.turn + 1;
        }
        return next;
    }

    void unlink(EpollRegistration& node)
    {
        if (!node.turn && !node.waiting)
        {
            return;
        }
        auto& list = quiet(node) ? timers[node.timer].quiet : node.scan ? scan_list : ready;
        if (auto* previous = at(node.before))
        {
            previous->after = node.after;
        }
        else
        {
            list.first = node.after;
        }
        if (auto* next = successor(node))
        {
            next->before = node.before;
        }
        else
        {
            list.last = node.before;
        }
        node.waiting = false;
        node.turn = 0;
        node.before = node.after = none;
    }

    // Merge in service order. Later announcements and requeues belong to the next pass.
    EpollRegistration* candidate(EpollCursor& cursor) const
    {
        if (!cursor.cutoff)
        {
            cursor.cutoff = turns;
            cursor.ready = cursor.scan_only ? none : ready.first;
            cursor.scan = scan_list.first;
        }
        const auto advance = [&](u16& index, const List& list)
        {
            auto* next = at(index);
            if (index != none
                && (!next || !next->turn || next->turn <= cursor.after || next->turn > cursor.cutoff
                    || next->scan != (&list == &scan_list)))
            {
                // Deletion or reuse between batches invalidated a saved successor.
                next = at(list.first);
                while (next && next->turn <= cursor.after)
                {
                    next = successor(*next);
                }
            }
            index = next && next->turn <= cursor.cutoff ? next->index : none;
            return at(index);
        };
        auto* r = advance(cursor.ready, ready);
        auto* s = advance(cursor.scan, scan_list);
        if (r && (!s || r->turn < s->turn))
        {
            if (r->timer != 0xff)
            {
                successor(*r);
            }
            return r;
        }
        return s;
    }

    void remove(EpollRegistration& node)
    {
        *node.back = node.reverse;
        if (node.reverse)
        {
            node.reverse->back = node.back;
        }
        *node.bucket = node.collision;
        if (node.collision)
        {
            node.collision->bucket = node.bucket;
        }
        if (node.previous == none)
        {
            head = node.next;
        }
        else
        {
            at(node.previous)->next = node.next;
        }
        if (node.next == none)
        {
            tail = node.previous;
        }
        else
        {
            at(node.next)->previous = node.previous;
        }
        unlink(node);
        disable(node);
        if (node.source && !--node.source->registrations)
        {
            node.source->detach();
        }
        --count;
        auto*& page = pages[node.index / width];
        page->free |= 1u << (node.index % width);
        if (page->free == ~u32{0})
        {
            release_file_page(page->pool, page);
            page = nullptr;
        }
    }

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
    mutable u32 readiness{};

    // Pollers holding the file can sample both bits without reading a torn counter.
    void publish()
    {
        const u32 mask = (counter != 0) | ((counter < eventfd_counter_max) << 1);
        std::atomic_ref<u32>{readiness}.store(mask, std::memory_order_release);
    }
};

// Absolute realtime settings keep their wall deadline across clock steps.
struct TimerfdTime
{
    u64 monotonic;
    u64 wall;

    constexpr TimerfdTime(u64 now, u64 epoch = 0)
        : monotonic(now)
        , wall(epoch)
    {
    }
};

struct TimerfdObject
{
    bool used{};
    u32 generation{};
    i32 clock{};
    bool realtime{};

    [[nodiscard]] u64 now(TimerfdTime sample) const
    {
        return realtime ? sample.wall : sample.monotonic;
    }

    [[nodiscard]] u64 deadline(TimerfdTime sample) const
    {
        if (!next || !realtime)
        {
            return next;
        }
        const auto left = next > sample.wall ? next - sample.wall : 0;
        return left > ~u64{0} - sample.monotonic ? ~u64{0} : sample.monotonic + left;
    }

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
            next = count > (~u64{0} - next) / interval ? 0 : next + count * interval;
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
                    epolls_[slot].description = EpollObject::none;
                    epolls_[slot].revision = epolls_[slot].retired = 0;
                    epolls_[slot].sequence = epolls_[slot].turns = 0;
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
                    eventfds_[slot].publish();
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
            while (object->head != EpollObject::none)
            {
                object->remove(*object->at(object->head));
            }
            object->used = false;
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

    [[nodiscard]] DesktopHandle wall_timer(usize slot) const
    {
        const auto& t = timerfds_[slot];
        return t.used && t.realtime && t.next
                   ? DesktopHandle{DesktopKind::timerfd, static_cast<u16>(slot), t.generation}
                   : DesktopHandle{};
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

    template <class Visit>
    void timer_sets(u8 slot, Visit visit)
    {
        for (u8 i = 0; i < epolls_.size(); ++i)
        {
            auto& set = epolls_[i];
            if (set.used && set.timers[slot].enabled)
            {
                visit(set, i);
            }
        }
    }

    void expired(u32 parents)
    {
        notify_parents(parents);
    }

    void changed(EpollObject& object)
    {
        notify_parents(1u << (&object - epolls_.data()));
    }

    // A description's last release: Linux drops a closed file from every
    // epoll set and releases its locks. Returns the keys whose locks went.
    usize purge_description(
        u16 description,
        EpollRegistration*& watches,
        std::array<u64, max_flock_entries>& released_keys
    )
    {
        while (watches)
        {
            ++watches->owner->retired;
            watches->owner->remove(*watches);
        }
        usize released = 0;
        for (auto& entry : flocks_)
        {
            if (entry.owner == description)
            {
                released_keys[released++] = entry.key;
                entry = {};
                --flock_count_;
            }
        }
        return released;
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
                --flock_count_;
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
                    --flock_count_;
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
                ++flock_count_;
                return {};
            }
        }
        return Status::no_memory("flock table is full");
    }

    [[nodiscard]] usize flock_count() const
    {
        return flock_count_;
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
    void notify_parents(u32 pending)
    {
        u32 seen = pending;
        while (pending)
        {
            const auto child = lowest_bit(pending);
            pending &= pending - 1;
            ++epolls_[child].revision;
            for (usize i = 0; i < epolls_.size(); ++i)
            {
                const auto bit = 1u << i;
                if (!(seen & bit) && epolls_[i].children[child])
                {
                    seen |= bit;
                    pending |= bit;
                }
            }
        }
    }

    std::array<EpollObject, max_epoll_objects> epolls_{};
    std::array<EventfdObject, max_eventfd_objects> eventfds_{};
    std::array<TimerfdObject, max_timerfd_objects> timerfds_{};
    std::array<SignalfdObject, max_signalfd_objects> signalfds_{};
    std::array<FlockEntry, max_flock_entries> flocks_{};
    usize flock_count_{};
    u32 next_generation_{1};
};

// Wait channel keys (ThreadWaitReason::device_read; display nodes use keys
// below 2^16). A control operation wakes even an empty epoll instance.
[[nodiscard]] constexpr u64 epoll_wait_key(DesktopHandle handle)
{
    return 0x4a00000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
}

constexpr u64 mqueue_wait_key(DesktopHandle handle, bool output)
{
    return 0x5700000000000000ULL | (u64{handle.generation} << 16) | (u64{output} << 15) | handle.slot;
}

inline constexpr u64 mqueue_block_key = 0x5100000000000000ULL, mqueue_timed_key = mqueue_block_key + 1;

[[nodiscard]] constexpr u64 inotify_wait_key(DesktopHandle handle)
{
    return 0x4e00000000000000ULL | (u64{handle.generation} << 16) | handle.slot;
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
