#pragma once

// Wait channels (smp-scaling WP4b, spec 4.3). A wait names the channels that
// can make it ready, each a (reason, key) pair such as (pipe_read, pipe); a
// waker making a channel's condition true completes the waits linked there.
// Entries live with the owner or in a shared pool and hash into buckets, each
// with its own lock and a list of channel FIFOs.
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
#include "ok/smp/lock.hpp"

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
    u32 index{invalid_thread_index};
    u32 owner{};

    [[nodiscard]] constexpr bool operator==(const WaitHashTicket&) const = default;
};

// A bucket never retains the address after detach. Detached batches
// carry only the copied ticket, even if the owner immediately exits.
struct WaitHashEntry
{
    u64 key{}, sequence{};
    WaitHashTicket ticket{};
    // A FIFO head points back to its tail. The tail links to the next head.
    WaitHashEntry *previous{}, *next{};
    u8 reason{};
    bool linked{}, first{};
};

// `Lock` is the bucket lock: the ranked wait_hash spin lock in the kernel, a
// real lock in the hosted race models. The free list lock never nests with a bucket.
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

    bool link(WaitHashEntry& entry, u8 reason, u64 key, WaitHashTicket ticket)
    {
        auto& list = buckets_[bucket_of(reason, key)];
        list.lock.lock();
        if (list.sequence == ~u64{0})
        {
            list.lock.unlock();
            return false;
        }
        if constexpr (smp::concurrent_locks)
        {
            if (!list.head)
            {
                // Acquire the last empty wake before the owner's readiness recheck.
                list.populated.exchange(1, std::memory_order_acq_rel);
            }
        }
        auto** channel = locate(list, reason, key);
        if (auto* head = *channel)
        {
            auto* tail = head->previous;
            entry = {key, ++list.sequence, ticket, tail, tail->next, reason, true, false};
            tail->next = &entry;
            head->previous = &entry;
        }
        else
        {
            entry = {key, ++list.sequence, ticket, &entry, nullptr, reason, true, true};
            *channel = &entry;
        }
        list.claims.store(list.claims.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        list.lock.unlock();
        return true;
    }

    bool unlink(WaitHashEntry& entry)
    {
        auto& list = buckets_[bucket_of(entry.reason, entry.key)];
        list.lock.lock();
        const bool linked = entry.linked;
        if (linked)
        {
            detach(list, entry);
            list.check_empty();
        }
        list.claims.store(list.claims.load(std::memory_order_relaxed) - 1, std::memory_order_release);
        list.lock.unlock();
        return linked;
    }

    // Additional watches may borrow a shared slot.
    [[nodiscard]] u16 insert(u8 reason, u64 key, WaitHashTicket ticket, u16 owner_next = none)
    {
        const u16 index = claim();
        if (index == none)
        {
            exhausted_.store(exhausted_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            return none;
        }
        auto& entry = at_index(index);
        entry.owner_next = owner_next;
        if (!link(entry.channel, reason, key, ticket))
        {
            recycle(index);
            return none;
        }
        return index;
    }

    bool release(u16 index, u16& owner_next)
    {
        owner_next = none;
        if (index >= Entries || !pages_[index / width].entries
            || at_index(index).claimed.load(std::memory_order_relaxed) == 0)
        {
            return false;
        }
        auto& entry = at_index(index);
        owner_next = entry.owner_next;
        const bool linked = unlink(entry.channel);
        recycle(index);
        return linked;
    }

    bool release(u16 index)
    {
        u16 next{};
        return release(index, next);
    }

    // A1 links under the condition lock. A3 links before rechecking it.
    // Detached claims and hash collisions only cause an extra locked probe.
    [[nodiscard]] bool interested(u8 reason, u64 key) const
    {
        return buckets_[bucket_of(reason, key)].claims.load(std::memory_order_acquire) != 0;
    }

    // A producer that finds no waiters still hands its condition stores
    // to the next first linker. A plain empty load could lose a wake.
    bool wake_empty(u8 reason, u64 key)
    {
        if constexpr (smp::concurrent_locks)
        {
            auto& list = buckets_[bucket_of(reason, key)];
            u32 empty = 0;
            return list.populated.compare_exchange_strong(empty, 0, std::memory_order_acq_rel);
        }
        return false;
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
        auto** channel = locate(list, reason, key);
        if (auto* at = *channel)
        {
            auto* tail = at->previous;
            auto* end = tail->next;
            // Rearms and reused slots belong to a later wake.
            while (at != end && at->sequence <= taken.cutoff && taken.count < wake_batch)
            {
                out[taken.count++] = at->ticket;
                at = clear(*at);
            }
            *channel = at;
            if (at != end)
            {
                at->previous = tail;
                at->first = true;
                taken.more = at->sequence <= taken.cutoff;
                // Subsequent batches need not walk the other channel heads again.
                if (taken.more && channel != &list.head)
                {
                    *channel = end;
                    tail->next = list.head;
                    list.head = at;
                }
            }
            list.check_empty();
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
        if (auto* head = *locate(list, reason, key))
        {
            for (auto* at = head; at != head->previous->next; at = at->next)
            {
                ++count;
            }
        }
        list.lock.unlock();
        return count;
    }

    // Entries claimed now: linked entries plus detached ones whose owners
    // have not released them yet.
    [[nodiscard]] usize claimed() const
    {
        usize count = 0;
        for (auto& list : buckets_)
        {
            list.lock.lock();
            count += list.claims.load(std::memory_order_relaxed);
            list.lock.unlock();
        }
        return count;
    }

    // Inserts refused for want of an entry.
    [[nodiscard]] u64 exhausted() const
    {
        return exhausted_.load(std::memory_order_relaxed);
    }

private:
    struct Entry
    {
        WaitHashEntry channel{};
        u16 owner_next{none};
        std::atomic<u8> claimed{};
    };

    struct alignas(64) Bucket
    {
        mutable Lock lock{};
        u64 sequence{};
        WaitHashEntry* head{};
        std::atomic<usize> claims{};
        std::atomic<u32> populated{};

        void check_empty()
        {
            if constexpr (smp::concurrent_locks)
            {
                if (!head)
                {
                    populated.store(0, std::memory_order_release);
                }
            }
        }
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

        if (!--page.used && page.entries != &boot_)
        {
            release_file_page(page.pool, page.entries);
            page.entries = nullptr;
            page.free = none;
        }
    }

    // Under the bucket lock, skip each unrelated FIFO in one step.
    static WaitHashEntry** locate(Bucket& list, u8 reason, u64 key)
    {
        auto** at = &list.head;
        while (*at && ((*at)->reason != reason || (*at)->key != key))
        {
            at = &(*at)->previous->next;
        }
        return at;
    }

    static WaitHashEntry* clear(WaitHashEntry& entry)
    {
        auto* next = entry.next;
        entry.next = entry.previous = nullptr;
        entry.linked = entry.first = false;
        return next;
    }

    // Owner removal can also take the middle or the tail of a FIFO.
    static void detach(Bucket& list, WaitHashEntry& entry)
    {
        if (entry.first)
        {
            *locate(list, entry.reason, entry.key) = entry.next;
            if (entry.previous != &entry)
            {
                entry.next->first = true;
                entry.next->previous = entry.previous;
            }
        }
        else
        {
            if (!entry.next || entry.next->first)
            {
                (*locate(list, entry.reason, entry.key))->previous = entry.previous;
            }
            else
            {
                entry.next->previous = entry.previous;
            }
            entry.previous->next = entry.next;
        }
        clear(entry);
    }

    std::array<Bucket, Buckets> buckets_{};
    mutable Lock allocation_{};
    FilePages* pool_{};
    Block boot_{};
    std::array<Page, (Entries + width - 1) / width> pages_{};
    u16 first_{};
    std::atomic<u32> exhausted_{};
};

} // namespace ok::sched
