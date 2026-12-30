#pragma once

#include "ok/arch/bytes.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/user/native_mapping_pages.hpp"

namespace ok::user::native
{
// Copy-on-write sharing of private frames between a forked parent and child.
// A record keeps write access it is entitled to in `copy_on_write` while its
// `flags`, which every backend translates, withhold page_write. Shared
// anonymous, memfd and tmpfs frames keep write access. Ordinary shared
// files use the same withheld bit for dirty tracking, even with eager fork.
// The xmake option native_cow_fork (on by default) selects private sharing.
#ifdef OK_NATIVE_COW_FORK
inline constexpr bool copy_on_write_fork = true;
#else
inline constexpr bool copy_on_write_fork = false;
#endif

// Boot-lifetime counters for the runtime's diagnostics line. Faults resolve on
// several CPUs at once (under their own process's mm): word atomics, bumped by
// a load and a store, so a concurrent bump may be lost (statistics only).
struct CopyOnWriteStats
{
    std::atomic<uptr> shared{}, copied{}, reused{};

    static void bump(std::atomic<uptr>& counter) noexcept
    {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
};

inline constinit CopyOnWriteStats copy_on_write_stats{};

[[nodiscard]] constexpr u8 intended_access(const arch::execution::PageMapping& page)
{
    if (page.deferred)
    {
        return page.deferred & 7;
    }
    if (page.sampled_access)
    {
        return page.sampled_access;
    }
    return static_cast<u8>(page.flags | (page.copy_on_write ? arch::execution::page_write : 0));
}

// Without copy-on-write fork every private frame has exactly one reference, so
// this reduces to plain assignment of `access`.
constexpr void settle_access(arch::execution::PageMapping& page, u8 access, bool exclusive)
{
    const auto previous = page.flags;
    page.sampled_access = 0;
    const bool withheld = !exclusive && (access & arch::execution::page_write);
    page.flags = withheld ? static_cast<u8>(access & ~arch::execution::page_write) : access;
    // An unchanged protection can leave a cleared hardware AF/A in place.
    page.aged = page.aged && page.flags && page.flags == previous;
    page.copy_on_write = withheld;
}

[[nodiscard]] inline bool exclusive_frame(const NativePagePool& pool, uptr address)
{
    return pool.is_shared(address) || pool.reference_count(address) < 2;
}

// Fork: the child receives a private record with write withheld and one more
// reference on the parent's frame. Nothing is copied here.
inline Status share_private_page(
    MappingPages& child,
    const arch::execution::PageMapping& page,
    const memory::PhysicalFrame& frame,
    NativePagePool& pool
)
{
    if (auto status = pool.retain_copy(frame); !status)
    {
        return status;
    }
    auto shared = page;
    settle_access(shared, intended_access(page), false);
    auto status = child.push_back(shared, frame);
    if (!status)
    {
        static_cast<void>(pool.release_reference(frame));
    }
    else
    {
        CopyOnWriteStats::bump(copy_on_write_stats.shared);
    }
    return status;
}

// Collect sparse changes while building the child. Large sets fall back
// to the parent's contiguous directory, still with a single quiesce.
struct ForkWrites
{
    static constexpr usize capacity = 32;
    usize indices[capacity];
    usize count{};

    void add(usize index)
    {
        if (count < capacity)
        {
            indices[count] = index;
        }
        ++count;
    }
};

// The child table exists but is not runnable. Failure leaves a writable
// translation of a shared frame, so the caller must stop the runtime.
inline Status withhold_shared_writes(
    MappingPages& pages,
    const arch::execution::AddressSpace& space,
    const NativePagePool& pool,
    const MappingPages* inherited = nullptr,
    const ForkWrites* writes = nullptr
)
{
    using namespace arch::execution;
    usize first = pages.size(), last = 0, withheld = 0;
    const bool sparse = writes && writes->count <= ForkWrites::capacity;
    const auto limit = sparse ? writes->count : pages.size();
    for (usize i = 0; i < limit; ++i)
    {
        const auto index = sparse ? writes->indices[i] : i;
        auto& page = pages[index];
        if (!sparse
            && (!(page.flags & page_write)
                || (inherited ? !(*inherited)[index].copy_on_write : exclusive_frame(pool, page.physical_address))))
        {
            continue;
        }
        settle_access(page, page.flags, false);
        if (!withheld)
        {
            first = index;
        }
        last = index;
        ++withheld;
    }
    if (!withheld)
    {
        return {};
    }
    auto status = [&]() -> Status
    {
        if (!sparse || last - first + 1 == withheld)
        {
            return protect(space, MappingView{&pages[first], last - first + 1});
        }
        std::array<PageMapping, ForkWrites::capacity> changed;
        for (usize i = 0; i < withheld; ++i)
        {
            changed[i] = pages[writes->indices[i]];
        }
        return protect(space, MappingView{changed.data(), withheld});
    }();
    if (status)
    {
        if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
        {
            smp::detail::owner_add(smp::evidence_cpus[cpu].protect_pages, withheld);
        }
    }
    return status;
}

// Resolves the withheld record `index` of the live `space` that `pages`
// describes. A sole remaining owner regains write access in place; otherwise
// the record moves to a private copy. Returns false for any other record.
inline Result<bool> resolve_copy_on_write_at(
    MappingPages& pages,
    const arch::execution::AddressSpace& space,
    usize index,
    NativePagePool& pool
)
{
    const auto original = pages[index];
    auto page = original;
    if (!page.copy_on_write || !page.flags)
    {
        return false;
    }
    const auto* owner = pages.frame(index);
    if (!owner || owner->address != page.physical_address)
    {
        return Status::fault("copy-on-write page lost its exact frame token");
    }
    const auto previous = *owner;
    u8 sole{};
    if (auto status = pool.inspect_private({&previous, 1}, {&sole, 1}); !status)
    {
        return status;
    }
    const bool exclusive = !page.image && sole;
    auto frame = previous;
    if (!exclusive)
    {
        auto copied = pool.allocate_frame();
        if (!copied)
        {
            return copied.status();
        }
        frame = copied.value();
        auto* destination = reinterpret_cast<uptr*>(frame.address);
        const auto* source = reinterpret_cast<const uptr*>(previous.address);
        bulk::copy(destination, source, arch::execution::page_size);
        page.physical_address = frame.address;
        page.image = nullptr;
    }
    settle_access(page, intended_access(page), true);
    if (auto status = pages.replace(index, page, frame); !status)
    {
        if (!exclusive)
        {
            static_cast<void>(pool.release_reference(frame));
        }
        return status;
    }
    if (auto status = arch::execution::remap(space, pages[index]); !status)
    {
        if (auto restored = pages.replace(index, original, previous); !restored)
        {
            return restored;
        }
        if (!exclusive)
        {
            static_cast<void>(pool.release_reference(frame));
        }
        return status;
    }
    if (!exclusive)
    {
        if (auto status = pool.release_reference(previous); !status)
        {
            return status;
        }
    }
    CopyOnWriteStats::bump(exclusive ? copy_on_write_stats.reused : copy_on_write_stats.copied);
    if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
    {
        smp::detail::owner_add(exclusive ? smp::evidence_cpus[cpu].cow_reused : smp::evidence_cpus[cpu].cow_copied);
    }
    return true;
}

// Resolves a write to a withheld page of the live `space` that `pages`
// describes (resolve_copy_on_write_at for the record of `address`). Returns
// false for any other page.
inline Result<bool> resolve_copy_on_write(
    MappingPages& pages,
    const arch::execution::AddressSpace& space,
    uptr address,
    NativePagePool& pool
)
{
    const auto* page = arch::execution::MappingView{pages.begin(), pages.size()}.find(address);
    if (!page)
    {
        return false;
    }
    return resolve_copy_on_write_at(pages, space, static_cast<usize>(page - pages.begin()), pool);
}

// Resolves a withheld page of whichever process owns the live `space`.
template <class Processes>
Result<bool> resolve_owner_write(
    Processes&& processes,
    const arch::execution::AddressSpace& space,
    uptr address,
    NativePagePool& pool
)
{
    for (auto& process : processes)
    {
        const auto& live = process.resources().native_space;
        if (live.root == space.root && live.slot == space.slot && live.generation == space.generation)
        {
            return resolve_copy_on_write(process.resources().native_pages, space, address, pool);
        }
    }
    return false;
}
} // namespace ok::user::native
