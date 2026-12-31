#pragma once

// Kernel memory for native modules (GPU plan stage K1, rows 1, 2 and 6):
// the kernel heap charged per module, reference-counted page runs and DMA
// through an identity domain. Module code reaches it through the exported
// calls of ok/core/module_services.hpp; the loader owns one instance and
// gives each module slot its accounts.
//
// Owner and accounting: every module slot has a heap account in bytes (the
// slab's charge for each object) and a page account in frames. A module that
// unloads with either account above zero is never released (the loader
// marks it defunct), so a slot's accounts are empty whenever a module loads
// into it.
//
// Allocation context: `kernel` or `atomic` (which may take the slab's frame
// reserve); nothing waits yet, so the two differ only in the reserve. `boot`
// belongs to the kernel itself and is refused.
//
// Locking: a heap account is charged only under the slab lock and a page
// account only under the frame lock, so each account has one serializing
// lock whichever CPU the module calls from. A run's reference count (the head
// descriptor's `references`) changes under the module_pages lock (rank 71,
// class A), which nests the frame lock for the last reference's release. A
// lock, not a compare-and-swap: i386 has no CMPXCHG and no libatomic.

#include "ok/core/concepts.hpp"
#include "ok/core/types.hpp"
#include "ok/memory/charges.hpp"
#include "ok/memory/frames.hpp"
#include "ok/memory/slab.hpp"

#include <array>
#include <atomic>
#include <concepts>

namespace ok::memory
{

// Module slots with accounts; the loader's table has the same size.
inline constexpr usize module_memory_slots = 16;
// One more pair of accounts, for the kernel's own services that use the
// interfaces modules use (the window service). No module can name it.
inline constexpr usize kernel_memory_slot = module_memory_slots;
// Page runs are 2^order frames, aligned to their size: 4 MiB at most.
inline constexpr usize module_page_max_order = 10;
// PageDescriptor::flags of a module page: the run's order, and this bit on
// the first frame (the head, which carries the reference count).
inline constexpr u8 module_page_head = 0x80;
inline constexpr u8 module_page_order_mask = 0x0f;

struct ModuleMemoryUsage
{
    usize heap_bytes{}; // Charged bytes (the slab class size of each live object).
    usize heap_objects{};
    usize pages{}; // Frames in live page runs and coherent DMA buffers.
    usize page_runs{};
};

// Physical address of a direct-map kernel address: the frame allocator's
// addresses are physical + offset (x86_64 and MIPS KSEG0), identity elsewhere.
[[nodiscard]] constexpr u64 direct_to_physical(uptr address, uptr direct_offset)
{
    return static_cast<u64>(address - direct_offset);
}

// ---- DMA (row 6) ----------------------------------------------------------

// The transfer direction as the device sees it (Linux DMA_TO_DEVICE,
// DMA_FROM_DEVICE, DMA_BIDIRECTIONAL).
enum class DmaDirection : u8
{
    to_device = 1,
    from_device = 2,
    bidirectional = 3,
};

// Who receives the buffer: the device (map, sync_for_device) or the CPU
// (unmap, sync_for_cpu).
enum class DmaHandoff : u8
{
    to_device,
    to_cpu,
};

enum class CacheOperation : u8
{
    none,
    writeback,
    invalidate,
    writeback_invalidate,
};

// The data-cache operation a non-coherent profile performs at a handoff.
// Handing a buffer to the device writes dirty lines back (and, when the
// device will write, drops them so no later eviction overwrites its data);
// handing it back to the CPU drops lines the CPU may have fetched
// speculatively meanwhile. A policy that invalidates must write back the
// partial lines at an unaligned buffer's edges instead of dropping them.
[[nodiscard]] constexpr CacheOperation dma_cache_operation(DmaDirection direction, DmaHandoff handoff)
{
    if (handoff == DmaHandoff::to_device)
    {
        return direction == DmaDirection::to_device ? CacheOperation::writeback : CacheOperation::writeback_invalidate;
    }
    return direction == DmaDirection::to_device ? CacheOperation::none : CacheOperation::invalidate;
}

[[nodiscard]] constexpr bool valid_dma_direction(DmaDirection direction)
{
    return direction == DmaDirection::to_device || direction == DmaDirection::from_device
           || direction == DmaDirection::bidirectional;
}

// A profile's DMA cache policy, chosen statically (ok/arch/dma.hpp for the
// kernel, a recording policy in the hosted model).
template <typename Cache>
concept DmaCachePolicy = requires(CacheOperation operation, uptr address, usize size) {
    { Cache::coherent } -> std::convertible_to<bool>;
    // The CPU alias of a direct-map address that bypasses the data cache, for
    // coherent buffers on non-coherent profiles; the address itself elsewhere.
    { Cache::uncached_alias(address) } -> std::same_as<Result<uptr>>;
    { Cache::cached_alias(address) } -> std::same_as<Result<uptr>>;
    { Cache::maintain(operation, address, size) } -> std::same_as<void>;
    // Orders the CPU's earlier memory accesses before a device sees the
    // buffer (and later ones after it handed it back).
    { Cache::barrier() } -> std::same_as<void>;
};

// One coherent DMA buffer: `cpu` is the alias the CPU uses (uncached on
// non-coherent profiles), `bus` the device address, `head` the page run.
struct DmaCoherentBuffer
{
    void* cpu{nullptr};
    u64 bus{0};
    PhysicalFrame head{};
    usize size{0};
};

class ModuleMemory final : private NonCopyable
{
public:
    // `objects` may be null (hosted kernel models): the heap then reports
    // not_initialized. Limits per module: heap bytes up to the slab's page
    // limit, pages up to half of the managed frames.
    Status bind(FrameAllocator& frames, SlabAllocator* objects, uptr direct_offset);

    [[nodiscard]] bool bound() const
    {
        return frames_ != nullptr;
    }

    [[nodiscard]] uptr direct_offset() const
    {
        return direct_offset_;
    }

    [[nodiscard]] FrameAllocator* frames() const
    {
        return frames_;
    }

    // A module takes `slot`: its accounts must be empty.
    Status open(usize slot);
    // Whether the module in `slot` holds no heap object and no page.
    [[nodiscard]] bool clean(usize slot) const;
    [[nodiscard]] ModuleMemoryUsage usage(usize slot) const;

    // Row 1: zero-filled kernel objects charged to the slot's heap account.
    // `free` takes the size given at allocation; a foreign, misaligned or
    // double release fails without changing anything.
    Result<void*> allocate(usize slot, usize size, AllocationContext context);
    Status free(usize slot, void* object, usize size);

    // Row 2: a zero-filled run of 2^order frames aligned to its size, holding
    // one reference, charged to the slot's page account. get/put take and
    // drop references on the head; the last put returns the run to the
    // allocator and uncharges the allocating module, whoever drops it.
    Result<PhysicalFrame> allocate_pages(
        usize slot,
        usize order,
        AllocationContext context,
        uptr maximum_start = ~uptr{0}
    );
    Status get_pages(const PhysicalFrame& head);
    Status put_pages(const PhysicalFrame& head);
    [[nodiscard]] Result<u32> page_references(const PhysicalFrame& head) const;
    // The module page holding `address` (a head or a tail frame).
    [[nodiscard]] Result<PhysicalFrame> page_of(uptr address) const;
    // The head of the run `page` belongs to.
    [[nodiscard]] Result<PhysicalFrame> run_head(const PhysicalFrame& page) const;
    // Physical address of [address, address + size) in managed RAM.
    [[nodiscard]] Result<u64> physical(uptr address, usize size) const;
    // The direct-map address of a physical range in managed RAM.
    [[nodiscard]] Result<uptr> kernel_address(u64 physical, usize size) const;

    // Row 6 (identity domain): bus address = physical address. A range must
    // lie in managed RAM and below the device's mask; nothing is recorded,
    // so unmap and sync only perform the policy's cache work. No bounce
    // buffers: a range above the mask is refused.
    template <DmaCachePolicy Cache>
    Result<u64> dma_map(uptr address, usize size, DmaDirection direction, u64 mask) const;
    template <DmaCachePolicy Cache>
    Status dma_unmap(u64 bus, usize size, DmaDirection direction) const;
    template <DmaCachePolicy Cache>
    Status dma_sync_for_device(u64 bus, usize size, DmaDirection direction) const;
    template <DmaCachePolicy Cache>
    Status dma_sync_for_cpu(u64 bus, usize size, DmaDirection direction) const;
    // A zeroed page run whose CPU alias needs no cache maintenance.
    template <DmaCachePolicy Cache>
    Result<DmaCoherentBuffer> dma_allocate_coherent(usize slot, usize size, u64 mask);
    template <DmaCachePolicy Cache>
    Status dma_free_coherent(const DmaCoherentBuffer& buffer);

private:
    struct Account
    {
        ChargeAccount heap{};
        ChargeAccount pages{};
        std::atomic<usize> objects{}; // Statistics only (relaxed adds).
        std::atomic<usize> runs{};
    };

    [[nodiscard]] Status valid_slot(usize slot) const;
    // The descriptor of a live module head frame.
    [[nodiscard]] PageDescriptor* head_descriptor(const PhysicalFrame& head) const;
    template <DmaCachePolicy Cache>
    Result<uptr> dma_range(u64 bus, usize size, DmaDirection direction) const;

    using PagesLock = smp::FineLock<smp::LockRank::module_pages>;
    using PagesGuard = PagesLock::Guard;

    mutable PagesLock pages_lock_{};
    FrameAllocator* frames_{nullptr};
    SlabAllocator* objects_{nullptr};
    uptr direct_offset_{0};
    usize page_limit_{0};
    usize heap_limit_{0};
    std::array<Account, module_memory_slots + 1> accounts_{};
};

template <DmaCachePolicy Cache>
Result<u64> ModuleMemory::dma_map(uptr address, usize size, DmaDirection direction, u64 mask) const
{
    if (!valid_dma_direction(direction))
    {
        return Status::invalid_argument("DMA direction is invalid");
    }
    auto bus = physical(address, size);
    if (!bus)
    {
        return bus.status();
    }
    if (bus.value() > mask || size - 1 > mask - bus.value())
    {
        return Status::unsupported("DMA range lies above the device mask (no bounce buffers)");
    }
    if constexpr (!Cache::coherent)
    {
        Cache::maintain(dma_cache_operation(direction, DmaHandoff::to_device), address, size);
    }
    Cache::barrier();
    return bus;
}

template <DmaCachePolicy Cache>
Result<uptr> ModuleMemory::dma_range(u64 bus, usize size, DmaDirection direction) const
{
    if (!valid_dma_direction(direction))
    {
        return Status::invalid_argument("DMA direction is invalid");
    }
    return kernel_address(bus, size);
}

template <DmaCachePolicy Cache>
Status ModuleMemory::dma_unmap(u64 bus, usize size, DmaDirection direction) const
{
    return dma_sync_for_cpu<Cache>(bus, size, direction);
}

template <DmaCachePolicy Cache>
Status ModuleMemory::dma_sync_for_device(u64 bus, usize size, DmaDirection direction) const
{
    auto address = dma_range<Cache>(bus, size, direction);
    if (!address)
    {
        return address.status();
    }
    if constexpr (!Cache::coherent)
    {
        Cache::maintain(dma_cache_operation(direction, DmaHandoff::to_device), address.value(), size);
    }
    Cache::barrier();
    return Status::success();
}

template <DmaCachePolicy Cache>
Status ModuleMemory::dma_sync_for_cpu(u64 bus, usize size, DmaDirection direction) const
{
    auto address = dma_range<Cache>(bus, size, direction);
    if (!address)
    {
        return address.status();
    }
    Cache::barrier();
    if constexpr (!Cache::coherent)
    {
        if (const auto operation = dma_cache_operation(direction, DmaHandoff::to_cpu);
            operation != CacheOperation::none)
        {
            Cache::maintain(operation, address.value(), size);
        }
    }
    return Status::success();
}

template <DmaCachePolicy Cache>
Result<DmaCoherentBuffer> ModuleMemory::dma_allocate_coherent(usize slot, usize size, u64 mask)
{
    if (size == 0)
    {
        return Status::invalid_argument("coherent DMA buffer is empty");
    }
    if (!bound())
    {
        return Status::not_initialized("module memory is not bound");
    }
    const usize page = frames_->page_size();
    usize order = 0;
    while (order <= module_page_max_order && (usize{page} << order) < size)
    {
        ++order;
    }
    if (order > module_page_max_order)
    {
        return Status::invalid_argument("coherent DMA buffer exceeds the largest page run");
    }
    if (size - 1 > mask)
    {
        return Status::unsupported("DMA mask cannot cover this buffer");
    }
    // Limit the candidate head, including on direct maps with a high alias.
    const u64 last = mask - (size - 1);
    const uptr limit = last >= ~uptr{0} - direct_offset_ ? ~uptr{0} : direct_offset_ + static_cast<uptr>(last);
    auto head = allocate_pages(slot, order, AllocationContext::kernel, limit);
    if (!head && limit != ~uptr{0} && head.status().code() == StatusCode::no_memory)
    {
        return Status::unsupported("no free run within DMA mask");
    }
    if (!head)
    {
        return head.status();
    }
    auto bus = physical(head.value().address, size);
    auto cpu = Cache::uncached_alias(head.value().address);
    if (!bus || !cpu || bus.value() > mask || size - 1 > mask - bus.value())
    {
        static_cast<void>(put_pages(head.value()));
        if (!cpu)
        {
            return cpu.status();
        }
        return bus ? Status::unsupported("coherent DMA buffer lies above the device mask") : bus.status();
    }
    // The run was zeroed through the cached alias: no dirty line may later
    // overwrite what the device or the uncached alias writes.
    if constexpr (!Cache::coherent)
    {
        Cache::maintain(CacheOperation::writeback_invalidate, head.value().address, usize{page} << order);
    }
    Cache::barrier();
    return DmaCoherentBuffer{reinterpret_cast<void*>(cpu.value()), bus.value(), head.value(), size};
}

template <DmaCachePolicy Cache>
Status ModuleMemory::dma_free_coherent(const DmaCoherentBuffer& buffer)
{
    auto cached = Cache::cached_alias(reinterpret_cast<uptr>(buffer.cpu));
    if (!cached || cached.value() != buffer.head.address)
    {
        return Status::invalid_argument("coherent DMA buffer does not match its page run");
    }
    auto bus = physical(buffer.head.address, buffer.size);
    if (!bus || bus.value() != buffer.bus)
    {
        return Status::invalid_argument("coherent DMA buffer bus address does not match its page run");
    }
    auto references = page_references(buffer.head);
    if (!references)
    {
        return references.status();
    }
    if (references.value() != 1)
    {
        return Status::busy("coherent DMA buffer has other references");
    }
    return put_pages(buffer.head);
}

} // namespace ok::memory
