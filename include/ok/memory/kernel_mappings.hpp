#pragma once

// Kernel virtual mappings for native modules (GPU plan stage K1, row 3):
// vmap of page arrays and ioremap of device ranges, uncached or
// write-combining, with TLB invalidation on unmap. Module code reaches it
// through ok/core/module_services.hpp; the loader owns one instance.
//
// Two kinds of profile, chosen at build time by the backend
// (ok/arch/kernel_mappings.hpp):
//
//   window   the kernel runs translated and owns a window of 4 KiB kernel
//            pages it can change one at a time (x86_64, aarch64, ppc).
//            Every mapping takes a run of window pages plus one unmapped
//            guard page, so an overrun faults.
//   direct   the kernel runs untranslated (MMU off, M-mode, KSEG0/CKSEG0,
//            direct-map windows). A device range or a physically contiguous
//            page array gets the profile's direct alias with the closest
//            attribute it can express; a discontiguous page array needs
//            translation and is refused (unsupported).
//
// Every mapping reports the attribute it was granted: a profile that cannot
// express write-combining falls back to uncached (or, for RAM on a profile
// whose RAM is always cached, to cached), and the caller sees which.
//
// Unmap on a window profile clears the entries and invalidates this CPU's
// TLB at once, then starts a shootdown (an IPI-driven flush generation on
// x86_64; a broadcast invalidation that completes at once on aarch64; the
// uniprocessor ppc needs none). The window pages stay reserved ("retiring")
// until every online CPU has flushed that generation, so a virtual address
// is never reused while another CPU may still translate it. purge() frees
// the flushed ones; it can wait for the rest.
//
// Ownership: a mapping belongs to the module slot that made it. A module that
// unloads with a live mapping is never released (defunct), like one holding
// memory. Mapping a page does not take a reference on it: the caller keeps
// the pages allocated while they are mapped, as with Linux vmap.
//
// Locking: one kernel_mappings lock (rank 69, class A) guards the window
// bitmap and the records. Entries are written outside it: a run of window
// pages belongs to one record from allocation until purge.

#include "ok/core/concepts.hpp"
#include "ok/core/types.hpp"
#include "ok/memory/module_memory.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <concepts>
#include <span>

namespace ok::memory
{

// What the CPU may do with a mapping's bytes (Linux PAGE_KERNEL,
// pgprot_writecombine, pgprot_noncached).
enum class MappingAttribute : u8
{
    cached = 0,
    write_combining = 1,
    uncached = 2,
};

[[nodiscard]] constexpr bool valid_mapping_attribute(MappingAttribute attribute)
{
    return attribute == MappingAttribute::cached || attribute == MappingAttribute::write_combining
           || attribute == MappingAttribute::uncached;
}

// Page frames of kernel RAM (vmap) or a device range (ioremap).
enum class MappingKind : u8
{
    pages = 1,
    device = 2,
};

// One mapping as the module sees it. `address` is the first byte of what was
// asked for (an ioremap keeps the offset inside the first page); `size` the
// bytes asked for. `record` and `generation` name it for unmap.
struct KernelMapping
{
    uptr address{0};
    usize size{0};
    MappingAttribute granted{MappingAttribute::cached};
    MappingKind kind{MappingKind::pages};
    u16 record{0};
    u32 generation{0};
};

// A window the backend prepared: `pages` 4 KiB pages from `base`.
struct KernelWindow
{
    uptr base{0};
    usize pages{0};
};

inline constexpr usize kernel_mapping_page = 4096;
inline constexpr usize kernel_mapping_records = 128;
// The window bitmap's capacity (64 MiB of 4 KiB pages).
inline constexpr usize kernel_window_max_pages = 16384;
// The longest page array one vmap takes (4 MiB).
inline constexpr usize kernel_mapping_max_array = 1024;
// How long purge(wait) waits for other CPUs' flushes before it reports busy.
inline constexpr u64 kernel_mapping_flush_timeout_ns = 2'000'000'000ULL;

// A profile's mapping mechanism, chosen statically (ok/arch/kernel_mappings.hpp
// in the kernel, recording backends in the hosted model).
template <typename B>
concept KernelMappingBackend =
    requires(uptr va, u64 pa, usize pages, MappingAttribute attribute, MappingKind kind, u64 generation) {
        { B::window } -> std::convertible_to<bool>;
        // The attribute this profile gives a request (a static table).
        { B::grant(attribute, kind) } -> std::same_as<MappingAttribute>;
        // Window profiles: makes the window usable (page tables, PAT, kernel
        // translation) and reports it; called once, under no lock.
        { B::prepare() } -> std::same_as<Result<KernelWindow>>;
        { B::install(va, pa, attribute) } -> std::same_as<void>;
        { B::clear(va) } -> std::same_as<void>;
        // Invalidates this CPU's translations of [va, va + pages pages).
        { B::flush_local(va, pages) } -> std::same_as<void>;
        // Starts the flush of every other online CPU and returns its generation;
        // flushed() reports when all of them passed it; kick() prods the CPUs
        // that have not.
        { B::shootdown() } -> std::same_as<u64>;
        { B::flushed(generation) } -> std::same_as<bool>;
        { B::kick(generation) } -> std::same_as<void>;
        { B::now_ns() } -> std::same_as<u64>;
        // Direct profiles: the alias of a contiguous physical range.
        { B::direct(pa, pages, attribute, kind) } -> std::same_as<Result<uptr>>;
    };

struct KernelMappingUsage
{
    usize mappings{}; // Live mappings (window and direct).
    usize pages{};    // Window or direct pages they span.
};

struct KernelWindowState
{
    bool prepared{false};
    KernelWindow window{};
    usize used_pages{}; // Live and retiring, guard pages included.
    usize live{};       // Live records.
    usize retiring{};   // Unmapped, waiting for other CPUs' flushes.
    u64 shootdowns{};   // Unmaps that started a shootdown.
};

class KernelMappings final : private NonCopyable
{
public:
    Status bind(ModuleMemory& memory);

    [[nodiscard]] bool bound() const
    {
        return memory_ != nullptr && memory_->bound();
    }

    // A module takes `slot`: it must hold no live mapping.
    Status open(usize slot);
    [[nodiscard]] bool clean(usize slot) const;
    [[nodiscard]] KernelMappingUsage usage(usize slot) const;
    [[nodiscard]] KernelWindowState state() const;

    // vmap: `pages` frames of allocated kernel RAM, in order, at one virtual
    // range.
    template <KernelMappingBackend B>
    Result<KernelMapping> map_pages(usize slot, std::span<const PhysicalFrame> pages, MappingAttribute attribute);
    // ioremap: a device range that does not overlap managed RAM.
    template <KernelMappingBackend B>
    Result<KernelMapping> map_device(usize slot, u64 physical, usize size, MappingAttribute attribute);
    // Unmaps a live mapping of `slot`; a stale, foreign or repeated unmap is
    // refused without changing anything.
    template <KernelMappingBackend B>
    Status unmap(usize slot, const KernelMapping& mapping);
    // Frees retiring window pages every CPU has flushed. With `wait`, prods
    // and waits for the others (no lock held), up to the flush timeout.
    template <KernelMappingBackend B>
    Status purge(bool wait);

private:
    enum class RecordState : u8
    {
        free,
        live,
        retiring,
    };

    struct Record
    {
        RecordState state{RecordState::free};
        MappingKind kind{MappingKind::pages};
        MappingAttribute granted{MappingAttribute::cached};
        bool windowed{false};
        u16 slot{0};
        u32 generation{0};
        usize first{0};  // First window page (windowed).
        usize pages{0};  // Pages mapped (the guard page not included).
        uptr address{0}; // As handed out.
        u64 physical{0}; // First page's physical address (direct and device).
        u64 flush{0};    // Shootdown generation (retiring).
    };

    using Lock = smp::FineLock<smp::LockRank::kernel_mappings>;
    using Guard = Lock::Guard;

    [[nodiscard]] Status valid_slot(usize slot) const;
    template <KernelMappingBackend B>
    Status ensure_window();
    // Under the lock: a free record and `pages` + 1 free window pages.
    Result<usize> reserve_locked(usize slot, usize pages, bool windowed);
    void release_locked(Record& record);
    [[nodiscard]] bool overlaps_ram(u64 physical, usize size) const;
    Result<KernelMapping> publish_locked(
        usize index,
        usize slot,
        MappingKind kind,
        MappingAttribute granted,
        uptr address,
        usize size,
        u64 physical
    );
    [[nodiscard]] Record* live_record(usize slot, const KernelMapping& mapping);

    mutable Lock lock_{};
    ModuleMemory* memory_{nullptr};
    bool prepared_{false};
    bool prepare_failed_{false};
    Status prepare_status_{};
    KernelWindow window_{};
    usize hint_{0};
    u32 next_generation_{1};
    u64 shootdowns_{0};
    std::array<u64, kernel_window_max_pages / 64> bitmap_{};
    std::array<Record, kernel_mapping_records> records_{};
};

template <KernelMappingBackend B>
Status KernelMappings::ensure_window()
{
    if constexpr (!B::window)
    {
        return Status::unsupported("this profile maps through direct aliases");
    }
    else
    {
        {
            Guard guard(lock_);
            if (prepared_)
            {
                return Status::success();
            }
            if (prepare_failed_)
            {
                return prepare_status_;
            }
        }
        // Preparation runs once from the first mapping (the loader serializes
        // module loads, and modules map from init or later).
        auto window = B::prepare();
        Guard guard(lock_);
        if (prepared_)
        {
            return Status::success();
        }
        if (!window)
        {
            prepare_failed_ = true;
            prepare_status_ = window.status();
            return window.status();
        }
        window_ = window.value();
        if (window_.pages > kernel_window_max_pages)
        {
            window_.pages = kernel_window_max_pages;
        }
        prepared_ = true;
        return Status::success();
    }
}

template <KernelMappingBackend B>
Result<KernelMapping> KernelMappings::map_pages(
    usize slot,
    std::span<const PhysicalFrame> pages,
    MappingAttribute attribute
)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (pages.empty() || pages.size() > kernel_mapping_max_array)
    {
        return Status::invalid_argument("vmap page array is empty or too long");
    }
    if (!valid_mapping_attribute(attribute))
    {
        return Status::invalid_argument("mapping attribute is invalid");
    }
    const usize page = memory_->frames()->page_size();
    if (page != kernel_mapping_page)
    {
        return Status::unsupported("kernel mappings need 4 KiB frames");
    }
    // Every frame must be allocated kernel RAM, page-aligned.
    std::array<u64, kernel_mapping_max_array> physical{};
    bool contiguous = true;
    for (usize i = 0; i < pages.size(); ++i)
    {
        if ((pages[i].address & (page - 1)) != 0)
        {
            return Status::invalid_argument("vmap page is not page-aligned");
        }
        auto address = memory_->physical(pages[i].address, page);
        if (!address)
        {
            return address.status();
        }
        physical[i] = address.value();
        if (i != 0 && physical[i] != physical[i - 1] + page)
        {
            contiguous = false;
        }
    }
    const auto granted = B::grant(attribute, MappingKind::pages);
    if constexpr (B::window)
    {
        if (auto status = ensure_window<B>(); !status)
        {
            return status;
        }
        usize index;
        {
            Guard guard(lock_);
            auto reserved = reserve_locked(slot, pages.size(), true);
            if (!reserved)
            {
                return reserved.status();
            }
            index = reserved.value();
        }
        auto& record = records_[index];
        const uptr base = window_.base + record.first * page;
        for (usize i = 0; i < pages.size(); ++i)
        {
            B::install(base + i * page, physical[i], granted);
        }
        Guard guard(lock_);
        return publish_locked(index, slot, MappingKind::pages, granted, base, pages.size() * page, physical[0]);
    }
    else
    {
        if (!contiguous)
        {
            return Status::unsupported("a discontiguous page array needs kernel translation on this profile");
        }
        auto address = B::direct(physical[0], pages.size(), granted, MappingKind::pages);
        if (!address)
        {
            return address.status();
        }
        Guard guard(lock_);
        auto reserved = reserve_locked(slot, pages.size(), false);
        if (!reserved)
        {
            return reserved.status();
        }
        return publish_locked(
            reserved.value(),
            slot,
            MappingKind::pages,
            granted,
            address.value(),
            pages.size() * page,
            physical[0]
        );
    }
}

template <KernelMappingBackend B>
Result<KernelMapping> KernelMappings::map_device(usize slot, u64 physical, usize size, MappingAttribute attribute)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    if (size == 0 || physical + (size - 1) < physical)
    {
        return Status::invalid_argument("device range is empty or wraps");
    }
    if (!valid_mapping_attribute(attribute) || attribute == MappingAttribute::cached)
    {
        return Status::invalid_argument("device ranges map uncached or write-combining");
    }
    if (overlaps_ram(physical, size))
    {
        return Status::invalid_argument("device range overlaps managed RAM");
    }
    const u64 page = kernel_mapping_page;
    const u64 first = physical & ~(page - 1);
    const u64 offset = physical - first;
    const u64 span = (offset + size + page - 1) / page;
    if (span > kernel_window_max_pages)
    {
        return Status::invalid_argument("device range is larger than the mapping window");
    }
    const auto pages = static_cast<usize>(span);
    const auto granted = B::grant(attribute, MappingKind::device);
    if constexpr (B::window)
    {
        if (auto status = ensure_window<B>(); !status)
        {
            return status;
        }
        usize index;
        {
            Guard guard(lock_);
            auto reserved = reserve_locked(slot, pages, true);
            if (!reserved)
            {
                return reserved.status();
            }
            index = reserved.value();
        }
        auto& record = records_[index];
        const uptr base = window_.base + record.first * kernel_mapping_page;
        for (usize i = 0; i < pages; ++i)
        {
            B::install(base + i * kernel_mapping_page, first + i * page, granted);
        }
        Guard guard(lock_);
        return publish_locked(index, slot, MappingKind::device, granted, base + static_cast<uptr>(offset), size, first);
    }
    else
    {
        auto address = B::direct(first, pages, granted, MappingKind::device);
        if (!address)
        {
            return address.status();
        }
        Guard guard(lock_);
        auto reserved = reserve_locked(slot, pages, false);
        if (!reserved)
        {
            return reserved.status();
        }
        return publish_locked(
            reserved.value(),
            slot,
            MappingKind::device,
            granted,
            address.value() + static_cast<uptr>(offset),
            size,
            first
        );
    }
}

template <KernelMappingBackend B>
Status KernelMappings::unmap(usize slot, const KernelMapping& mapping)
{
    if (auto status = valid_slot(slot); !status)
    {
        return status;
    }
    uptr base;
    usize pages;
    {
        Guard guard(lock_);
        auto* record = live_record(slot, mapping);
        if (record == nullptr)
        {
            return Status::invalid_argument("not a live mapping of this module");
        }
        if (!record->windowed)
        {
            release_locked(*record);
            return Status::success();
        }
        // Retiring from here: no second unmap, and the pages stay reserved.
        record->state = RecordState::retiring;
        record->flush = ~u64{0};
        base = window_.base + record->first * kernel_mapping_page;
        pages = record->pages;
    }
    for (usize i = 0; i < pages; ++i)
    {
        B::clear(base + i * kernel_mapping_page);
    }
    B::flush_local(base, pages);
    const u64 generation = B::shootdown();
    {
        Guard guard(lock_);
        records_[mapping.record].flush = generation;
        ++shootdowns_;
    }
    return purge<B>(false);
}

template <KernelMappingBackend B>
Status KernelMappings::purge(bool wait)
{
    if (!bound())
    {
        return Status::not_initialized("kernel mappings are not bound");
    }
    const u64 deadline = wait ? B::now_ns() + kernel_mapping_flush_timeout_ns : 0;
    for (;;)
    {
        u64 pending = 0;
        {
            Guard guard(lock_);
            for (auto& record : records_)
            {
                if (record.state != RecordState::retiring || record.flush == ~u64{0})
                {
                    continue;
                }
                if (B::flushed(record.flush))
                {
                    release_locked(record);
                }
                else if (pending == 0 || record.flush > pending)
                {
                    pending = record.flush;
                }
            }
        }
        if (pending == 0 || !wait)
        {
            return Status::success();
        }
        if (!smp::check_class_wait("kernel mapping shootdown"))
        {
            return Status::denied("cannot wait for a shootdown in this context");
        }
        smp::rcu_checkpoint();
        B::kick(pending);
        if (B::now_ns() > deadline)
        {
            return Status::busy("another CPU has not flushed retired kernel mappings");
        }
    }
}

} // namespace ok::memory
