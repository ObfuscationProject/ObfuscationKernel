#pragma once

#include "ok/arch/execution.hpp"
#include "ok/smp/kernel_work.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <new>
#include <type_traits>

namespace ok::arch::execution
{
// Slots of a fixed table: one live space per process, one per quarantine
// slot (a process's space plus one replacement candidate) and one per CPU.
// The native runtime checks this sum against its own limits.
inline constexpr usize fixed_space_slots = 1024 + (1024 + 1) + 16;

// Address-space slots of one backend, kept in table storage. Generations come
// from one sequence that outlives the storage. Handles check the slot and
// root as well, since generations can wrap.
//
// FixedSlots == 0: the slot table doubles when full and is released once its
// last space retires, so no slot count is fixed. Mutation is serialized by
// the caller (the kernel lock).
//
// FixedSlots > 0 (the profiles that run kernel code on several CPUs): the
// storage grows in permanent chunks up to FixedSlots and never moves, so an entry's address stays valid for lookups
// that hold no lock; a full table refuses with would_block. Acquire, publish,
// retire and release are serialized by the backend's space lock.
//
// Lock-free lookups (find) run inside a window (ok/smp/bringup.hpp): an
// entry's root, generation, used and retiring words are written and read as
// atomics, and a retiring entry no longer validates. The writer marks the
// entry retiring before quiesce_root, so after it no window can still use the
// entry's space, and release() may clear it. The generation doubles as the
// entry's sequence: release() and acquire() change it first, behind a release
// fence, and find() rereads it last, so a lookup that read any word of a
// released or reused entry fails rather than mixing two lives of the slot.
// A released entry stays retiring until it is acquired again.
template <typename Space, usize FixedSlots = 0>
class SpaceTable
{
public:
    static constexpr bool fixed = FixedSlots != 0;

    struct Entry
    {
        Space space{};
        uptr root{};
        u32 generation{};
        bool used{};
        bool retiring{};
        u32 index{}, next{}, prev{};
    };

    static_assert(std::is_trivially_copyable_v<Entry>);

    // A free entry, marked used with a fresh generation. Valid until the next
    // acquire() (a growable table) or its release() (a fixed one); publish()
    // its root before handing out the handle.
    [[nodiscard]] Result<Entry*> acquire()
    {
        if (live_ == capacity_)
        {
            if constexpr (fixed)
            {
                if (capacity_ == FixedSlots)
                {
                    return Status::would_block("native address-space slots are exhausted");
                }
            }
            if (auto status = grow(); !status)
            {
                return status;
            }
        }
        if (!free_)
        {
            return Status::fault("address-space free list empty");
        }
        auto& entry = at(free_ - 1);
        free_ = entry.next;
        entry.prev = 0;
        entry.next = active_;
        if (active_)
        {
            at(active_ - 1).prev = entry.index + 1;
        }
        active_ = entry.index + 1;
        word(entry.generation).store(next_generation_++, std::memory_order_relaxed);
        if (!next_generation_)
        {
            next_generation_ = 1;
        }
        std::atomic_thread_fence(std::memory_order_release);
        entry.space = {};
        word(entry.root).store(0, std::memory_order_relaxed);
        word(entry.retiring).store(false, std::memory_order_relaxed);
        word(entry.used).store(true, std::memory_order_release);
        ++live_;
        return &entry;
    }

    // Makes a fully built entry findable under `root`.
    void publish(Entry& entry, uptr root)
    {
        word(entry.root).store(root, std::memory_order_release);
    }

    [[nodiscard]] AddressSpace handle(const Entry& entry) const
    {
        return {
            word(entry.root).load(std::memory_order_relaxed),
            entry.index,
            word(entry.generation).load(std::memory_order_relaxed)
        };
    }

    // Record-backed spaces keep their slot through growth and clear its
    // device pages before reuse. Zero denotes a free cache entry.
    [[nodiscard]] uptr slot_key(const Entry& entry) const
    {
        return static_cast<uptr>(entry.index) + 1;
    }

    // The live, not retiring space a handle names; lock-free inside a window.
    [[nodiscard]] Space* find(const AddressSpace& space) const
    {
        if (space.slot >= capacity() || !space.root || !space.generation)
        {
            return nullptr;
        }
        auto& entry = at(space.slot);
        const auto generation = word(entry.generation).load(std::memory_order_acquire);
        if (generation != space.generation || !word(entry.used).load(std::memory_order_acquire)
            || word(entry.root).load(std::memory_order_acquire) != space.root)
        {
            return nullptr;
        }
        if (word(entry.retiring).load(std::memory_order_acquire))
        {
            // A window opened after the writer marked the space retiring.
            if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
            {
                smp::detail::owner_add(smp::evidence_cpus[cpu].retiring_rejects);
            }
            return nullptr;
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        return word(entry.generation).load(std::memory_order_relaxed) == generation ? &entry.space : nullptr;
    }

    // Writer order step 1 for a destroy: new windows no longer find the space;
    // quiesce_root then waits for the windows that found it earlier.
    Status retire(Space& space)
    {
        auto* entry = owned(space);
        if (!entry)
        {
            return Status::invalid_argument("native address-space slot is foreign or free");
        }
        word(entry->retiring).store(true, std::memory_order_release);
        return Status::success();
    }

    // Retires an entry; a growable table itself goes back once no space is live.
    Status release(Space& space)
    {
        auto* entry = owned(space);
        if (!entry)
        {
            return Status::invalid_argument("native address-space slot is foreign or free");
        }
        word(entry->generation).store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        word(entry->retiring).store(true, std::memory_order_relaxed);
        word(entry->used).store(false, std::memory_order_relaxed);
        word(entry->root).store(0, std::memory_order_relaxed);
        if (entry->prev)
        {
            at(entry->prev - 1).next = entry->next;
        }
        else
        {
            active_ = entry->next;
        }
        if (entry->next)
        {
            at(entry->next - 1).prev = entry->prev;
        }
        entry->next = free_;
        free_ = entry->index + 1;
        entry->space = {};
        if (--live_ || fixed)
        {
            return Status::success();
        }
        const auto pages = pages_;
        const auto address = reinterpret_cast<uptr>(entries_);
        entries_ = nullptr;
        capacity_ = pages_ = free_ = 0;
        return release_table_pages(address, pages);
    }

    // Returns an idle table's storage, fixed or not, to table storage (the
    // shutdown retirement: the fixed table otherwise outlives every space).
    // A later acquire() allocates it afresh; generations continue.
    Status release_idle()
    {
        if (live_)
        {
            return Status::busy("native address-space slots still hold a space");
        }
        if constexpr (fixed)
        {
            while (capacity_)
            {
                const usize last = (capacity_ - 1) / chunk;
                if (auto status = release_table_pages(reinterpret_cast<uptr>(chunks_[last]), chunk_pages); !status)
                {
                    // Rebuild the free list after a partial shutdown.
                    free_ = 0;
                    for (usize i = capacity_; i; --i)
                    {
                        at(i - 1).next = free_;
                        free_ = i;
                    }
                    return status;
                }
                chunks_[last] = nullptr;
                capacity_ = last * chunk;
                pages_ -= chunk_pages;
            }
            free_ = 0;
            return {};
        }
        if (!entries_)
        {
            return Status::success();
        }
        const auto pages = pages_;
        const auto address = reinterpret_cast<uptr>(entries_);
        capacity_ = pages_ = free_ = 0;
        entries_ = nullptr;
        return release_table_pages(address, pages);
    }

    template <typename F>
    void each(F&& visit) const
    {
        for (auto next = active_; next;)
        {
            auto& entry = at(next - 1);
            next = entry.next;
            visit(entry.space, word(entry.root).load(std::memory_order_relaxed));
        }
    }

    [[nodiscard]] usize live() const
    {
        return live_;
    }

    [[nodiscard]] usize pages() const
    {
        return pages_;
    }

    [[nodiscard]] usize capacity() const
    {
        return word(capacity_).load(std::memory_order_acquire);
    }

private:
    static_assert(offsetof(Entry, space) == 0);

    template <typename T>
    [[nodiscard]] static std::atomic_ref<T> word(T& value)
    {
        return std::atomic_ref<T>{value};
    }

    template <typename T>
    [[nodiscard]] static std::atomic_ref<T> word(const T& value)
    {
        return std::atomic_ref<T>{const_cast<T&>(value)};
    }

    static constexpr usize chunk_pages = (sizeof(Entry) + page_size - 1) / page_size;
    static constexpr usize chunk = chunk_pages * page_size / sizeof(Entry);
    std::array<Entry*, (FixedSlots + chunk - 1) / chunk> chunks_{};
    u32 free_{}, active_{};

    Entry& at(usize i) const
    {
        if constexpr (fixed)
        {
            // The first allocation covers small working sets without a quotient.
            return i < chunk ? chunks_[0][i] : chunks_[i / chunk][i % chunk];
        }
        else
        {
            return entries_[i];
        }
    }

    Entry* owned(Space& space) const
    {
        const auto addr = reinterpret_cast<uptr>(&space);
        auto within = [&](Entry* base, usize count) -> Entry*
        {
            const auto delta = addr - reinterpret_cast<uptr>(base);
            if (delta >= count * sizeof(Entry) || delta % sizeof(Entry))
            {
                return nullptr;
            }
            auto* entry = base + delta / sizeof(Entry);
            return word(entry->used).load(std::memory_order_relaxed) ? entry : nullptr;
        };
        if constexpr (!fixed)
        {
            return within(entries_, capacity_);
        }
        // Only compare allocated pages. A foreign pointer has no readable header.
        for (usize i = 0; i < capacity_; i += chunk)
        {
            if (auto* e = within(chunks_[i / chunk], capacity_ - i < chunk ? capacity_ - i : chunk))
            {
                return e;
            }
        }
        return nullptr;
    }

    Status grow()
    {
        usize pages;
        if constexpr (fixed)
        {
            pages = chunk_pages;
        }
        else
        {
            pages = pages_ ? pages_ * 2 : chunk_pages;
            if (pages_ && pages / 2 != pages_)
            {
                return Status::overflow("native address-space slot table overflow");
            }
        }
        auto storage = allocate_table_pages(pages);
        if (!storage)
        {
            return storage.status();
        }
        auto* entries = reinterpret_cast<Entry*>(storage.value());
        const usize capacity = fixed ? (FixedSlots - capacity_ < chunk ? FixedSlots : capacity_ + chunk)
                                     : pages * page_size / sizeof(Entry);
        if constexpr (fixed)
        {
            chunks_[capacity_ / chunk] = entries;
        }
        else
        {
            for (usize i = 0; i < capacity_; ++i)
            {
                new (&entries[i]) Entry{entries_[i]};
            }
        }
        for (usize i = capacity; i > capacity_; --i)
        {
            auto* entry = new (&entries[i - 1 - (fixed ? capacity_ : 0)]) Entry{};
            entry->index = i - 1;
            entry->next = free_;
            free_ = i;
        }
        if constexpr (fixed)
        {
            pages_ += pages;
            // The chunk and its entries must precede every lock-free lookup.
            word(capacity_).store(capacity, std::memory_order_release);
            return {};
        }
        const auto previous = reinterpret_cast<uptr>(entries_);
        const auto previous_pages = pages_;
        word(capacity_).store(capacity, std::memory_order_relaxed);
        word(entries_).store(entries, std::memory_order_release);
        pages_ = pages;
        // A failed release leaves the old run unreachable but accounted to
        // its owner; the grown table is already authoritative.
        return previous_pages ? release_table_pages(previous, previous_pages) : Status::success();
    }

    Entry* entries_{};
    usize capacity_{}, pages_{}, live_{};
    u32 next_generation_{1};
};

// Calls visit(before, after) for every page whose translation differs between
// two directories, in address order; null where a directory has no record of
// the page. Ends at the first refusal and returns it.
template <typename F>
constexpr Status for_each_change(MappingView previous, MappingView next, F&& visit)
{
    usize left = 0, right = 0;
    while (left < previous.size() || right < next.size())
    {
#ifdef OK_TABLE_VISIT
        OK_TABLE_VISIT();
#endif
        const auto* before = left < previous.size() ? &previous[left] : nullptr;
        const auto* after = right < next.size() ? &next[right] : nullptr;
        if (before && after && before->virtual_address == after->virtual_address)
        {
            ++left;
            ++right;
            if (before->physical_address == after->physical_address && before->flags == after->flags)
            {
                continue;
            }
        }
        else if (!after || (before && before->virtual_address < after->virtual_address))
        {
            ++left;
            after = nullptr;
        }
        else
        {
            ++right;
            before = nullptr;
        }
        if (auto status = visit(before, after); !status)
        {
            return status;
        }
    }
    return {};
}

// Takes from both directories the records they share at their begin and end, so
// that a small change to a large space walks little. `previous` is a published
// directory; false when `next` is not a valid one.
constexpr bool narrow_change(MappingView& previous, MappingView& next)
{
    if (next.count > user_window_pages || (next.count && !next.records))
    {
        return false;
    }
    if (const auto* edit = previous.change)
    {
        const auto first = edit->first;
        if (previous.records != next.records || first > previous.count || edit->removed > previous.count - first
            || first > next.count || edit->inserted > next.count - first
            || previous.count - edit->removed != next.count - edit->inserted || (edit->removed && !edit->saved))
        {
            return false;
        }
        const auto start = first ? first - 1 : first;
        const auto limit = first + edit->inserted;
        if (!MappingView{next.records + start, limit - start + (limit < next.count)}.valid())
        {
            return false;
        }
        previous = {edit->saved, edit->removed};
        next = {next.records + first, edit->inserted};
        return true;
    }
    const auto same = [](const PageMapping& left, const PageMapping& right)
    {
        return left.virtual_address == right.virtual_address && left.physical_address == right.physical_address
               && left.flags == right.flags;
    };
    const PageMapping *before = previous.records, *before_end = before + previous.count;
    const PageMapping *after = next.records, *after_end = after + next.count;
    while (before != before_end && after != after_end && same(*before, *after))
    {
        ++before;
        ++after;
    }
    while (before != before_end && after != after_end && same(before_end[-1], after_end[-1]))
    {
        --before_end;
        --after_end;
    }
    // The shared records are in order; what lies between them has to be too.
    const PageMapping* last = after_end == next.records + next.count ? after_end : after_end + 1;
    for (const PageMapping* record = after == next.records ? after + 1 : after; record < last; ++record)
    {
        if (record->virtual_address <= record[-1].virtual_address)
        {
            return false;
        }
    }
    previous = {before, static_cast<usize>(before_end - before)};
    next = {after, static_cast<usize>(after_end - after)};
    return true;
}

// Pair with the release that first links a zeroed leaf table.
[[nodiscard]] inline u64 load_directory_entry(u64& entry)
{
    return std::atomic_ref<u64>{entry}.load(std::memory_order_acquire);
}

// A sibling thread on another CPU can walk to a new leaf as soon as it is
// stored, before any barrier that follows. The release keeps the fill of the
// frame (zeroes, an image page, a private copy) ahead of it.
template <typename Word>
void publish_leaf(Word word, auto entry)
{
    word.store(entry, std::memory_order_release);
}

// A fresh directory has no active readers. Validate order and access
// together before allocating anything, then open each leaf table once.
template <bool Checkpoint = true>
inline bool admit_mappings(MappingView mappings, auto admissible)
{
    if (!mappings.records || !mappings.count || mappings.count > user_window_pages)
    {
        return false;
    }
    for (usize i = 0; i < mappings.size(); ++i)
    {
        if (Checkpoint && !(i % 64))
        {
            smp::rcu_checkpoint();
        }
        if ((i && mappings[i].virtual_address <= mappings[i - 1].virtual_address) || !admissible(mappings[i]))
        {
            return false;
        }
    }
    return true;
}

// The 512-entry backends preallocate even for deferred mappings.
template <bool Checkpoint = true, usize Slots = 512>
inline Status build_leaves(MappingView mappings, auto open, auto encode)
{
    uptr current = ~uptr{};
    u64* entries{};
    for (usize i = 0; i < mappings.size(); ++i)
    {
        if (Checkpoint && !(i % 64))
        {
            smp::rcu_checkpoint();
        }
        const auto& page = mappings[i];
        if (!page.flags && !page.deferred)
        {
            continue;
        }
        const auto number = page.virtual_address / page_size;
        if (current != number / 512)
        {
            current = number / 512;
            auto table = open(current % Slots);
            if (!table)
            {
                return table.status();
            }
            entries = table.value();
        }
        if (page.flags)
        {
            entries[number % 512] = encode(page);
        }
    }
    return {};
}

// One writer owns the directory throughout an edit. An installed leaf
// survives until space retirement. Drop a cached miss when staging commits.
template <typename Word, usize Entries>
class LeafCursor
{
public:
    Word* get(uptr address, auto walk)
    {
        constexpr uptr mask = Entries * page_size - 1;
        static_assert(std::has_single_bit(Entries));
        const uptr base = address & ~mask;
        if (base != base_)
        {
            base_ = base;
            entries_ = walk(base);
        }
        return entries_ ? entries_ + (address - base) / page_size : nullptr;
    }

    void installed()
    {
        if (!entries_)
        {
            base_ = ~uptr{};
        }
    }

private:
    uptr base_{~uptr{}};
    Word* entries_{};
};

// Changes arrive in address order. Link the private, zeroed pages through
// their first two words so staging needs neither extra frames nor a large stack.
template <typename Table>
class StagedTables
{
public:
    template <typename Allocate>
    Status stage(usize index, Allocate allocate)
    {
        if (head_ && head_->entries[1] == index)
        {
            return {};
        }
        auto allocated = allocate();
        if (!allocated)
        {
            return allocated.status();
        }
        auto* table = allocated.value();
        static_assert(sizeof(table->entries[0]) >= sizeof(uptr));
        table->entries[0] = reinterpret_cast<uptr>(head_);
        table->entries[1] = index;
        head_ = table;
        return {};
    }

    Status discard(Status failure)
    {
        while (head_)
        {
            auto* table = pop();
            if (auto released = release_table_pages(reinterpret_cast<uptr>(table), 1); !released)
            {
                failure = released;
            }
        }
        return failure;
    }

    template <typename Tables>
    void commit(Tables& tables)
    {
        while (head_)
        {
            auto* table = pop();
            const usize index = table->entries[1];
            table->entries[0] = table->entries[1] = 0;
            tables.install(index, table);
        }
    }

private:
    Table* pop()
    {
        auto* table = head_;
        head_ = reinterpret_cast<Table*>(static_cast<uptr>(table->entries[0]));
        return table;
    }

    Table* head_{};
};

// A frame or W^X switch first revokes the old leaf and drains its users.
// Where instruction fetch needs a local fence, even new code in an empty
// range waits for active CPUs to leave before execute permission appears.
template <bool SyncCode = false, bool PublishNew = true, typename Tables>
Status update_tables(MappingView previous, MappingView next, Tables&& tables)
{
    if (next.empty() || !narrow_change(previous, next))
    {
        return Status::invalid_argument("invalid native mapping directory");
    }
    if constexpr (!SyncCode && !PublishNew)
    {
        // An admitted, present data page already has its leaf. For a pure
        // R <-> RW edit, prove that the entire slice keeps those leaves
        // before the first store. A withheld write can leave a page unchanged.
        if (!next.empty() && next.size() == previous.size() && previous[0].flags && next[0].flags)
        {
            const auto data = [](const PageMapping& page)
            { return !page.deferred && (page.flags == page_read || page.flags == (page_read | page_write)); };
            usize i = 0;
            for (; i < next.size(); ++i)
            {
#ifdef OK_TABLE_VISIT
                OK_TABLE_VISIT();
#endif
                const auto& old = previous[i];
                const auto& page = next[i];
                if (old.virtual_address != page.virtual_address || old.physical_address != page.physical_address
                    || !data(old) || !data(page))
                {
                    break;
                }
            }
            if (i == next.size())
            {
                bool changed = false;
                for (i = 0; i < next.size(); ++i)
                {
#ifdef OK_TABLE_VISIT
                    OK_TABLE_VISIT();
#endif
                    if (previous[i].flags != next[i].flags)
                    {
                        tables.write(next[i]);
                        changed = true;
                    }
                }
                if (changed)
                {
                    tables.settle();
                }
                return {};
            }
        }
    }
    const auto new_code = [](const PageMapping* before, const PageMapping* after)
    {
        return SyncCode && after && (after->flags & page_execute)
               && (!before || !(before->flags & page_execute) || before->physical_address != after->physical_address);
    };
    const auto in_place = [&](const PageMapping* before, const PageMapping* after)
    {
        return before && before->flags && after && after->flags && before->physical_address == after->physical_address
               && !((before->flags & page_write) && (after->flags & page_execute))
               && !((before->flags & page_execute) && (after->flags & page_write)) && !new_code(before, after);
    };
    bool revoke = false, install = false;
    if (next.empty())
    {
        revoke = true;
    }
    else
    {
        auto prepared = for_each_change(
            previous,
            next,
            [&](const PageMapping* before, const PageMapping* after)
            {
                revoke |= (before && before->flags) || new_code(before, after);
                install |= after && after->flags && !in_place(before, after);
                return after ? tables.prepare(*after, before && before->flags) : Status{};
            }
        );
        if (!prepared)
        {
            return tables.staged.discard(prepared);
        }
        tables.staged.commit(tables);
    }
    bool settle = false, drain_writers = false;
    if (revoke)
    {
        static_cast<void>(for_each_change(
            previous,
            next,
            [&](const PageMapping* before, const PageMapping* after)
            {
                if (in_place(before, after))
                {
                    tables.write(*after);
                    settle = true;
                }
                else if (before && before->flags)
                {
                    tables.clear(before->virtual_address);
                    settle = true;
                    if (new_code(before, after) && (before->flags & page_write)
                        && before->physical_address == after->physical_address)
                    {
                        drain_writers = true;
                    }
                }
                else if (new_code(before, after))
                {
                    settle = true;
                }
                return Status{};
            }
        ));
    }
    if (drain_writers)
    {
        // A hart might re-enter during the drain, before the last write.
        tables.settle();
    }
    if (settle)
    {
        tables.settle();
    }
    if (!install)
    {
        return {};
    }
    static_cast<void>(for_each_change(
        previous,
        next,
        [&](const PageMapping* before, const PageMapping* after)
        {
            if (after && after->flags && !in_place(before, after))
            {
                tables.write(*after);
            }
            return Status{};
        }
    ));
    if constexpr (PublishNew)
    {
        tables.publish();
    }
    return {};
}

// Called under mm before taking module_maps, since quiescence can wait.
#if defined(__riscv) && __riscv_xlen == 64
void prepare_device_code(const AddressSpace& space);
#else
inline void prepare_device_code(const AddressSpace&)
{
}
#endif

// Driver-backed pages (insert_device_page) of a uniprocessor backend whose
// refill or user copies read records: one cache for every space, keyed by a
// value that names one live space (a slot key or root table address), so a
// page costs no per-space storage. Entries are found through hash chains; a
// refill gets here only after the records missed. A full cache evicts round
// robin; the backend clears an evicted page's leaf where it has tables, and
// the page faults again when touched. That is slow for a program that walks
// more pages than fit, so N covers the pictures of a whole desktop.
// Serialized by the backend's caller (these profiles run one CPU; the
// runtime holds module_maps).
template <usize N>
class DevicePageCache
{
public:
    // Key 0 is a free entry.
    struct Entry
    {
        uptr key{};
        PageMapping page{};
    };

    static constexpr usize capacity = N;

    [[nodiscard]] const PageMapping* find(uptr key, uptr address) const
    {
        const u16 found = key ? lookup(key, address & ~uptr{page_size - 1}) : u16{0};
        return found ? &slots_[found - 1].entry.page : nullptr;
    }

    // Places `page` for `key`, replacing that page's entry if present, else a
    // free one, else the next in turn. Returns the entry it displaced (key 0
    // when none: a free slot or the same page).
    Entry insert(uptr key, const PageMapping& page)
    {
        if (const u16 found = lookup(key, page.virtual_address))
        {
            slots_[found - 1].entry.page = page;
            return {};
        }
        Entry displaced{};
        u16 slot = free_;
        if (slot)
        {
            free_ = slots_[slot - 1].next;
        }
        else if (used_ < N)
        {
            slot = static_cast<u16>(++used_);
        }
        else
        {
            slot = static_cast<u16>(next_ + 1);
            next_ = (next_ + 1) % N;
            displaced = slots_[slot - 1].entry;
            unlink(slot);
            ++evictions_;
        }
        auto& head = heads_[bucket(key, page.virtual_address)];
        slots_[slot - 1] = {{key, page}, head};
        head = slot;
        return displaced;
    }

    // Clears the entries of `key` in [address, address + pages * page_size)
    // (every entry of `key` when pages is 0), calling each(entry) first.
    template <typename F>
    usize clear(uptr key, uptr address, usize pages, F&& each)
    {
        usize cleared = 0;
        if (!key)
        {
            return 0;
        }
        const auto drop = [&](u16 slot)
        {
            each(slots_[slot - 1].entry);
            unlink(slot);
            slots_[slot - 1] = {{}, free_};
            free_ = slot;
            ++cleared;
        };
        if (pages && pages < used_)
        {
            for (usize i = 0; i < pages; ++i)
            {
                if (const u16 found = lookup(key, address + i * page_size))
                {
                    drop(found);
                }
            }
            return cleared;
        }
        for (usize i = 0; i < used_; ++i)
        {
            const auto& entry = slots_[i].entry;
            if (entry.key == key
                && (pages == 0
                    || (entry.page.virtual_address >= address
                        && (entry.page.virtual_address - address) / page_size < pages)))
            {
                drop(static_cast<u16>(i + 1));
            }
        }
        return cleared;
    }

    [[nodiscard]] usize live() const
    {
        usize count = 0;
        for (usize i = 0; i < used_; ++i)
        {
            count += slots_[i].entry.key ? 1 : 0;
        }
        return count;
    }

    [[nodiscard]] usize evictions() const
    {
        return evictions_;
    }

private:
    static_assert(N > 0 && N < 0xffff, "slot numbers are 16 bits, 0 for none");
    static constexpr usize buckets = std::bit_ceil(N);

    struct Slot
    {
        Entry entry{};
        u16 next{}; // in its chain or among the free ones: slot + 1, 0 at the end
    };

    // Neighbouring pages of one space never share a chain.
    static usize bucket(uptr key, uptr page)
    {
        const u32 space = static_cast<u32>(key ^ (key >> 12)) * 0x9e3779b1u;
        return (static_cast<u32>(page / page_size) + (space >> 16)) & (buckets - 1);
    }

    u16 lookup(uptr key, uptr page) const
    {
        u16 slot = heads_[bucket(key, page)];
        while (slot && (slots_[slot - 1].entry.key != key || slots_[slot - 1].entry.page.virtual_address != page))
        {
            slot = slots_[slot - 1].next;
        }
        return slot;
    }

    void unlink(u16 slot)
    {
        const auto& entry = slots_[slot - 1].entry;
        u16* link = &heads_[bucket(entry.key, entry.page.virtual_address)];
        while (*link != slot)
        {
            link = &slots_[*link - 1].next;
        }
        *link = slots_[slot - 1].next;
    }

    std::array<Slot, N> slots_{};
    std::array<u16, buckets> heads_{};
    u16 free_{};
    usize used_{}, next_{};
    usize evictions_{};
};

// 32 MiB: about ten full-screen pictures of 1024x768.
inline constexpr usize device_page_cache_entries = 8192;
} // namespace ok::arch::execution
