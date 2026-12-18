// Kernel services for native modules (ok/core/module_services.hpp): the
// exported calls, over the loader's ModuleMemory and the profile's DMA cache
// policy (ok/arch/dma.hpp). Module code calls these from any CPU; the module
// table is read by slot and generation only.

#include "ok/core/module_services.hpp"

#include "ok/core/module_loader.hpp"

#if defined(OK_KERNEL_FREESTANDING)
#include "ok/arch/arch.hpp"
#include "ok/arch/dma.hpp"
#endif

#include <atomic>

namespace ok
{
namespace
{
#if defined(OK_KERNEL_FREESTANDING)
// The profile's policy, counting the cache lines it maintained (reported by
// the debug kernel's module-services check).
constinit std::atomic<usize> maintained_lines{0};
struct Cache
{
    using Policy = arch::DmaCache<arch::configured_architecture()>;
    static constexpr bool coherent = Policy::coherent;
    static Result<uptr> uncached_alias(uptr address)
    {
        return Policy::uncached_alias(address);
    }
    static Result<uptr> cached_alias(uptr address)
    {
        return Policy::cached_alias(address);
    }
    static void maintain(memory::CacheOperation operation, uptr address, usize size)
    {
        maintained_lines.fetch_add(arch::dma_maintain(operation, address, size), std::memory_order_relaxed);
    }
    static void barrier()
    {
        arch::dma_barrier();
    }
};
#else
// Hosted kernel models never hand memory to a device.
struct Cache
{
    static constexpr bool coherent = true;
    static Result<uptr> uncached_alias(uptr address)
    {
        return address;
    }
    static Result<uptr> cached_alias(uptr address)
    {
        return address;
    }
    static void maintain(memory::CacheOperation, uptr, usize)
    {
    }
    static void barrier()
    {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
};
#endif
static_assert(memory::DmaCachePolicy<Cache>);

memory::ModuleMemory &services()
{
    return native_module_loader().module_memory();
}

Result<usize> slot_of(const NativeModuleContext &context)
{
    return native_module_loader().memory_slot(context);
}
} // namespace

namespace test
{
// The cache lines the DMA policy maintained since boot (debug evidence).
usize module_dma_maintained_lines()
{
#if defined(OK_KERNEL_FREESTANDING)
    return maintained_lines.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}
} // namespace test

Result<void *> native_module_allocate(const NativeModuleContext &context, usize size, AllocationContext allocation)
{
    auto slot = slot_of(context);
    if (!slot)
        return slot.status();
    return services().allocate(slot.value(), size, allocation);
}

Status native_module_free(const NativeModuleContext &context, void *object, usize size)
{
    auto slot = slot_of(context);
    if (!slot)
        return slot.status();
    return services().free(slot.value(), object, size);
}

Result<memory::PhysicalFrame> native_module_allocate_pages(const NativeModuleContext &context, usize order,
                                                           AllocationContext allocation)
{
    auto slot = slot_of(context);
    if (!slot)
        return slot.status();
    return services().allocate_pages(slot.value(), order, allocation);
}

Status native_module_get_pages(const memory::PhysicalFrame &head)
{
    return services().get_pages(head);
}

Status native_module_put_pages(const memory::PhysicalFrame &head)
{
    return services().put_pages(head);
}

Result<u32> native_module_page_references(const memory::PhysicalFrame &head)
{
    return services().page_references(head);
}

Result<memory::PhysicalFrame> native_module_page_of(uptr address)
{
    return services().page_of(address);
}

Result<memory::PhysicalFrame> native_module_page_head(const memory::PhysicalFrame &page)
{
    return services().run_head(page);
}

Result<u64> native_module_physical_address(uptr address, usize size)
{
    return services().physical(address, size);
}

Result<u64> native_module_dma_map(uptr address, usize size, DmaDirection direction, u64 mask)
{
    return services().dma_map<Cache>(address, size, direction, mask);
}

Status native_module_dma_unmap(u64 bus, usize size, DmaDirection direction)
{
    return services().dma_unmap<Cache>(bus, size, direction);
}

Status native_module_dma_sync_for_device(u64 bus, usize size, DmaDirection direction)
{
    return services().dma_sync_for_device<Cache>(bus, size, direction);
}

Status native_module_dma_sync_for_cpu(u64 bus, usize size, DmaDirection direction)
{
    return services().dma_sync_for_cpu<Cache>(bus, size, direction);
}

Result<DmaCoherentBuffer> native_module_dma_allocate_coherent(const NativeModuleContext &context, usize size, u64 mask)
{
    auto slot = slot_of(context);
    if (!slot)
        return slot.status();
    return services().dma_allocate_coherent<Cache>(slot.value(), size, mask);
}

Status native_module_dma_free_coherent(const DmaCoherentBuffer &buffer)
{
    return services().dma_free_coherent<Cache>(buffer);
}

bool native_module_dma_coherent()
{
    return Cache::coherent;
}

} // namespace ok
