#pragma once

#include "../modules/memory_fixture.hpp"
#include "module_loader_checks.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/dma.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"

// The memory fixture module for this profile (tests/kernel/modules/memory.cpp).
extern "C" const std::byte ok_module_fixture_memory_begin[], ok_module_fixture_memory_end[];

namespace ok::test
{
// The cache lines the DMA policy maintained since boot (src/core/module_services.cpp).
usize module_dma_maintained_lines();

namespace module_services_check
{
using namespace memory_fixture;

[[nodiscard]] inline bool usage_is(NativeModuleLoader& loader, usize heap_bytes, usize objects, usize pages, usize runs)
{
    auto info = loader.info(module_name);
    if (!info)
    {
        return false;
    }
    const auto& usage = info.value().memory;
    return usage.heap_bytes == heap_bytes && usage.heap_objects == objects && usage.pages == pages
           && usage.page_runs == runs;
}
} // namespace module_services_check

// The kernel memory exports of GPU plan K1 rows 1, 2 and 6 called from a real
// module image relocated and running in this guest: the module checks each
// result and refusal, the kernel checks what the loader charged to it, the
// bytes behind its handles, the physical and bus addresses, and that every
// frame returns. scope=hardware: QEMU executes the module code; no device
// performs DMA here.
inline Status check_native_module_services(Kernel& kernel)
{
    using namespace module_services_check;
    using module_loader_check::emit;
    using module_loader_check::emit_number;
    auto& loader = native_module_loader();
    auto& services = loader.module_memory();
    auto& frames = kernel.memory().frames();
    if (!loader.bound() || !services.bound())
    {
        return Status::not_initialized("module services are not bound");
    }
    const auto image = module_loader_check::image(ok_module_fixture_memory_begin, ok_module_fixture_memory_end);
    if (image.size() < 64)
    {
        return Status::not_found("memory fixture module image is not embedded");
    }
    // The slab may keep a class's last partial page; its pages count as used.
    auto& objects = kernel.memory().objects();
    const usize free_before = frames.free_frames() + objects.page_account().used();
    const usize lines_before = module_dma_maintained_lines();

    auto loaded = loader.load(image);
    if (!loaded)
    {
        return loaded.status();
    }
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return reference.status();
    }
    auto* device = static_cast<MemoryFixtureDevice*>(reference.value().object);
    if (!usage_is(loader, 0, 0, 0, 0))
    {
        return Status::fault("a freshly loaded module is charged kernel memory");
    }

    // Row 1: one object stays, charged at its slab class.
    HeapReport heap{};
    if (auto status = device->exercise_heap(heap); !status)
    {
        return status;
    }
    if (heap.allocated != heap_sizes_tested || heap.refusals != 6 || !usage_is(loader, held_object_charge, 1, 0, 0))
    {
        return Status::fault("module heap accounting or refusals are wrong");
    }
    for (usize i = 0; i < held_object_bytes; ++i)
    {
        if (reinterpret_cast<const volatile u8*>(heap.held)[i] != pattern(i, 3))
        {
            return Status::fault("kernel does not see the module's heap object bytes");
        }
    }

    // Row 2: one order-3 run stays; the kernel takes a second reference.
    PageReport pages{};
    if (auto status = device->exercise_pages(pages); !status)
    {
        return status;
    }
    const usize held_count = usize{1} << held_page_order;
    if (pages.runs != held_page_order + 1 || pages.refusals != 15
        || !usage_is(loader, held_object_charge, 1, held_count, 1))
    {
        return Status::fault("module page run accounting or refusals are wrong");
    }
    const auto* descriptor = frames.descriptor(pages.held);
    if (descriptor == nullptr || descriptor->kind != static_cast<u8>(memory::PageKind::module_page)
        || descriptor->references != 1
        || pages.held_physical != memory::direct_to_physical(pages.held.address, services.direct_offset()))
    {
        return Status::fault("module page run descriptor or physical address is wrong");
    }
    for (usize i = 0; i < held_count * frames.page_size(); ++i)
    {
        if (reinterpret_cast<const volatile u8*>(pages.held.address)[i] != pattern(i, 40 + held_page_order))
        {
            return Status::fault("kernel does not see the module's page run bytes");
        }
    }
    if (auto status = services.get_pages(pages.held); !status)
    {
        return status;
    }

    // Row 6: the coherent buffer stays (an order-1 run).
    DmaReport dma{};
    if (auto status = device->exercise_dma(dma); !status)
    {
        return status;
    }
    using Traits = arch::DmaTraits<arch::configured_architecture()>;
    const uptr expected_cpu =
        static_cast<uptr>(dma.coherent.head.address + (Traits::coherent ? 0 : Traits::uncached_offset));
    if (dma.maps != 3 || dma.refusals != 5 || dma.coherent_profile != Traits::coherent
        || dma.mapped_bus != memory::direct_to_physical(dma.mapped_address, services.direct_offset())
        || reinterpret_cast<uptr>(dma.coherent.cpu) != expected_cpu
        || dma.coherent.bus != memory::direct_to_physical(dma.coherent.head.address, services.direct_offset())
        || !usage_is(loader, held_object_charge, 1, held_count + (usize{1} << coherent_order), 2))
    {
        return Status::fault("module DMA results or accounting are wrong");
    }
    for (usize i = 0; i < coherent_bytes; ++i)
    {
        if (static_cast<const volatile u8*>(dma.coherent.cpu)[i] != pattern(i, 91))
        {
            return Status::fault("kernel does not see the coherent buffer bytes");
        }
    }
    const usize lines = module_dma_maintained_lines() - lines_before;
    if (Traits::coherent ? lines != 0 : lines == 0)
    {
        return Status::fault("DMA cache maintenance does not match the profile's coherence");
    }

    // The module drops what it kept; the kernel's reference keeps the run
    // alive and charged to the module until the kernel drops it too.
    if (auto status = device->release_held(); !status)
    {
        return status;
    }
    if (!usage_is(loader, 0, 0, held_count, 1))
    {
        return Status::fault("module page run was released while the kernel held a reference");
    }
    if (auto status = services.put_pages(pages.held); !status)
    {
        return status;
    }
    if (!usage_is(loader, 0, 0, 0, 0))
    {
        return Status::fault("last reference did not uncharge the allocating module");
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return status;
    }
    if (frames.free_frames() + objects.page_account().used() != free_before || loader.info(module_name))
    {
        return Status::fault("module services did not return every frame");
    }

    emit("OK_MODULE_SERVICES scope=hardware arch=");
    emit(arch::to_string(kernel.arch().architecture()));
    emit(" heap=pass heap_objects=");
    emit_number(heap.allocated);
    emit(" pages=pass page_runs=");
    emit_number(pages.runs);
    emit(" shared_reference=pass dma=pass dma_maps=");
    emit_number(dma.maps);
    emit(" coherent=");
    emit(Traits::coherent ? "yes" : "no");
    emit(" cache_lines=");
    emit_number(lines);
    emit(" refusals=");
    emit_number(heap.refusals + pages.refusals + dma.refusals);
    emit(" frames=balanced\n");
    return Status::success();
}

} // namespace ok::test
