#pragma once

// Wait channels (smp-scaling WP4b, spec 4.3). A wait names the channels that
// can make it ready, each a (reason, key) pair such as (pipe_read, pipe); a
// waker making a channel's condition true completes the waits linked there.
// Entries live in stable pages and hash into a fixed number of buckets, each
// with its own lock, so a wake visits one short list instead of every thread.
//
// An entry belongs to the wait that inserted it until that wait's owner
// releases it: a waker only detaches it from its bucket (and completes the
// wait after dropping the bucket lock), the owner detaches what is still
// linked and frees every entry it inserted. Since only the owner frees, an
// entry index stays the owner's until it lets go, and the owner can chain
// its entries through them (`owner_next`) instead of keeping handles.

#include "ok/core/concepts.hpp"
#include "ok/core/types.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/sched/run_queue.hpp"

#include <array>
#include <atomic>
#include <span>

namespace ok::sched
{

// What a linked entry remembers of its wait: the waiter's TCB slot, pid, tid,
// and the low 32 bits of its registration generation. A completion turns it
// back into the full ticket under the waiter's task lock.
struct WaitHashTicket
{
    u32 thread{};
    u32 generation{};
    u16 index{0xffff};
    u32 owner{};

    [[nodiscard]] constexpr bool operator==(const WaitHashTicket&) const = default;
};

// `Lock` is the bucket lock: the ranked wait_hash spin lock in the kernel, a
// real lock in the hosted race models. Pool and bucket holds never overlap.
template <usize Buckets, usize Entries, RunQueueLock Lock>
class WaitHash final : private NonCopyable
{
    static_assert(Buckets != 0 && Buckets <= 256, "bucket indices fit in one byte");
    static_assert(Entries != 0 && Entries < 0xffff, "entry indices are u16 with 0xffff for none");

public:
    // A wake detaches at most this many entries per bucket pass (spec A2).
    static constexpr usize wake_batch = 16;
    static constexpr u16 none = 0xffff;

    struct Taken
    {
        usize count{};
        bool more{}; // The bucket still holds a match: take again.
        u64 cutoff{};
    };

    WaitHash()
    {
        for (usize i = 0; i < pages_.size(); ++i)
        {
            pages_[i].next = i + 1 < pages_.size() ? i + 1 : none;
        }
        pages_[0].entries = &boot_;
        initialize(0);
    }

    ~WaitHash()
    {
        for (usize i = 1; i < pages_.size(); ++i)
        {
            release_file_page(pages_[i].pool, pages_[i].entries);
        }
    }

    void bind(FilePages& pool)
    {
        pool_ = &pool;
    }

    [[nodiscard]] static constexpr usize capacity()
    {
        return Entries;
    }

    // Entries of one page; the first page is part of the table.
    [[nodiscard]] static constexpr usize block_size()
    {
        return width;
    }

    [[nodiscard]] static constexpr usize bucket_count()
    {
        return Buckets;
    }

    [[nodiscard]] static constexpr usize bucket_of(u8 reason, u64 key)
    {
        u64 mixed = key * 0x9e3779b97f4a7c15ULL ^ (u64{reason} + 1) * 0xc2b2ae3d27d4eb4fULL;
        mixed ^= mixed >> 29;
        mixed *= 0xbf58476d1ce4e5b9ULL;
        mixed ^= mixed >> 32;
        return static_cast<usize>(mixed % Buckets);
    }

    // Links `ticket` on the channel (reason, key), chained before
    // `owner_next` in its owner's list; the entry's index, or none when the
    // pool is exhausted (the caller then makes its wait re-evaluate on a timer).
    [[nodiscard]] u16 insert(u8 reason, u64 key, WaitHashTicket ticket, u16 owner_next = none)
    {
        const u16 index = claim();
        if (index == none)
        {
            exhausted_.store(exhausted_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            return none;
        }
        auto& entry = at_index(index);
        const auto bucket = static_cast<u8>(bucket_of(reason, key));
        entry.reason = reason;
        entry.key = key;
        entry.thread = ticket.thread;
        entry.generation = ticket.generation;
        entry.index = ticket.index;
        entry.owner = ticket.owner;
        entry.owner_next = owner_next;
        entry.next = none;
        auto& list = buckets_[bucket];
        list.lock.lock();
        if (list.sequence == ~u64{0})
        {
            list.lock.unlock();
            recycle(index);
            return none; // Use the same timed retry as pool exhaustion.
        }
        if (list.tail == none)
        {
            list.head = index;
        }
        else
        {
            at_index(list.tail).next = index;
        }
        entry.previous = list.tail;
        entry.sequence = ++list.sequence;
        list.tail = index;
        entry.linked = true;
        list.lock.unlock();
        return index;
    }

    // The owner lets an entry go: detached if a waker did not take it, then
    // freed. Returns whether it was still linked; `owner_next` is the next
    // entry of the owner's chain.
    bool release(u16 index, u16& owner_next)
    {
        owner_next = none;
        if (index >= Entries || !pages_[index / width].entries || !at_index(index).claimed)
        {
            return false;
        }
        auto& entry = at_index(index);
        owner_next = entry.owner_next;
        auto& list = buckets_[bucket_of(entry.reason, entry.key)];
        list.lock.lock();
        const bool linked = entry.linked;
        if (linked)
        {
            detach(list, entry.previous, index);
        }
        list.lock.unlock();
        recycle(index);
        return linked;
    }

    bool release(u16 index)
    {
        u16 next{};
        return release(index, next);
    }

    // A2: detaches up to wake_batch entries of the channel and copies their
    // tickets to `out`, oldest first. The caller completes them after this
    // returns and passes the same cutoff back while `more` is set.
    // The entries stay claimed until their owners release them.
    Taken take(u8 reason, u64 key, std::span<WaitHashTicket, wake_batch> out, u64 cutoff = 0)
    {
        auto& list = buckets_[bucket_of(reason, key)];
        Taken taken{};
        list.lock.lock();
        taken.cutoff = cutoff ? cutoff : list.sequence;
        u16 previous = none;
        u16 at = list.head;
        while (at != none)
        {
            auto& entry = at_index(at);
            // Insertions append. Rearms and reused slots belong to a later wake.
            if (entry.sequence > taken.cutoff)
            {
                break;
            }
            const u16 next = entry.next;
            if (entry.reason != reason || entry.key != key)
            {
                previous = at;
                at = next;
                continue;
            }
            if (taken.count == wake_batch)
            {
                taken.more = true;
                break;
            }
            out[taken.count++] = {entry.thread, entry.generation, entry.index, entry.owner};
            detach(list, previous, at);
            at = next;
        }
        list.lock.unlock();
        return taken;
    }

    // Entries of the channel linked now (tests and audits; takes the bucket).
    [[nodiscard]] usize linked(u8 reason, u64 key)
    {
        auto& list = buckets_[bucket_of(reason, key)];
        usize count = 0;
        list.lock.lock();
        for (u16 at = list.head; at != none; at = at_index(at).next)
        {
            count += at_index(at).reason == reason && at_index(at).key == key;
        }
        list.lock.unlock();
        return count;
    }

    // Pool slots claimed now: linked entries plus detached ones whose owners
    // have not released them yet.
    [[nodiscard]] usize claimed() const
    {
        const typename Lock::Guard guard(allocation_);
        return used_;
    }

    // Inserts refused for want of an entry.
    [[nodiscard]] u64 exhausted() const
    {
        return exhausted_.load(std::memory_order_relaxed);
    }

private:
    struct Entry
    {
        u64 key{};
        u64 sequence{};
        u16 previous{none};
        bool claimed{};
        u32 thread{}, generation{}, owner{};
        u16 index{};
        u16 next{none};       // Bucket list, under the bucket lock.
        u16 owner_next{none}; // The owner's chain, the owner's alone.
        u8 reason{};
        bool linked{}; // Under the bucket lock.
    };

    static_assert(sizeof(Entry) <= 40);

    struct Bucket
    {
        Lock lock{};
        u64 sequence{};
        u16 head{none};
        u16 tail{none};
    };

    static constexpr usize page_entries = FilePages::page_size / sizeof(Entry);
    static constexpr usize width = Entries < page_entries ? Entries : page_entries;
    using Block = std::array<Entry, width>;

    struct Page
    {
        Block* entries{};
        FilePages* pool{};
        u16 free{none}, next{none}, used{};
    };

    Entry& at_index(u16 index)
    {
        return (*pages_[index / width].entries)[index % width];
    }

    void initialize(usize index)
    {
        auto& page = pages_[index];
        for (usize i = 0; i < width && index * width + i < Entries; ++i)
        {
            (*page.entries)[i].owner_next = page.free;
            page.free = static_cast<u16>(index * width + i);
        }
    }

    u16 claim()
    {
        const typename Lock::Guard guard(allocation_);
        if (first_ == none)
        {
            return none;
        }
        // An empty page stays on the list after returning its backing.
        // Promote a resident page once so subsequent claims stay constant time.
        if (!pages_[first_].entries)
        {
            auto* link = &pages_[first_].next;
            while (*link != none && !pages_[*link].entries)
            {
                link = &pages_[*link].next;
            }
            if (*link != none)
            {
                const auto resident = *link;
                *link = pages_[resident].next;
                pages_[resident].next = first_;
                first_ = resident;
            }
        }
        auto& page = pages_[first_];
        if (!page.entries)
        {
            page.entries = acquire_file_page<Block>(pool_);
            if (!page.entries)
            {
                return none;
            }
            page.pool = pool_;
            initialize(first_);
        }
        const auto id = page.free;
        auto& entry = at_index(id);
        page.free = entry.owner_next;
        if (page.free == none)
        {
            first_ = page.next;
        }
        ++page.used;
        ++used_;
        entry.claimed = true;
        return id;
    }

    void recycle(u16 index)
    {
        const typename Lock::Guard guard(allocation_);
        auto& page = pages_[index / width];
        if (page.free == none)
        {
            page.next = first_;
            first_ = index / width;
        }
        auto& entry = at_index(index);
        entry.claimed = false;
        entry.owner_next = page.free;
        page.free = index;
        --used_;
        if (!--page.used && page.entries != &boot_)
        {
            release_file_page(page.pool, page.entries);
            page.entries = nullptr;
            page.free = none;
        }
    }

    // Caller holds the bucket lock.
    void detach(Bucket& list, u16 previous, u16 index)
    {
        auto& entry = at_index(index);
        if (previous == none)
        {
            list.head = entry.next;
        }
        else
        {
            at_index(previous).next = entry.next;
        }
        if (entry.next != none)
        {
            at_index(entry.next).previous = previous;
        }
        if (list.tail == index)
        {
            list.tail = previous;
        }
        entry.next = none;
        entry.linked = false;
    }

    std::array<Bucket, Buckets> buckets_{};
    mutable Lock allocation_{};
    FilePages* pool_{};
    Block boot_{};
    std::array<Page, (Entries + width - 1) / width> pages_{};
    u16 first_{};
    usize used_{};
    std::atomic<u32> exhausted_{};
};

} // namespace ok::sched
