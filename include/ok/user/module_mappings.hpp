#pragma once

// Driver-backed user mappings (GPU plan K2 row 15, docs/modules/module-files.md):
// the areas of module file mappings in every process, which are also the
// reverse map a zap walks. Header-inline so the hosted model drives the same
// code with a recording backend.
//
// An area is one mmap of a module file in one process: [begin, begin + pages
// * page_size) shows object pages [first_page, first_page + pages) of the
// object the module's mmap named. It holds one reference on the file. No page
// is translated when the area is made; a touch faults, the runtime asks the
// module for the frame with no lock held and installs it here (commit).
//
// Locking. `module_maps` (rank 44, class A) guards the table: areas, their
// generations, pins and zap counts. Inside it the table takes a file reference
// (module_files, 45) and the backend's translation writers (arch_spaces 64,
// page_pool 70 for a leaf table). No module code runs under it; the backend's
// quiesce (a wait for other CPUs) and every map_open, map_close and last file
// put run after it is dropped. The callers of add, remove, copy, detach
// and protect hold the owning process's mm, so an area's range
// is stable for mm holders; a zap holds only module_maps, so it never waits
// for a fault that holds mm while the module serves it.
//
// The fault protocol (prepare, callback, commit, finish) revalidates
// at commit: the area must still be the one prepare saw (slot and generation)
// with no zap since (zap count). Otherwise the caller asks the module again.

#include "ok/arch/execution.hpp"
#include "ok/core/module_files.hpp"
#include "ok/sched/task_table.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <concepts>
#include <new>
#include <optional>

namespace ok::user
{
namespace hw = arch::execution;

inline constexpr usize module_mapping_capacity = 4096;
inline constexpr usize module_mapping_owner_limit = 1024;
inline constexpr usize module_mapping_user_limit = 2048;
inline constexpr usize module_mapping_compositor_reserve = 256;
inline constexpr usize module_mapping_service_picture_reserve = 34; // Two per shell and engine.
inline constexpr usize module_mapping_chunk = 64;
// Slots that only a replacement of an area takes, while a fault still keeps the
// slot of the old one.
inline constexpr usize module_mapping_spares = 8;
inline constexpr usize module_mapping_pages =
    (module_mapping_capacity + module_mapping_compositor_reserve + module_mapping_service_picture_reserve
     + module_mapping_spares + module_mapping_chunk - 1)
    / module_mapping_chunk;

// What the table needs from the kernel. A process is named by an opaque
// owner pointer (its sched::ProcessResources in the kernel).
//   allocate_page / release_page: one kernel object page under module_maps.
//   clear(owner, address, pages): remove the driver-backed translations of the
//     range in the owner's current space; returns the space root the caller
//     must quiesce (0 for none). Under module_maps.
//   insert(owner, page): install one translation (the caller holds the
//     owner's mm). Under module_maps.
//   quiesce(root): wait until no CPU or kernel window uses a translation of
//     the root cleared before. Zero waits for all roots. With no lock held.
//   reference(file) / put(file): the module file table's get_file and fput.
template <typename B>
concept ModuleMappingBackend = requires(
    B& backend,
    const void* owner,
    uptr address,
    usize pages,
    const hw::PageMapping& page,
    ModuleFile* file,
    uptr root
) {
    { backend.allocate_page() } -> std::same_as<void*>;
    { backend.release_page(static_cast<void*>(nullptr)) };
    { backend.clear(owner, address, pages) } -> std::same_as<uptr>;
    { backend.insert(owner, page) } -> std::same_as<Status>;
    { backend.quiesce(root) };
    { backend.reference(file) } -> std::same_as<Status>;
    { backend.put(file) } -> std::same_as<Status>;
};

// Each ticket pins the area, including its object and file, until finish().
// The slot stays reserved even if the range or generation changes.
struct ModuleFaultTicket
{
    u32 slot{};
    u32 generation{};
    u32 zap{};
    ModuleFile* file{};
    void* object{};
    u64 page{};
    uptr address{};
    u8 flags{};
};

enum class ModuleCommit : u8
{
    installed, // The translation is in place (or another fault installed it).
    stale,     // The area went or was zapped since prepare: ask the module again.
    failed,    // The backend refused; the access fails.
};

template <ModuleMappingBackend Backend>
class ModuleMappingTable;

// Module calls, quiesces and file puts a table operation owes once its locks
// are dropped: run() does them in a safe order (quiesce the roots, then
// map_open, then drop removed areas' pins). Small enough for
// a kernel stack: an operation that would overflow it stops at a cursor, and
// its caller runs the calls and resumes (ModuleMappingTable::drain).
template <usize N = 16, usize Roots = 8>
class ModulePendingCalls
{
public:
    struct Call
    {
        ModuleFile* file{};
        void* object{};
        u32 slot{}; // A close drops the removed area's pin after quiescence.
        bool open{};
    };

    // Room for one more area's root and two calls.
    [[nodiscard]] bool room() const
    {
        return calls_ + 2 <= N && roots_count_ < Roots;
    }

    void add_root(uptr root)
    {
        if (!root)
        {
            return;
        }
        for (usize index = 0; index < roots_count_; ++index)
        {
            if (roots_[index] == root)
            {
                return;
            }
        }
        if (roots_count_ < roots_.size())
        {
            roots_[roots_count_++] = root;
        }
        else
        {
            overflow_ = true;
        }
    }

    void add_call(Call call)
    {
        if (calls_ < N)
        {
            list_[calls_++] = call;
        }
        else
        {
            overflow_ = true;
        }
    }

    template <ModuleMappingBackend Backend>
    Status run(ModuleMappingTable<Backend>& table)
    {
        // A zap cannot drop the lock and resume past a concurrent split.
        // With many address spaces a single wait covers all their windows.
        if constexpr (N == 0)
        {
            if (overflow_)
            {
                table.backend().quiesce(0);
                roots_count_ = 0;
                overflow_ = false;
                return {};
            }
        }
        Status result{};
        for (usize index = 0; index < roots_count_; ++index)
        {
            table.backend().quiesce(roots_[index]);
        }
        for (usize index = 0; index < calls_; ++index)
        {
            if (list_[index].open)
            {
                list_[index].file->operations->map_open(*list_[index].file, list_[index].object);
            }
        }
        for (usize index = 0; index < calls_; ++index)
        {
            if (!list_[index].open)
            {
                if (auto status = table.unpin(list_[index].slot); !status && result)
                {
                    result = status;
                }
            }
        }
        roots_count_ = calls_ = 0;
        if (overflow_)
        {
            return Status::overflow("module mapping pending calls overflowed");
        }
        return result;
    }

    [[nodiscard]] usize opens() const
    {
        usize count = 0;
        for (usize index = 0; index < calls_; ++index)
        {
            count += list_[index].open ? 1 : 0;
        }
        return count;
    }

    [[nodiscard]] usize closes() const
    {
        return calls_ - opens();
    }

    [[nodiscard]] usize roots() const
    {
        return roots_count_;
    }

private:
    std::array<Call, N> list_{};
    usize calls_{};
    std::array<uptr, Roots> roots_{};
    usize roots_count_{};
    bool overflow_{};
};

template <ModuleMappingBackend Backend>
class ModuleMappingTable
{
public:
    enum Pool : u8
    {
        ordinary,
        compositor_view,
        service_buffer
    };

    struct Area
    {
        const void* owner{};
        uptr begin{};
        usize pages{};
        ModuleFile* file{};
        void* object{};
        u64 first_page{};
        u32 generation{};
        u32 zap{};
        u32 uid{};
        u16 pins{}; // One until removal quiesces, plus one per fault.
        u8 flags{};
        bool used : 1 {};
        Pool reserved : 2 {};
        bool read_only : 1 {}; // For good: protect() cannot add writing.

        [[nodiscard]] uptr end() const
        {
            return begin + pages * hw::page_size;
        }
    };

    struct Statistics
    {
        usize areas{}, made{}, closed{}, opened{}, faults{}, installs{}, stale{}, zaps{}, zapped_areas{}, cleared{};
    };

    using Page = std::array<Area, module_mapping_chunk>;
    static_assert(sizeof(Page) <= hw::page_size);
    using Pending = ModulePendingCalls<>;

    constexpr ModuleMappingTable() = default;
    ModuleMappingTable(const ModuleMappingTable&) = delete;
    ModuleMappingTable& operator=(const ModuleMappingTable&) = delete;

    Backend& backend()
    {
        return backend_;
    }

    // A new area (the caller holds the owner's mm and gives the area its own
    // file reference, which the area's map_close drop returns).
    Result<u32> add(
        const void* owner,
        uptr begin,
        usize pages,
        ModuleFile* file,
        void* object,
        u64 first_page,
        u8 flags,
        bool read_only = false,
        u32 uid = 0,
        bool compositor = false,
        bool service_picture = false
    )
    {
        if (!owner || !file || !pages || (begin & (hw::page_size - 1)) || pages > (~uptr{0} - begin) / hw::page_size)
        {
            return Status::invalid_argument("invalid module mapping area");
        }
        const Guard guard(lock_);
        if (overlap_locked(owner, begin, begin + pages * hw::page_size))
        {
            return Status::already_exists("module mapping areas overlap");
        }
        const auto slot = allocate_locked(owner, uid, pool_locked(compositor, service_picture));
        if (slot == capacity)
        {
            return Status::no_memory("module mapping table is full");
        }
        fill_locked(slot, begin, pages, file, object, first_page, flags, read_only);
        return static_cast<u32>(slot);
    }

    // MAP_FIXED: takes the slot of the area that will replace [begin, end)
    // before anything is removed. A full table has room when an area goes for
    // it. fill() or cancel() must follow under the same hold of the owner's mm.
    Result<u32> reserve(
        const void* owner,
        uptr begin,
        uptr end,
        u32 uid = 0,
        bool compositor = false,
        bool service_picture = false
    )
    {
        const Guard guard(lock_);
        auto reserved = pool_locked(compositor, service_picture);
        bool replacing = false;
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            const auto& area = at(slot);
            // A replacement may borrow only against the account it will refund.
            const bool eligible = area.reserved == ordinary || (area.reserved == compositor_view && compositor)
                                  || (area.reserved == service_buffer && service_picture);
            if (area.used && area.uid == uid && eligible && area.begin >= begin && area.end() <= end)
            {
                reserved = area.reserved;
                replacing = true;
                break;
            }
        }
        const auto slot = allocate_locked(owner, uid, reserved, replacing);
        if (slot == capacity)
        {
            return Status::no_memory("module mapping table is full");
        }
        return static_cast<u32>(slot);
    }

    void cancel(u32 slot)
    {
        const Guard guard(lock_);
        release_locked(slot);
    }

    // Like add(), in a reserved slot and a range that the caller has emptied.
    void fill(
        u32 slot,
        uptr begin,
        usize pages,
        ModuleFile* file,
        void* object,
        u64 first_page,
        u8 flags,
        bool read_only
    )
    {
        const Guard guard(lock_);
        fill_locked(slot, begin, pages, file, object, first_page, flags, read_only);
    }

    // Whether any area of `owner` meets [begin, end), and the highest end of
    // those that do (first-fit placement steps past it).
    [[nodiscard]] std::optional<uptr> occupied(const void* owner, uptr begin, uptr end) const
    {
        const Guard guard(lock_);
        std::optional<uptr> last;
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            const auto& area = at(slot);
            if (area.used && area.begin < end && begin < area.end())
            {
                if (!last || area.end() > *last)
                {
                    last = area.end();
                }
            }
        }
        return last;
    }

    // A step of a first fit: from `begin` on, the place after the areas that leave
    // less than `size` bytes before or between them. `begin` itself when none is
    // in the way, otherwise ask again from the answer. Slots are in no order, so
    // one pass sorts the nearest few: a dense run of n areas takes about n / 32
    // passes and not one for each area.
    [[nodiscard]] uptr past(const void* owner, uptr begin, usize size) const
    {
        struct Extent
        {
            uptr begin;
            uptr end;
        };

        std::array<Extent, 32> nearest;
        usize count = 0;
        {
            const Guard guard(lock_);
            for (usize slot = 0; next_locked(slot, owner); ++slot)
            {
                const auto& area = at(slot);
                if (!area.used || area.end() <= begin
                    || (count == nearest.size() && area.begin > nearest[count - 1].begin))
                {
                    continue;
                }
                usize to = count < nearest.size() ? count++ : count - 1;
                for (; to && nearest[to - 1].begin > area.begin; --to)
                {
                    nearest[to] = nearest[to - 1];
                }
                nearest[to] = {area.begin, area.end()};
            }
        }
        for (usize i = 0; i < count && (nearest[i].begin <= begin || nearest[i].begin - begin < size); ++i)
        {
            begin = nearest[i].end;
        }
        return begin;
    }

    // Count whole areas' pages and check permanent restrictions before staging changes.
    Result<usize> admit_protection(const void* owner, uptr begin, uptr end, u8 flags) const
    {
        const Guard guard(lock_);
        return admit_protection_locked(owner, begin, end, flags);
    }

    [[nodiscard]] usize areas_of(const void* owner) const
    {
        const Guard guard(lock_);
        usize count = 0;
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            const auto& area = at(slot);
            count += area.used;
        }
        return count;
    }

    // Pair each successful prepare with finish, even if no callback runs.
    std::optional<ModuleFaultTicket> prepare(const void* owner, uptr address)
    {
        const Guard guard(lock_);
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            auto& area = at(slot);
            if (area.used && address >= area.begin && address < area.end())
            {
                if (area.pins == 0xffff)
                {
                    return std::nullopt;
                }
                ++area.pins;
                ++statistics_.faults;
                const uptr page = address & ~uptr{hw::page_size - 1};
                return ModuleFaultTicket{
                    static_cast<u32>(slot),
                    area.generation,
                    area.zap,
                    area.file,
                    area.object,
                    area.first_page + (page - area.begin) / hw::page_size,
                    page,
                    area.flags
                };
            }
        }
        return std::nullopt;
    }

    // Outside mm and module_maps: this may run the deferred map_close.
    Status finish(const ModuleFaultTicket& ticket)
    {
        return unpin(ticket.slot);
    }

    // Installs `page` (the ticket's address, the area's flags) if the area is
    // unchanged since prepare (the caller holds the owner's mm).
    ModuleCommit commit(const ModuleFaultTicket& ticket, hw::PageMapping page)
    {
        const Guard guard(lock_);
        if (!allocated(ticket.slot))
        {
            return ModuleCommit::failed;
        }
        auto& area = at(ticket.slot);
        if (!area.used || area.generation != ticket.generation || area.zap != ticket.zap)
        {
            ++statistics_.stale;
            return ModuleCommit::stale;
        }
        page.virtual_address = ticket.address;
        page.flags = area.flags;
        const auto status = backend_.insert(area.owner, page);
        if (!status && status.code() != StatusCode::already_exists)
        {
            return ModuleCommit::failed;
        }
        ++statistics_.installs;
        return ModuleCommit::installed;
    }

    // unmap_mapping_range: clears object pages [first_page, first_page +
    // pages) (pages 0: to the end) of `object` in every area that shows them
    // and moves those areas' zap counts, then quiesces the spaces. Returns
    // the number of areas it touched.
    Result<usize> zap(const void* object, u64 first_page, u64 pages)
    {
        return zap_areas([object](const Area& area) { return area.object == object; }, first_page, pages);
    }

    // The same for all that `file` maps, whatever the objects: one traversal
    // and one quiesce of each space. The pointer is only compared.
    Result<usize> zap_file(const ModuleFile* file)
    {
        return zap_areas([file](const Area& area) { return area.file == file; }, 0, 0);
    }

    // munmap and MAP_FIXED: the areas of `owner` lose [begin, end). An area
    // inside goes (map_close), one that sticks out is trimmed, one the range
    // splits in two keeps its head and gains a copy for its tail (map_open).
    // The caller holds the owner's mm; drain() runs the pending calls.
    // Returns true when done, false when `pending` filled first (resume with
    // the same cursor after running it).
    Result<bool> remove(const void* owner, uptr begin, uptr end, Pending& pending, usize& cursor)
    {
        const Guard guard(lock_);
        // A split is the only overlap, so it can reserve its slot before any cut.
        for (; next_locked(cursor, owner); ++cursor)
        {
            auto& area = at(cursor);
            if (!area.used || area.end() <= begin || area.begin >= end)
            {
                continue;
            }
            if (!pending.room())
            {
                return false;
            }
            const uptr cut_begin = begin > area.begin ? begin : area.begin;
            const uptr cut_end = end < area.end() ? end : area.end();
            const bool split = cut_begin > area.begin && cut_end < area.end();
            if (split)
            {
                const auto slot = allocate_locked(owner, area.uid);
                if (slot == capacity)
                {
                    return Status::no_memory("module mapping split");
                }
                if (auto status = backend_.reference(area.file); !status)
                {
                    release_locked(slot);
                    return status;
                }
                const usize skipped = (cut_end - area.begin) / hw::page_size;
                auto& tail = at(slot);
                tail = area;
                tail.reserved = ordinary;
                tail.begin = cut_end;
                tail.pages -= skipped;
                tail.first_page += skipped;
                tail.generation = next_generation();
                tail.zap = 0;
                tail.pins = 1;
                pending.add_call({.file = area.file, .object = area.object, .open = true});
                ++statistics_.opened;
                ++statistics_.made;
            }
            clear_locked(area, cut_begin, (cut_end - cut_begin) / hw::page_size, pending);
            if (cut_begin == area.begin && cut_end == area.end())
            {
                area.used = false;
                pending.add_call({.slot = static_cast<u32>(cursor)});
                ++statistics_.closed;
                continue;
            }
            ++area.generation; // A fault prepared before the cut asks again.
            if (cut_begin == area.begin)
            {
                const usize skipped = (cut_end - area.begin) / hw::page_size;
                area.first_page += skipped;
                area.pages -= skipped;
                area.begin = cut_end;
            }
            else
            {
                area.pages = (cut_begin - area.begin) / hw::page_size;
            }
        }
        return true;
    }

    // fork: every area of `parent` gains a copy for `child` (map_open, and a
    // file reference for the copy). The child's space holds no translation
    // yet. The caller holds the parent's mm. Resumable like remove().
    Result<bool> copy(const void* parent, const void* child, Pending& pending, usize& cursor, u32 uid = 0)
    {
        const Guard guard(lock_);
        usize available = available_locked(child, uid);
        if (cursor == 0)
        {
            usize needed = 0;
            for (usize slot = 0; next_locked(slot, parent); ++slot)
            {
                const auto& area = at(slot);
                needed += area.used;
            }
            if (needed > available)
            {
                return Status::no_memory("module mapping table is full");
            }
        }
        for (; next_locked(cursor, parent); ++cursor)
        {
            const auto area = at(cursor);
            if (!area.used)
            {
                continue;
            }
            if (!pending.room())
            {
                return false;
            }
            const auto slot = available ? take_locked(child, uid, ordinary) : capacity;
            if (slot == capacity)
            {
                return Status::no_memory("module mapping copy");
            }
            --available;
            if (auto status = backend_.reference(area.file); !status)
            {
                release_locked(slot);
                return status;
            }
            auto& copy = at(slot);
            copy = area;
            copy.owner = child;
            copy.uid = uid;
            copy.reserved = ordinary;
            copy.generation = next_generation();
            copy.zap = 0;
            copy.pins = 1;
            pending.add_call({.file = area.file, .object = area.object, .open = true});
            ++statistics_.opened;
            ++statistics_.made;
        }
        return true;
    }

    // Runs a resumable operation (remove, copy) to its end, running the
    // pending calls between chunks and after the last; `step(pending,
    // cursor)` is one call of it. Every pending call is run even after a
    // failure.
    template <typename Step>
    Status drain(Step&& step)
    {
        usize cursor = 0;
        for (;;)
        {
            Pending pending;
            const auto done = step(pending, cursor);
            const auto ran = pending.run(*this);
            if (!done)
            {
                return done.status();
            }
            if (!ran)
            {
                return ran;
            }
            if (done.value())
            {
                return Status::success();
            }
        }
    }

    // Process exit and exec: every area of `owner` goes (the caller holds the
    // owner's mm or the process is dead).
    Status detach(const void* owner)
    {
        return drain([&](Pending& pending, usize& cursor) { return remove(owner, 0, ~uptr{0}, pending, cursor); });
    }

    // mprotect over areas: an area wholly inside [begin, end) takes `flags`
    // and loses its translations (the next touch installs them with the new
    // access); a range that cuts an area is refused. Returns whether any area
    // met the range. The caller holds the owner's mm.
    Result<bool> protect(const void* owner, uptr begin, uptr end, u8 flags, Pending& pending)
    {
        const Guard guard(lock_);
        const auto pages = admit_protection_locked(owner, begin, end, flags);
        if (!pages)
        {
            return pages.status();
        }
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            auto& area = at(slot);
            if (area.used && area.begin >= begin && area.end() <= end)
            {
                area.flags = flags;
                ++area.generation;
                clear_locked(area, area.begin, area.pages, pending);
            }
        }
        return pages.value() != 0;
    }

    [[nodiscard]] Statistics statistics() const
    {
        const Guard guard(lock_);
        auto copy = statistics_;
        copy.areas = 0;
        for (usize slot = 0; next_locked(slot); ++slot)
        {
            const auto& area = at(slot);
            copy.areas += area.used;
        }
        return copy;
    }

    // A copy of one area (tests and diagnostics).
    [[nodiscard]] std::optional<Area> area(u32 slot) const
    {
        const Guard guard(lock_);
        if (!allocated(slot) || !at(slot).used)
        {
            return std::nullopt;
        }
        return at(slot);
    }

private:
    using Lock = smp::RankedSpinLock<smp::LockRank::module_maps>;
    using Guard = Lock::Guard;

    template <usize, usize>
    friend class ModulePendingCalls;

    // Removal and the last fault can finish in either order.
    Status unpin(usize slot)
    {
        ModuleFile* file;
        void* object;
        {
            const Guard guard(lock_);
            auto& area = at(slot);
            if (--area.pins)
            {
                return Status::success();
            }
            file = area.file;
            object = area.object;
            release_locked(slot);
        }
        file->operations->map_close(*file, object);
        return backend_.put(file);
    }

    Result<usize> admit_protection_locked(const void* owner, uptr begin, uptr end, u8 flags) const
    {
        usize pages = 0;
        bool read_only = false;
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            const auto& area = at(slot);
            if (area.used && area.begin < end && begin < area.end())
            {
                if (area.begin < begin || area.end() > end)
                {
                    return Status::invalid_argument("mprotect would split a module mapping");
                }
                read_only |= area.read_only;
                pages += area.pages;
            }
        }
        if (read_only && (flags & hw::page_write))
        {
            return Status::denied("the module only lets its pages be read");
        }
        return pages;
    }

    bool overlap_locked(const void* owner, uptr begin, uptr end) const
    {
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            const auto& area = at(slot);
            if (area.used && area.begin < end && begin < area.end())
            {
                return true;
            }
        }
        return false;
    }

    struct Chunk
    {
        Page* page{};
        u64 owners{};
        u32 users{};   // One UID, or a mask once the page mixes accounts.
        u16 charged{}; // Includes reservations and removed areas with fault pins.
        bool mixed{};

        static u32 user_bit(u32 uid)
        {
            return u32{1} << (uid & 31);
        }

        void charge(const void* owner, u32 uid)
        {
            owners |= owner_bit(owner);
            if (!charged)
            {
                users = uid;
            }
            else if (!mixed && users != uid)
            {
                users = user_bit(users);
                mixed = true;
            }
            if (mixed)
            {
                users |= user_bit(uid);
            }
            ++charged;
        }
    };

    static constexpr usize capacity = module_mapping_pages * module_mapping_chunk;

    [[nodiscard]] bool allocated(usize slot) const
    {
        return slot < capacity && chunks_[slot / module_mapping_chunk].page;
    }

    Area& at(usize slot) const
    {
        return (*chunks_[slot / module_mapping_chunk].page)[slot % module_mapping_chunk];
    }

    // A cursor names a stable slot even when other pages come and go between batches.
    bool next_locked(usize& slot) const
    {
        while (slot < capacity)
        {
            if (allocated(slot))
            {
                return true;
            }
            slot += module_mapping_chunk - slot % module_mapping_chunk;
        }
        return false;
    }

    // Collisions and bits left until the page empties only cost an extra scan.
    static u64 owner_bit(const void* owner)
    {
        const auto key = reinterpret_cast<uptr>(owner) >> 2;
        return u64{1} << ((key ^ (key >> 6) ^ (key >> 12)) & 63);
    }

    bool next_locked(usize& slot, const void* owner) const
    {
        // Every reservation, including a removed area pinned by a fault, counts.
        if (!taken_)
        {
            return false;
        }
        const auto bit = owner_bit(owner);
        while (slot < capacity)
        {
#ifdef OK_MODULE_CHUNK_VISIT
            OK_MODULE_CHUNK_VISIT();
#endif
            const auto& chunk = chunks_[slot / module_mapping_chunk];
            const usize end = slot + module_mapping_chunk - slot % module_mapping_chunk;
            if (chunk.owners & bit)
            {
                for (; slot < end; ++slot)
                {
                    if ((*chunk.page)[slot % module_mapping_chunk].owner == owner)
                    {
                        return true;
                    }
                }
            }
            slot = end;
        }
        return false;
    }

    void fill_locked(
        usize slot,
        uptr begin,
        usize pages,
        ModuleFile* file,
        void* object,
        u64 first_page,
        u8 flags,
        bool read_only
    )
    {
        auto& area = at(slot);
        area.begin = begin;
        area.pages = pages;
        area.file = file;
        area.object = object;
        area.first_page = first_page;
        area.generation = next_generation();
        area.flags = flags;
        area.read_only = read_only;
        area.used = true;
        ++statistics_.made;
    }

    Pool pool_locked(bool compositor, bool service_picture) const
    {
        if (compositor && reserved_ < module_mapping_compositor_reserve)
        {
            return compositor_view;
        }
        return service_picture && service_picture_ < module_mapping_service_picture_reserve ? service_buffer : ordinary;
    }

    usize user_charges_locked(u32 uid) const
    {
        usize count = 0;
        for (const auto& chunk : chunks_)
        {
            if (!chunk.mixed)
            {
                count += chunk.users == uid ? chunk.charged : 0;
                continue;
            }
            if (!(chunk.users & Chunk::user_bit(uid)))
            {
                continue;
            }
            for (const auto& area : *chunk.page)
            {
                count += area.uid == uid && area.reserved == ordinary;
            }
        }
        return count;
    }

    [[nodiscard]] usize available_locked(
        const void* owner,
        u32 uid,
        Pool reserved = ordinary,
        bool replacing = false
    ) const
    {
        if (!owner)
        {
            return 0;
        }
        usize local = 0;
        for (usize slot = 0; next_locked(slot, owner); ++slot)
        {
            ++local;
        }
        const usize extra = replacing ? module_mapping_spares : 0;
        const auto remaining = [extra](usize limit, usize count)
        { return count < limit + extra ? limit + extra - count : 0; };
        usize space = remaining(module_mapping_owner_limit, local);
        const usize regular = taken_ - reserved_ - service_picture_;
        const usize limit = reserved == compositor_view  ? module_mapping_compositor_reserve
                            : reserved == service_buffer ? module_mapping_service_picture_reserve
                                                         : module_mapping_capacity;
        const usize used = reserved == compositor_view  ? reserved_
                           : reserved == service_buffer ? service_picture_
                                                        : regular;
        // Replacements in different pools share the same eight spares.
        if (replacing && used >= limit)
        {
            const auto excess = [](usize count, usize bound) { return count > bound ? count - bound : 0; };
            if (excess(regular, module_mapping_capacity) + excess(reserved_, module_mapping_compositor_reserve)
                    + excess(service_picture_, module_mapping_service_picture_reserve)
                >= module_mapping_spares)
            {
                return 0;
            }
        }
        const usize global = remaining(limit, used);
        space = space < global ? space : global;
        if (!space || !uid || reserved != ordinary)
        {
            return space;
        }
        const usize allowance = remaining(module_mapping_user_limit, user_charges_locked(uid));
        return space < allowance ? space : allowance;
    }

    usize allocate_locked(const void* owner, u32 uid, Pool reserved = ordinary, bool replacing = false)
    {
        return available_locked(owner, uid, reserved, replacing) ? take_locked(owner, uid, reserved) : capacity;
    }

    // The caller has checked the allowance under this hold of module_maps.
    usize take_locked(const void* owner, u32 uid, Pool reserved)
    {
        Chunk* selected = nullptr;
        for (auto& chunk : chunks_)
        {
            if (chunk.page && chunk.charged < module_mapping_chunk)
            {
                selected = &chunk;
                break;
            }
            if (!selected && !chunk.page)
            {
                selected = &chunk;
            }
        }
        if (!selected)
        {
            return capacity;
        }
        if (!selected->page)
        {
            auto* storage = backend_.allocate_page();
            if (!storage)
            {
                return capacity;
            }
            selected->page = new (storage) Page{};
        }
        for (usize i = 0; i < module_mapping_chunk; ++i)
        {
            auto& area = (*selected->page)[i];
            if (!area.pins)
            {
                selected->charge(owner, reserved == ordinary ? uid : 0);
                ++taken_;
                reserved_ += reserved == compositor_view;
                service_picture_ += reserved == service_buffer;
                area.owner = owner;
                area.uid = uid;
                area.reserved = reserved;
                area.pins = 1;
                return (selected - chunks_.data()) * module_mapping_chunk + i;
            }
        }
        return capacity;
    }

    void release_locked(usize slot)
    {
        auto& chunk = chunks_[slot / module_mapping_chunk];
        reserved_ -= at(slot).reserved == compositor_view;
        service_picture_ -= at(slot).reserved == service_buffer;
        at(slot) = {};
        --taken_;
        if (!--chunk.charged)
        {
            backend_.release_page(chunk.page);
            chunk = {};
        }
    }

    u32 next_generation()
    {
        if (++generation_ == 0)
        {
            generation_ = 1;
        }
        return generation_;
    }

    template <typename Shows>
    Result<usize> zap_areas(Shows shows, u64 first_page, u64 pages)
    {
        usize touched = 0;
        const u64 last = pages == 0 || first_page + pages < first_page ? ~u64{0} : first_page + pages;
        // A split can put a tail behind a cursor as soon as the lock drops.
        ModulePendingCalls<0> pending;
        {
            const Guard guard(lock_);
            ++statistics_.zaps;
            for (usize cursor = 0; next_locked(cursor); ++cursor)
            {
                auto& area = at(cursor);
                if (!area.used || !shows(area))
                {
                    continue;
                }
                const u64 area_last = area.first_page + area.pages;
                const u64 from = first_page > area.first_page ? first_page : area.first_page;
                const u64 to = last < area_last ? last : area_last;
                if (from >= to)
                {
                    continue;
                }
                ++area.zap;
                ++touched;
                ++statistics_.zapped_areas;
                clear_locked(area, area.begin + (from - area.first_page) * hw::page_size, to - from, pending);
            }
        }
        if (auto status = pending.run(*this); !status)
        {
            return status;
        }
        return touched;
    }

    template <typename Calls>
    void clear_locked(const Area& area, uptr address, usize pages, Calls& pending)
    {
        if (!pages)
        {
            return;
        }
        statistics_.cleared += pages;
        pending.add_root(backend_.clear(area.owner, address, pages));
    }

    mutable Lock lock_{};
    std::array<Chunk, module_mapping_pages> chunks_{};
    usize taken_{}, reserved_{}, service_picture_{};
    u32 generation_{};
    Statistics statistics_{};
    Backend backend_{};
};

} // namespace ok::user

namespace ok::user::native
{
// The kernel's table's zap (src/user/runtime/module_files.cpp), linked only
// where the native runtime is: native_module_unmap_mapping_range calls it.
Status zap_module_mappings(const void* object, u64 first_page, u64 pages) __attribute__((weak));
// Everything one file maps: a revoked window compositor's pictures.
Status zap_module_file_mappings(const ModuleFile* file) __attribute__((weak));
} // namespace ok::user::native
