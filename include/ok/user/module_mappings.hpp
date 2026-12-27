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
#include "ok/smp/lock.hpp"

#include <array>
#include <concepts>
#include <optional>

namespace ok::user
{
namespace hw = arch::execution;

inline constexpr usize module_mapping_capacity = 256;
// Slots that only a replacement of an area takes, while a fault still keeps the
// slot of the old one.
inline constexpr usize module_mapping_spares = 8;

// What the table needs from the kernel. A process is named by an opaque
// owner pointer (its sched::ProcessResources in the kernel).
//   clear(owner, address, pages): remove the driver-backed translations of the
//     range in the owner's current space; returns the space root the caller
//     must quiesce (0 for none). Under module_maps.
//   insert(owner, page): install one translation (the caller holds the
//     owner's mm). Under module_maps.
//   quiesce(root): wait until no CPU or kernel window uses a translation of
//     the root cleared before. With no lock held.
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
        u32 pins{}; // One until removal quiesces, plus one per fault.
        u8 flags{};
        bool used{};
        bool read_only{}; // For good: protect() cannot add writing.

        [[nodiscard]] uptr end() const
        {
            return begin + pages * hw::page_size;
        }
    };

    struct Statistics
    {
        usize areas{}, made{}, closed{}, opened{}, faults{}, installs{}, stale{}, zaps{}, zapped_areas{}, cleared{};
    };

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
        bool read_only = false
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
        auto* area = available_locked() ? free_locked() : nullptr;
        if (!area)
        {
            return Status::no_memory("module mapping table is full");
        }
        *area = {owner, begin, pages, file, object, first_page, next_generation(), 0, 1, flags, true, read_only};
        ++statistics_.made;
        return static_cast<u32>(area - areas_.data());
    }

    // MAP_FIXED: takes the slot of the area that will replace [begin, end)
    // before anything is removed. A full table has room when an area goes for
    // it. fill() or cancel() must follow under the same hold of the owner's mm.
    Result<u32> reserve(const void* owner, uptr begin, uptr end)
    {
        const Guard guard(lock_);
        bool room = available_locked() != 0;
        for (const auto& area : areas_)
        {
            room |= area.used && area.owner == owner && area.begin >= begin && area.end() <= end;
        }
        auto* area = room ? free_locked() : nullptr;
        if (!area)
        {
            return Status::no_memory("module mapping table is full");
        }
        area->pins = 1;
        return static_cast<u32>(area - areas_.data());
    }

    void cancel(u32 slot)
    {
        const Guard guard(lock_);
        areas_[slot] = {};
    }

    // Like add(), in a reserved slot and a range that the caller has emptied.
    void fill(
        u32 slot,
        const void* owner,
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
        areas_[slot] = {owner, begin, pages, file, object, first_page, next_generation(), 0, 1, flags, true, read_only};
        ++statistics_.made;
    }

    // Whether any area of `owner` meets [begin, end), and the highest end of
    // those that do (first-fit placement steps past it).
    [[nodiscard]] std::optional<uptr> occupied(const void* owner, uptr begin, uptr end) const
    {
        const Guard guard(lock_);
        std::optional<uptr> last;
        for (const auto& area : areas_)
        {
            if (area.used && area.owner == owner && area.begin < end && begin < area.end())
            {
                if (!last || area.end() > *last)
                {
                    last = area.end();
                }
            }
        }
        return last;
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
        for (const auto& area : areas_)
        {
            count += area.used && area.owner == owner;
        }
        return count;
    }

    // Pair each successful prepare with finish, even if no callback runs.
    std::optional<ModuleFaultTicket> prepare(const void* owner, uptr address)
    {
        const Guard guard(lock_);
        for (auto& area : areas_)
        {
            if (area.used && area.owner == owner && address >= area.begin && address < area.end())
            {
                ++area.pins;
                ++statistics_.faults;
                const uptr page = address & ~uptr{hw::page_size - 1};
                return ModuleFaultTicket{
                    static_cast<u32>(&area - areas_.data()),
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
        if (ticket.slot >= areas_.size())
        {
            return ModuleCommit::failed;
        }
        auto& area = areas_[ticket.slot];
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
    // the number of areas it touched. A fault that commits between two
    // chunks installs into an area a later chunk still zaps.
    Result<usize> zap(const void* object, u64 first_page, u64 pages)
    {
        usize touched = 0;
        const u64 last = pages == 0 || first_page + pages < first_page ? ~u64{0} : first_page + pages;
        {
            const Guard guard(lock_);
            ++statistics_.zaps;
        }
        for (usize cursor = 0; cursor < areas_.size();)
        {
            Pending pending;
            {
                const Guard guard(lock_);
                for (; cursor < areas_.size() && pending.room(); ++cursor)
                {
                    auto& area = areas_[cursor];
                    if (!area.used || area.object != object)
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
        }
        return touched;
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
        if (cursor == 0)
        {
            // A split needs a free slot: check first, so a refusal changes nothing.
            usize splits = 0;
            for (const auto& area : areas_)
            {
                splits += area.used && area.owner == owner && area.begin < begin && area.end() > end;
            }
            if (splits > available_locked())
            {
                return Status::no_memory("module mapping table is full");
            }
        }
        for (; cursor < areas_.size(); ++cursor)
        {
            auto& area = areas_[cursor];
            if (!area.used || area.owner != owner || area.end() <= begin || area.begin >= end)
            {
                continue;
            }
            if (!pending.room())
            {
                return false;
            }
            const uptr cut_begin = begin > area.begin ? begin : area.begin;
            const uptr cut_end = end < area.end() ? end : area.end();
            clear_locked(area, cut_begin, (cut_end - cut_begin) / hw::page_size, pending);
            if (cut_begin == area.begin && cut_end == area.end())
            {
                area.used = false;
                pending.add_call({.slot = static_cast<u32>(cursor)});
                ++statistics_.closed;
                continue;
            }
            ++area.generation; // A fault prepared before the cut asks again.
            if (cut_begin > area.begin && cut_end < area.end())
            {
                auto* tail = free_locked();
                if (!tail || !backend_.reference(area.file))
                {
                    return Status::fault("module mapping split lost its slot");
                }
                const usize skipped = (cut_end - area.begin) / hw::page_size;
                *tail = {
                    owner,
                    cut_end,
                    area.pages - skipped,
                    area.file,
                    area.object,
                    area.first_page + skipped,
                    next_generation(),
                    0,
                    1,
                    area.flags,
                    true,
                    area.read_only
                };
                area.pages = (cut_begin - area.begin) / hw::page_size;
                pending.add_call({.file = area.file, .object = area.object, .open = true});
                ++statistics_.opened;
                ++statistics_.made;
            }
            else if (cut_begin == area.begin)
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
    Result<bool> copy(const void* parent, const void* child, Pending& pending, usize& cursor)
    {
        const Guard guard(lock_);
        if (cursor == 0)
        {
            usize needed = 0;
            for (const auto& area : areas_)
            {
                needed += area.used && area.owner == parent;
            }
            if (needed > available_locked())
            {
                return Status::no_memory("module mapping table is full");
            }
        }
        for (; cursor < areas_.size(); ++cursor)
        {
            const auto area = areas_[cursor];
            if (!area.used || area.owner != parent)
            {
                continue;
            }
            if (!pending.room())
            {
                return false;
            }
            auto* copy = free_locked();
            if (!copy || !backend_.reference(area.file))
            {
                return Status::fault("module mapping copy lost its slot");
            }
            *copy = area;
            copy->owner = child;
            copy->generation = next_generation();
            copy->zap = 0;
            copy->pins = 1;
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
        for (auto& area : areas_)
        {
            if (area.used && area.owner == owner && area.begin >= begin && area.end() <= end)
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
        for (const auto& area : areas_)
        {
            copy.areas += area.used;
        }
        return copy;
    }

    // A copy of one area (tests and diagnostics).
    [[nodiscard]] std::optional<Area> area(u32 slot) const
    {
        const Guard guard(lock_);
        if (slot >= areas_.size() || !areas_[slot].used)
        {
            return std::nullopt;
        }
        return areas_[slot];
    }

private:
    using Lock = smp::RankedSpinLock<smp::LockRank::module_maps>;
    using Guard = Lock::Guard;

    friend Pending;

    // Removal and the last fault can finish in either order.
    Status unpin(usize slot)
    {
        ModuleFile* file;
        void* object;
        {
            const Guard guard(lock_);
            auto& area = areas_[slot];
            if (--area.pins)
            {
                return Status::success();
            }
            file = area.file;
            object = area.object;
            area = {};
        }
        file->operations->map_close(*file, object);
        return backend_.put(file);
    }

    Result<usize> admit_protection_locked(const void* owner, uptr begin, uptr end, u8 flags) const
    {
        usize pages = 0;
        bool read_only = false;
        for (const auto& area : areas_)
        {
            if (area.used && area.owner == owner && area.begin < end && begin < area.end())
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
        for (const auto& area : areas_)
        {
            if (area.used && area.owner == owner && area.begin < end && begin < area.end())
            {
                return true;
            }
        }
        return false;
    }

    // Slots that new areas may take: the spares are not among them.
    [[nodiscard]] usize available_locked() const
    {
        usize taken = 0;
        for (const auto& area : areas_)
        {
            taken += area.pins != 0;
        }
        return taken < module_mapping_capacity ? module_mapping_capacity - taken : 0;
    }

    Area* free_locked()
    {
        for (auto& area : areas_)
        {
            if (!area.pins)
            {
                return &area;
            }
        }
        return nullptr;
    }

    u32 next_generation()
    {
        if (++generation_ == 0)
        {
            generation_ = 1;
        }
        return generation_;
    }

    void clear_locked(const Area& area, uptr address, usize pages, Pending& pending)
    {
        if (!pages)
        {
            return;
        }
        statistics_.cleared += pages;
        pending.add_root(backend_.clear(area.owner, address, pages));
    }

    mutable Lock lock_{};
    std::array<Area, module_mapping_capacity + module_mapping_spares> areas_{};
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
} // namespace ok::user::native
