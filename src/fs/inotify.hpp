#pragma once
#include "ok/core/lowest_bit.hpp"
#include "ok/fs/notice.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/sched/owed_wakes.hpp"
#include "ok/sched/resources.hpp"
#include "ok/smp/lock.hpp"
#include "path_metrics.hpp"

namespace ok::fs::notify
{
using Handle = sched::DesktopHandle;
using Lock = smp::FineLock<smp::LockRank::inotify>;
inline constexpr usize max_instances = 128, max_watches = 8192, max_events = 64;
inline constexpr usize slots = 256;

// Instances, watches and unread events live in kernel object pages. All of
// them together may take a quarter of the reserve that user pages never
// touch, one user half of that, and instances half of a user's share.
struct Limits
{
    usize pages, user_pages, instances;
};

inline Limits limits(const sched::FilePages* pool)
{
    const auto pages = pool ? pool->kernel_reserve_count() / 4 : usize{1024};
    return {pages, pages / 2, pages / 4 < max_instances ? pages / 4 : max_instances};
}

inline constexpr u32 overflow = 0x4000;

inline constexpr u32 access = 1, modify = 2, attrib = 4, close_write = 8, close_nowrite = 16, opened = 32,
                     moved_from = 64, moved_to = 128, created = 256, deleted = 512, delete_self = 1024,
                     move_self = 2048, events = 0xfff, unmount = 0x2000, ignored = 0x8000, onlydir = 0x01000000,
                     dont_follow = 0x02000000, excl_unlink = 0x04000000, mask_create = 0x10000000,
                     mask_add = 0x20000000, isdir = 0x40000000, oneshot = 0x80000000;

inline bool valid(u32 mask)
{
    return (mask & events) && (mask & (mask_create | mask_add)) != (mask_create | mask_add)
           && !(
               mask
               & ~(events | unmount | overflow | ignored | onlydir | dont_follow | excl_unlink | mask_create | mask_add
                   | isdir | oneshot)
           );
}

// Numbers survive provider cache eviction. FAT slots are stable until final release.
template <class Node, class Metadata>
Key identify(const Node& node, const Metadata& metadata)
{
    OK_PATH_COUNT(notify_keys);
    const auto number = metadata.attributes.inode;
    const auto* fs = node.filesystem_identity();
    return {fs ? fs : &node, number ? number : reinterpret_cast<uptr>(&node)};
}

struct Instance;

struct Watch
{
    Key key{};
    const void* vfs{};
    usize mount{};
    Instance* owner{};
    Watch* next{};
    u32 mask{};
    i32 wd{};
    bool numbered{}; // A fallback key contains a node address.
};

struct WatchPage
{
    WatchPage* next{};
    std::array<Watch, 56> marks{};
};

inline constinit std::array<Watch*, 1024> buckets{};
inline constinit std::atomic<u32> watches{};
inline constinit u64 detach_sequence{};

inline usize bucket_index(Key key)
{
    const auto address = reinterpret_cast<uptr>(key.filesystem);
    return (key.inode ^ (key.inode >> 10) ^ (address >> 4)) % buckets.size();
}

inline Watch*& bucket(Key key)
{
    return buckets[bucket_index(key)];
}

struct Event
{
    i32 wd{};
    u32 mask{}, cookie{}, length{};
    std::array<char, 256> name{};

    Event() = default;

    Event(i32 descriptor, u32 bits, u32 pair = 0, std::string_view child = {})
        : wd(descriptor)
        , mask(bits)
        , cookie(pair)
    {
        if (!child.empty())
        {
            if (child.size() >= name.size())
            {
                wd = -1;
                mask = overflow;
                cookie = 0;
                return;
            }
            length = (child.size() + 16) & ~15u;
            __builtin_memcpy(name.data(), child.data(), child.size());
        }
    }

    bool operator==(const Event& other) const
    {
        return wd == other.wd && mask == other.mask && cookie == other.cookie && length == other.length
               && !__builtin_memcmp(name.data(), other.name.data(), length);
    }

    usize size() const
    {
        return 16 + length;
    }

    void encode(std::array<std::byte, 272>& out, bool big) const
    {
        usize offset = 0;
        for (const auto word : {static_cast<u32>(wd), mask, cookie, length})
        {
            for (usize i = 0; i < 4; ++i)
            {
                out[offset++] = std::byte(word >> ((big ? 3 - i : i) * 8));
            }
        }
        __builtin_memcpy(out.data() + 16, name.data(), length);
    }
};

class Batch;

struct Record
{
    Event event{};
    const Batch* pending{};
    Record* next{};
};

struct EventPage
{
    EventPage* next{};
    std::array<Record, 14> records{};
};

struct Waker
{
    void* owner{};
    void (*wake)(void*, u64){};
    sched::OwedWakes* owed{};

    void operator()(Handle handle) const
    {
        if (wake)
        {
            wake(owner, sched::inotify_wait_key(handle));
        }
    }
};

// The first records and the loss marker share the instance's page, so a
// queue can always say that it lost something. Pages for more records come
// with the events and go back once the queue is empty.
struct Instance
{
    sched::FilePages* pool{};
    Waker waker{};
    Handle handle{};
    u32 uid{};
    WatchPage* marks{};
    EventPage* extra{};
    u32 count{};
    i32 last{};
    u32 pages{1};
    bool big{}, reading{}, contended{}, lost{};
    Record *head{}, *tail{}, *hidden{}, *idle{}; // Hidden starts the unpublished part.
    usize used{}, visible{}, bytes{};
    Record marker{};
    std::array<Record, 12> first{};

    Instance()
    {
        give(first);
    }

    void give(std::span<Record> records)
    {
        for (auto& record : records)
        {
            record.next = std::exchange(idle, &record);
        }
    }

    void append(Record& record, const Event& event, const Batch* batch)
    {
        record = {event, batch};
        (tail ? tail->next : head) = &record;
        tail = &record;
        if (!hidden)
        {
            hidden = &record;
        }
    }

    // Only a published record can be consumed.
    void consume()
    {
        auto& record = *head;
        head = record.next;
        --visible;
        bytes -= record.event.size();
        if (&record == &marker)
        {
            lost = false;
        }
        else
        {
            --used;
            record.next = std::exchange(idle, &record);
        }
        if (!head)
        {
            tail = nullptr;
            shrink();
        }
    }

    bool grow();
    void shrink();

    void destroy()
    {
        while (marks)
        {
            auto* page = marks;
            marks = marks->next;
            sched::release_file_page(pool, page);
        }
        while (extra)
        {
            auto* page = extra;
            extra = extra->next;
            sched::release_file_page(pool, page);
        }
        sched::release_file_page(pool, this);
    }
};

inline constinit Lock lock{};
inline constinit std::array<Instance*, slots> instances{};
inline constinit u32 generation{};
inline constinit usize charged{}; // Pages of all instances.

inline bool admit(const sched::FilePages* pool, u32 uid)
{
    const auto limit = limits(pool);
    usize own = 0;
    for (const auto* other : instances)
    {
        if (other && other->uid == uid)
        {
            own += other->pages;
        }
    }
    return charged < limit.pages && own < limit.user_pages;
}

template <class Page>
Page* take_page(Instance& item)
{
    if (!admit(item.pool, item.uid))
    {
        return nullptr;
    }
    OK_PATH_COUNT(notify_pages);
    auto* page = sched::acquire_file_page<Page>(item.pool);
    if (page)
    {
        ++item.pages;
        ++charged;
    }
    return page;
}

inline bool Instance::grow()
{
    auto* page = take_page<EventPage>(*this);
    if (page)
    {
        page->next = std::exchange(extra, page);
        give(page->records);
    }
    return page;
}

inline void Instance::shrink()
{
    if (!extra)
    {
        return;
    }
    idle = nullptr;
    give(first);
    while (extra)
    {
        auto* page = extra;
        extra = extra->next;
        sched::release_file_page(pool, page);
        --pages;
        --charged;
    }
}

// The table has the same slot lifetime as the canonical OFDs. A scan sets
// the slow bit before borrowing a pointer. Close withdraws the pointer before
// testing that bit, so the page cannot retire under a scanner. An open lists
// its alias before it can park and says so only once it succeeds.
struct Slot
{
    std::atomic<Alias*> alias{};
    std::atomic<bool> slow{};
};

inline constinit std::array<Slot, sched::max_open_descriptions> aliases{};
inline constinit std::array<std::atomic<u32>, (aliases.size() + 31) / 32> listed{};
inline constinit std::atomic<u32> filter{};
inline constinit std::array<u32, 32> references{};
inline constinit std::array<std::atomic<u32>, buckets.size()> candidates{};
inline constinit PathAlias* paths{};

// Moves and removals per parent, several parents to a count. The provider has
// changed its entry before the count, and the count precedes the search for
// aliases. A lookup that began at the same count and lists its alias either
// is found by that search or sees the count move, so its name is not stale
// unnoticed.
inline constinit std::array<std::atomic<u32>, 64> changes{};

inline auto& change_count(Key parent)
{
    return changes[bucket_index(parent) % changes.size()];
}

inline bool stale(const Alias& alias)
{
    return !alias.name.empty() && change_count(alias.parent).load() != alias.changes;
}

inline usize hash(Key key)
{
    return (key.inode ^ (key.inode >> 5) ^ (reinterpret_cast<uptr>(key.filesystem) >> 4)) % 32;
}

inline u32 bit(Key key)
{
    return key.filesystem ? 1u << hash(key) : 0;
}

// Only consult individual buckets on a hit in the shared word.
inline bool possible(Key key)
{
    return key.filesystem && (candidates[bucket_index(key)].load() & bit(key));
}

inline bool watched(Key key)
{
    if (key.filesystem)
    {
        for (auto* w = bucket(key); w; w = w->next)
        {
            if (w->key == key)
            {
                return true;
            }
        }
    }
    return false;
}

inline bool interested(const Alias& alias)
{
    return watched(alias.self) || watched(alias.parent);
}

// Lends an alias to a scanner that holds the lock. All operations are
// sequentially consistent. If slow is still set after the load, no open has
// reset it since our store, because an open resets it before it lists its
// alias. The owner of the alias therefore withdraws the pointer after our
// load and then reads slow as set, and its close waits for the lock. If slow
// was reset, the slot changed hands in between, and an owner that finds it
// clear may close and free the page at any time: start again.
template <class Entry>
Alias* borrow(Entry& slot)
{
    while (slot.alias.load())
    {
        slot.slow.store(true);
        auto* alias = slot.alias.load();
        if (!alias || slot.slow.load())
        {
            return alias;
        }
    }
    return nullptr;
}

inline void materialize(Alias& alias)
{
    if (const auto* node = std::exchange(alias.original, nullptr))
    {
        OK_PATH_COUNT(notify_names);
        node->complete_alias(alias);
    }
}

template <class Action>
void visit_aliases(Action action)
{
    for (usize group = 0; group < listed.size(); ++group)
    {
        for (u32 mask = listed[group].load(); mask; mask &= mask - 1)
        {
            OK_PATH_COUNT(notify_slots);
            auto& slot = aliases[group * 32 + lowest_bit(mask)];
            if (auto* alias = borrow(slot))
            {
                materialize(*alias);
                action(*alias);
                slot.slow.store(interested(*alias));
            }
        }
    }
}

inline void unlist(Slot& slot, usize id)
{
    slot.alias.store(nullptr);
    listed[id / 32].fetch_and(~(1u << (id % 32)));
}

// Shows an open file's name to moves and removals, before the open can park.
// False if the name was moved or removed during the lookup.
inline bool track(Alias& alias)
{
    auto& slot = aliases[alias.slot];
    // A move can write the alias as soon as it is listed.
    const auto self = alias.self, parent = alias.parent;
    const auto before = alias.changes;
    const bool deferred = alias.original;
    const bool named = deferred || !alias.name.empty();
    slot.slow.store(false);
    slot.alias.store(&alias);
    // Publish before sampling interest and rechecking the parent sequence.
    listed[alias.slot / 32].fetch_or(1u << (alias.slot % 32));
    OK_PATH_COUNT(notify_checks);
    const auto mask = filter.load();
    if (mask && (deferred || ((mask & (bit(self) | bit(parent))) && (possible(self) || possible(parent)))))
    {
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        materialize(alias);
        slot.slow.store(interested(alias));
    }
    return !named || change_count(parent).load() == before;
}

inline bool tracked(const Alias& alias)
{
    return aliases[alias.slot].alias.load(std::memory_order_relaxed) == &alias;
}

// An open that failed or starts again has nothing to report.
inline void withdraw(const Alias& alias)
{
    auto& slot = aliases[alias.slot];
    if (!tracked(alias))
    {
        return;
    }
    unlist(slot, alias.slot);
    if (slot.slow.load())
    {
        const Lock::Guard hold(lock); // A scanner may still be using it.
    }
}

// False if the name was moved or removed during the lookup.
inline bool follow(PathAlias& alias)
{
    if (alias.name.empty())
    {
        return true;
    }
    const Lock::Guard hold(lock);
    if (stale(alias))
    {
        return false;
    }
    alias.next = std::exchange(paths, &alias);
    alias.followed = true;
    return true;
}

inline void unfollow(PathAlias& alias)
{
    if (alias.followed)
    {
        const Lock::Guard hold(lock);
        auto** link = &paths;
        while (*link != &alias)
        {
            link = &(*link)->next;
        }
        *link = alias.next;
        alias.followed = false;
    }
}

struct PathName final
    : PathAlias
    , private NonCopyable
{
    ~PathName()
    {
        unfollow(*this);
    }
};

inline void interest(Key key, bool adding)
{
    auto& count = references[hash(key)];
    auto& mask = candidates[bucket_index(key)];
    if (adding)
    {
        mask.store(mask.load() | bit(key));
        if (!count++)
        {
            filter.store(filter.load() | bit(key));
        }
        visit_aliases([](Alias&) {});
    }
    else
    {
        u32 remaining = 0;
        for (auto* w = bucket(key); w; w = w->next)
        {
            remaining |= bit(w->key);
        }
        mask.store(remaining);
        if (!--count)
        {
            filter.store(filter.load() & ~bit(key));
        }
    }
}

inline Instance* lookup(Handle handle)
{
    auto* item = handle.slot < slots ? instances[handle.slot] : nullptr;
    return item && item->handle == handle ? item : nullptr;
}

inline Result<Handle> create(sched::FilePages* pool, Waker waker, u32 uid, bool big)
{
    const Lock::Guard hold(lock);
    usize free = slots, count = 0;
    for (usize i = 0; i < slots; ++i)
    {
        if (instances[i])
        {
            count += instances[i]->uid == uid;
        }
        else if (free == slots)
        {
            free = i;
        }
    }
    if (count >= limits(pool).instances)
    {
        return Status::process_file_limit("inotify instance quota");
    }
    if (free == slots || generation == ~u32{0} || charged >= limits(pool).pages)
    {
        return Status::system_file_limit("inotify table full");
    }
    if (!admit(pool, uid))
    {
        return Status::process_file_limit("inotify page quota");
    }
    OK_PATH_COUNT(notify_pages);
    auto* item = sched::acquire_file_page<Instance>(pool);
    if (!item)
    {
        return Status::no_memory("inotify instance");
    }
    ++charged;
    item->pool = pool;
    item->uid = uid;
    item->big = big;
    item->waker = waker;
    item->handle = {sched::DesktopKind::inotify, static_cast<u16>(free), ++generation};
    instances[free] = item;
    return item->handle;
}

inline void erase(Watch& watch)
{
    auto** link = &bucket(watch.key);
    while (*link != &watch)
    {
        link = &(*link)->next;
    }
    *link = watch.next;
    --watch.owner->count;
    interest(watch.key, false);
    watches.store(watches.load(std::memory_order_relaxed) - 1, std::memory_order_release);
    watch = {};
}

inline Result<i32> add(
    Handle handle,
    Key key,
    const void* vfs,
    usize mount,
    u32 mask,
    u64 sequence,
    bool numbered = false
)
{
    const Lock::Guard hold(lock);
    auto* item = lookup(handle);
    if (!item || !valid(mask))
    {
        return Status::invalid_argument();
    }
    if (sequence != detach_sequence)
    {
        return Status::busy("mount changed during watch lookup");
    }
    mask &= events | oneshot | excl_unlink | mask_add | mask_create;
    for (auto* w = bucket(key); w; w = w->next)
    {
        if (w->owner == item && w->key == key)
        {
            if (mask & mask_create)
            {
                return Status::already_exists();
            }
            w->mask = (mask & ~mask_add) | ((mask & mask_add) ? w->mask : 0);
            return w->wd;
        }
    }
    usize count = 0;
    for (auto* other : instances)
    {
        if (other && other->uid == item->uid)
        {
            count += other->count;
        }
    }
    if (count >= max_watches || item->last == 0x7fffffff)
    {
        return Status::no_space("inotify watch quota");
    }
    Watch* free{};
    for (auto* page = item->marks; page && !free; page = page->next)
    {
        for (auto& w : page->marks)
        {
            if (!w.owner)
            {
                free = &w;
                break;
            }
        }
    }
    if (!free)
    {
        auto* page = take_page<WatchPage>(*item);
        if (!page)
        {
            return Status::no_space("inotify watch storage");
        }
        page->next = item->marks;
        item->marks = page;
        free = &page->marks[0];
    }
    auto& chain = bucket(key);
    *free = {key, vfs, mount, item, chain, mask & ~(mask_add | mask_create), ++item->last, numbered};
    chain = free;
    ++item->count;
    interest(key, true);
    watches.store(watches.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    return free->wd;
}

inline void release(Handle handle)
{
    Instance* item;
    {
        const Lock::Guard hold(lock);
        item = lookup(handle);
        if (!item)
        {
            return;
        }
        for (auto* page = item->marks; page; page = page->next)
        {
            for (auto& w : page->marks)
            {
                if (w.owner)
                {
                    erase(w);
                }
            }
        }
        if (item->marks)
        {
            visit_aliases([](Alias&) {});
        }
        instances[handle.slot] = nullptr;
        charged -= item->pages;
    }
    item->waker(handle);
    item->destroy();
}

inline usize available(Handle handle)
{
    const Lock::Guard hold(lock);
    auto* item = lookup(handle);
    return item ? item->bytes : 0;
}

// Construct before the provider guard. A later committer may leave first,
// but readers see only the contiguous prefix of completed batches.
class Batch final : private NonCopyable
{
    std::array<u32, slots / 32> changed_{};

public:
    void stage(Instance& item, const Event& event)
    {
        // A reserved head may already have reached the reader.
        if (item.tail && !(item.reading && item.tail == item.head) && item.tail->event == event)
        {
            return;
        }
        if (event.mask != overflow && item.used < max_events && (item.idle || item.grow()))
        {
            auto& record = *item.idle;
            item.idle = record.next;
            item.append(record, event, this);
            ++item.used;
        }
        else if (!std::exchange(item.lost, true))
        {
            item.append(item.marker, {-1, overflow}, this);
        }
        else
        {
            return;
        }
        changed_[item.handle.slot / 32] |= 1u << (item.handle.slot % 32);
    }

    void drop(Watch& watch)
    {
        stage(*watch.owner, {watch.wd, ignored});
        erase(watch);
    }

    void emit(Key key, u32 bits, std::string_view name = {}, u32 cookie = 0, bool unlinked = false)
    {
        bool removed = false;
        for (auto* w = bucket(key); w;)
        {
            auto* next = w->next;
            if (w->key == key && !(unlinked && (w->mask & excl_unlink)))
            {
                const bool deliver = w->mask & bits & events;
                if (deliver)
                {
                    stage(*w->owner, {w->wd, bits, cookie, name});
                }
                if ((deliver && (w->mask & oneshot)) || (bits & delete_self))
                {
                    drop(*w);
                    removed = true;
                }
            }
            w = next;
        }
        if (removed)
        {
            visit_aliases([](Alias&) {});
        }
    }

    Status remove(Handle handle, i32 wd)
    {
        const Lock::Guard hold(lock);
        if (auto* item = lookup(handle))
        {
            for (auto* page = item->marks; page; page = page->next)
            {
                for (auto& w : page->marks)
                {
                    if (w.owner && w.wd == wd)
                    {
                        drop(w);
                        visit_aliases([](Alias&) {});
                        return {};
                    }
                }
            }
        }
        return Status::invalid_argument("unknown inotify watch");
    }

    void detach(const void* vfs, usize mount)
    {
        const Lock::Guard hold(lock);
        ++detach_sequence;
        for (auto* head : buckets)
        {
            for (auto* w = head; w;)
            {
                auto* next = w->next;
                if (w->vfs == vfs && w->mount == mount)
                {
                    stage(*w->owner, {w->wd, unmount});
                    drop(*w);
                }
                w = next;
            }
        }
        visit_aliases([](Alias&) {});
    }

    ~Batch()
    {
        for (usize group = 0; group < changed_.size(); ++group)
        {
            for (u32 bits = changed_[group]; bits; bits &= bits - 1)
            {
                Waker waker;
                Handle handle;
                std::optional<sched::OwedWakeBatch> owed;
                {
                    const Lock::Guard hold(lock);
                    auto* item = instances[group * 32 + lowest_bit(bits)];
                    if (!item)
                    {
                        continue;
                    }
                    for (auto* record = item->hidden; record; record = record->next)
                    {
                        if (record->pending == this)
                        {
                            record->pending = nullptr;
                        }
                        if (!record->pending && record == item->hidden)
                        {
                            item->hidden = record->next;
                            item->bytes += record->event.size();
                            ++item->visible;
                            waker = item->waker;
                            handle = item->handle;
                        }
                    }
                    if (waker.owed)
                    {
                        owed.emplace(*waker.owed)
                            .owe(
                                static_cast<u8>(sched::ThreadWaitReason::device_read),
                                sched::inotify_wait_key(handle)
                            );
                    }
                }
                waker(handle);
            }
        }
    }
};

inline void deliver(Batch& batch, const Alias& alias, u32 event)
{
    const u32 bits = event | (alias.directory ? isdir : 0);
    if (!alias.name.empty())
    {
        batch.emit(alias.parent, bits, alias.name.view(), 0, alias.unlinked);
    }
    batch.emit(alias.self, bits);
}

inline void report(PathAlias& alias, u32 event)
{
    OK_PATH_COUNT(notify_checks);
    // A move can write the parent of a followed alias: only the lock reads it.
    if (alias.followed || (filter.load() & (bit(alias.self) | bit(alias.parent))))
    {
        Batch batch;
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        if (!alias.followed && stale(alias))
        {
            alias.name.clear(); // No name is better than a wrong one.
        }
        deliver(batch, alias, event);
    }
}

inline void opened_file(sched::OpenFileDescription& open, std::optional<Batch>& batch)
{
    auto& alias = *open.alias;
    alias.opened = true;
    OK_PATH_COUNT(notify_checks);
    if (aliases[open.slot_id].slow.load())
    {
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        batch.emplace();
        if (alias.truncated)
        {
            deliver(*batch, alias, modify);
        }
        deliver(*batch, alias, opened);
    }
}

inline void closed_file(const sched::OpenFileDescription& open, std::optional<Batch>& batch)
{
    if (!open.alias->opened)
    {
        withdraw(*open.alias);
        return;
    }
    auto& slot = aliases[open.slot_id];
    unlist(slot, open.slot_id);
    OK_PATH_COUNT(notify_checks);
    if (slot.slow.load())
    {
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        deliver(batch.emplace(), *open.alias, open.writable ? close_write : close_nowrite);
    }
}

inline void io(const sched::OpenFileDescription& open, u32 event)
{
    OK_PATH_COUNT(notify_checks);
    if (open.alias && aliases[open.slot_id].slow.load(std::memory_order_acquire))
    {
        Batch batch;
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        deliver(batch, *open.alias, event);
    }
}

inline Result<usize> transferred(const sched::OpenFileDescription& open, u32 event, Result<usize> count)
{
    if (count && count.value())
    {
        io(open, event);
    }
    return count;
}

inline constinit u32 move_cookie{};

// The names borrow the operation arguments until commit. Staging copies them.
struct Change
{
    u32 kind{};
    Key parent{};
    std::string_view name{};
    bool directory{};
    Key source{}, destination{};
    std::string_view replacement{};
    Key victim{};
    Alias* opener{};
    bool dead{};
    bool nameless{}; // The victim had one name, which other spellings can match.
    Batch batch{};

    bool needed() const
    {
        return kind && (kind != created || watches.load(std::memory_order_acquire));
    }

    // Outside the notification lock, while the new name still cannot change.
    void announce()
    {
        if (opener)
        {
            track(*std::exchange(opener, nullptr));
        }
    }

    void commit()
    {
        announce();
        if (needed())
        {
            const Lock::Guard hold(lock);
            commit_locked();
        }
    }

    void commit_locked()
    {
        if (kind == moved_from || kind == deleted)
        {
            change_count(parent).fetch_add(1);
            if (kind == moved_from)
            {
                change_count(destination).fetch_add(1);
            }
            const auto rename = [&](Alias& alias)
            {
                if (alias.unlinked)
                {
                    return;
                }
                if (alias.self == victim
                    && (nameless
                        || (alias.parent == (kind == deleted ? parent : destination)
                            && alias.name.view() == (kind == deleted ? name : replacement))))
                {
                    alias.unlinked = true;
                }
                if (kind == moved_from && alias.self == source && alias.parent == parent
                    && (nameless || alias.name.view() == name))
                {
                    alias.parent = destination;
                    static_cast<void>(alias.name.assign(replacement));
                }
            };
            visit_aliases(rename);
            for (auto* alias = paths; alias; alias = alias->next)
            {
                rename(*alias);
            }
        }
        const u32 type = directory ? isdir : 0;
        if (kind == moved_from)
        {
            if (!++move_cookie)
            {
                ++move_cookie;
            }
            batch.emit(parent, moved_from | type, name, move_cookie);
            batch.emit(destination, moved_to | type, replacement, move_cookie);
            if (victim.filesystem)
            {
                batch.emit(victim, attrib | type);
            }
            batch.emit(source, move_self);
        }
        else
        {
            if (kind == deleted && !directory)
            {
                batch.emit(victim, attrib);
            }
            if (kind == created && source.filesystem)
            {
                batch.emit(source, attrib);
            }
            batch.emit(parent, kind | type, name);
        }
        if (dead)
        {
            batch.emit(victim, delete_self);
        }
    }
};

// The caller pins the OFD. Reserve just the head while faulting user pages.
template <class Park, class Copy>
Result<usize> read(Handle handle, usize capacity, Park park, Copy copy)
{
    usize done = 0;
    for (usize i = 0; i <= max_events; ++i)
    {
        std::array<std::byte, 272> bytes;
        usize length;
        Instance* item;
        {
            const Lock::Guard hold(lock);
            item = lookup(handle);
            if (!item)
            {
                return Status::bad_descriptor();
            }
            if (!item->visible || item->reading)
            {
                if (done)
                {
                    return done;
                }
                if (auto status = park(sched::inotify_wait_key(handle)); !status)
                {
                    return status;
                }
                item->contended |= item->reading;
                return Status::would_block();
            }
            const auto& event = item->head->event;
            length = event.size();
            if (capacity - done < length)
            {
                if (done)
                {
                    return done;
                }
                return Status::invalid_argument("short inotify buffer");
            }
            item->reading = true;
            event.encode(bytes, item->big);
        }
        const bool copied = copy(bytes.data(), length);
        Waker waker;
        {
            const Lock::Guard hold(lock);
            item->reading = false;
            if (copied)
            {
                item->consume();
            }
            if (std::exchange(item->contended, false) && item->visible)
            {
                waker = item->waker;
            }
        }
        waker(handle);
        if (!copied)
        {
            if (done)
            {
                return done;
            }
            return Status::fault();
        }
        done += length;
        if (done == capacity)
        {
            break;
        }
    }
    return done;
}
} // namespace ok::fs::notify
