// Kernel services for native modules (ok/core/module_services.hpp): the
// exported calls, over the loader's ModuleMemory and the profile's DMA cache
// policy (ok/arch/dma.hpp). Module code calls these from any CPU; the module
// table is read by slot and generation only.

#include "ok/core/module_services.hpp"

#include "ok/core/module_loader.hpp"

#if defined(OK_KERNEL_FREESTANDING)
#include "../driver/pci_internal.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/dma.hpp"
#include "ok/arch/kernel_mappings.hpp"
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

#if defined(OK_KERNEL_FREESTANDING)
using Mappings = arch::KernelMappingOps;
#else
// Hosted kernel models: identity aliases, no window.
struct Mappings
{
    static constexpr bool window = false;

    static memory::MappingAttribute grant(memory::MappingAttribute requested, memory::MappingKind)
    {
        return requested;
    }

    static Result<memory::KernelWindow> prepare()
    {
        return Status::unsupported("hosted models have no kernel window");
    }

    static void install(uptr, u64, memory::MappingAttribute)
    {
    }

    static void clear(uptr)
    {
    }

    static void flush_local(uptr, usize)
    {
    }

    static u64 shootdown()
    {
        return 1;
    }

    static bool flushed(u64)
    {
        return true;
    }

    static void kick(u64)
    {
    }

    static u64 now_ns()
    {
        return 0;
    }

    static Result<uptr> direct(u64 pa, usize, memory::MappingAttribute, memory::MappingKind)
    {
        return static_cast<uptr>(pa);
    }
};
#endif
static_assert(memory::KernelMappingBackend<Mappings>);

memory::KernelMappings& mappings()
{
    return native_module_loader().kernel_mappings();
}

memory::ModuleMemory& services()
{
    return native_module_loader().module_memory();
}

Result<usize> slot_of(const NativeModuleContext& context)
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

// Frees retired window pages, waiting for other CPUs' flushes (debug checks).
Status module_mappings_purge()
{
    return mappings().purge<Mappings>(true);
}
} // namespace test

Result<void*> native_module_allocate(const NativeModuleContext& context, usize size, AllocationContext allocation)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    return services().allocate(slot.value(), size, allocation);
}

Status native_module_free(const NativeModuleContext& context, void* object, usize size)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    return services().free(slot.value(), object, size);
}

Result<memory::PhysicalFrame> native_module_allocate_pages(
    const NativeModuleContext& context,
    usize order,
    AllocationContext allocation
)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    return services().allocate_pages(slot.value(), order, allocation);
}

Status native_module_get_pages(const memory::PhysicalFrame& head)
{
    return services().get_pages(head);
}

Status native_module_put_pages(const memory::PhysicalFrame& head)
{
    return services().put_pages(head);
}

Result<u32> native_module_page_references(const memory::PhysicalFrame& head)
{
    return services().page_references(head);
}

Result<memory::PhysicalFrame> native_module_page_of(uptr address)
{
    return services().page_of(address);
}

Result<memory::PhysicalFrame> native_module_page_head(const memory::PhysicalFrame& page)
{
    return services().run_head(page);
}

Result<u64> native_module_physical_address(uptr address, usize size)
{
    return services().physical(address, size);
}

Result<KernelMapping> native_module_vmap(
    const NativeModuleContext& context,
    const memory::PhysicalFrame* pages,
    usize count,
    MappingAttribute attribute
)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    if (pages == nullptr)
    {
        return Status::invalid_argument("vmap needs a page array");
    }
    return mappings().map_pages<Mappings>(slot.value(), {pages, count}, attribute);
}

Status native_module_vunmap(const NativeModuleContext& context, const KernelMapping& mapping)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    if (mapping.kind != MappingKind::pages)
    {
        return Status::invalid_argument("vunmap takes a vmap mapping");
    }
    return mappings().unmap<Mappings>(slot.value(), mapping);
}

Result<KernelMapping> native_module_ioremap(
    const NativeModuleContext& context,
    u64 physical,
    usize size,
    MappingAttribute attribute
)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
#if defined(OK_KERNEL_FREESTANDING)
    if (pci::reserved(physical, size))
    {
        return Status::denied("map PCI BARs through the claimed function");
    }
#endif
    return mappings().map_device<Mappings>(slot.value(), physical, size, attribute);
}

Status native_module_iounmap(const NativeModuleContext& context, const KernelMapping& mapping)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    if (mapping.kind != MappingKind::device)
    {
        return Status::invalid_argument("iounmap takes an ioremap mapping");
    }
    return mappings().unmap<Mappings>(slot.value(), mapping);
}

MappingAttribute native_module_mapping_grant(MappingAttribute requested, MappingKind kind)
{
    return Mappings::grant(requested, kind);
}

bool native_module_kernel_translation()
{
    return Mappings::window;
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

Result<DmaCoherentBuffer> native_module_dma_allocate_coherent(const NativeModuleContext& context, usize size, u64 mask)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    return services().dma_allocate_coherent<Cache>(slot.value(), size, mask);
}

Status native_module_dma_free_coherent(const DmaCoherentBuffer& buffer)
{
    return services().dma_free_coherent<Cache>(buffer);
}

bool native_module_dma_coherent()
{
    return Cache::coherent;
}

} // namespace ok
