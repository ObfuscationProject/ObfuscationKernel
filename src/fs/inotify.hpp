#pragma once
#include "ok/fs/notice.hpp"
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

struct Instance
{
    static constexpr usize width = 14;
    using Page = std::array<Record, width>;
    std::array<Page*, (max_events + width) / width> pages{};
    sched::FilePages* pool{};
    Waker waker{};
    Handle handle{};
    u32 uid{};
    WatchPage* marks{};
    u32 count{};
    i32 last{};
    bool big{}, reading{}, contended{}, lost{};
    usize head{}, used{}, visible{}, bytes{};

    Record& at(usize i)
    {
        i = (head + i) % (max_events + 1);
        return (*pages[i / width])[i % width];
    }

    void destroy()
    {
        while (marks)
        {
            auto* page = marks;
            marks = marks->next;
            sched::release_file_page(pool, page);
        }
        for (auto* page : pages)
        {
            sched::release_file_page(pool, page);
        }
        sched::release_file_page(pool, this);
    }
};

inline constinit Lock lock{};
inline constinit std::array<Instance*, slots> instances{};
inline constinit u32 generation{};

// The table has the same slot lifetime as the canonical OFDs. A scan sets
// the slow bit before borrowing a pointer. Close withdraws the pointer before
// testing that bit, so the page cannot retire under a scanner.
struct Slot
{
    std::atomic<Alias*> alias{};
    std::atomic<bool> slow{};
};

inline constinit std::array<Slot, sched::max_open_descriptions> aliases{};
inline constinit std::atomic<u32> filter{};
inline constinit std::array<u32, 32> references{};
inline constinit std::array<std::atomic<u32>, buckets.size()> candidates{};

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

template <class Action>
void visit_aliases(Action action)
{
    for (auto& slot : aliases)
    {
        if (!slot.alias.load())
        {
            continue;
        }
        slot.slow.store(true);
        if (auto* alias = slot.alias.load())
        {
            action(*alias);
            slot.slow.store(interested(*alias));
        }
    }
}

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
    if (count >= max_instances)
    {
        return Status::process_file_limit("inotify instance quota");
    }
    if (free == slots || generation == ~u32{0})
    {
        return Status::system_file_limit("inotify table full");
    }
    OK_PATH_COUNT(notify_pages);
    auto* item = sched::acquire_file_page<Instance>(pool);
    if (!item)
    {
        return Status::no_memory("inotify instance");
    }
    item->pool = pool;
    for (auto*& page : item->pages)
    {
        OK_PATH_COUNT(notify_pages);
        page = sched::acquire_file_page<Instance::Page>(pool);
        if (!page)
        {
            item->destroy();
            return Status::no_memory("inotify queue");
        }
    }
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

inline Result<i32> add(Handle handle, Key key, const void* vfs, usize mount, u32 mask, u64 sequence)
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
        OK_PATH_COUNT(notify_pages);
        auto* page = sched::acquire_file_page<WatchPage>(item->pool);
        if (!page)
        {
            return Status::no_space("inotify watch storage");
        }
        page->next = item->marks;
        item->marks = page;
        free = &page->marks[0];
    }
    auto& chain = bucket(key);
    *free = {key, vfs, mount, item, chain, mask & ~(mask_add | mask_create), ++item->last};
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
        if (item.used > usize{item.reading} && item.at(item.used - 1).event == event)
        {
            return;
        }
        if (item.used >= max_events || event.mask == overflow)
        {
            if (item.lost)
            {
                return;
            }
            item.lost = true;
            item.at(item.used++) = {Event{-1, overflow}, this};
        }
        else
        {
            item.at(item.used++) = {event, this};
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
                    for (usize i = item->visible; i < item->used; ++i)
                    {
                        auto& record = item->at(i);
                        if (record.pending == this)
                        {
                            record.pending = nullptr;
                        }
                        if (!record.pending && i == item->visible)
                        {
                            item->bytes += record.event.size();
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

inline void report(const Alias& alias, u32 event)
{
    OK_PATH_COUNT(notify_checks);
    if (filter.load() & (bit(alias.self) | bit(alias.parent)))
    {
        Batch batch;
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        deliver(batch, alias, event);
    }
}

inline void opened_file(sched::OpenFileDescription& open, std::optional<Batch>& batch)
{
    auto& slot = aliases[open.slot_id];
    auto& alias = *open.alias;
    alias.published = true;
    const auto self = alias.self, parent = alias.parent;
    const auto mask = bit(self) | bit(parent);
    slot.slow.store(false);
    slot.alias.store(&alias);
    OK_PATH_COUNT(notify_checks);
    if ((filter.load() & mask) && (possible(self) || possible(parent)))
    {
        OK_PATH_COUNT(notify_locks);
        const Lock::Guard hold(lock);
        slot.slow.store(interested(alias));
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
    auto& slot = aliases[open.slot_id];
    slot.alias.store(nullptr);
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
    bool dead{};
    Batch batch{};

    bool needed() const
    {
        return kind && (kind != created || watches.load(std::memory_order_acquire));
    }

    void commit()
    {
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
            visit_aliases(
                [&](Alias& alias)
                {
                    if (alias.unlinked)
                    {
                        return;
                    }
                    if (alias.self == victim && alias.parent == (kind == deleted ? parent : destination)
                        && alias.name.view() == (kind == deleted ? name : replacement))
                    {
                        alias.unlinked = true;
                    }
                    if (kind == moved_from && alias.self == source && alias.parent == parent
                        && alias.name.view() == name)
                    {
                        alias.parent = destination;
                        static_cast<void>(alias.name.assign(replacement));
                    }
                }
            );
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
                batch.emit(victim, attrib);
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
            const auto& event = item->at(0).event;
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
                if (item->at(0).event.mask == overflow)
                {
                    item->lost = false;
                }
                item->head = (item->head + 1) % (max_events + 1);
                --item->visible;
                --item->used;
                item->bytes -= length;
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
