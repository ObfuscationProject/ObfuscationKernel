// Fixture module "ok-fixture-memory": exercises the kernel memory exports a
// Linux-API compatibility layer builds on (ok/core/module_services.hpp): the
// heap in both contexts, page runs with references shared across owners, and
// DMA mappings, syncs and coherent buffers through the identity domain. Each
// call checks results and refusals itself; the kernel check reads the
// accounts and the memory behind the reports.

#include "memory_fixture.hpp"

namespace
{
using namespace ok;
using namespace ok::test::memory_fixture;

constexpr usize page_size = 4096;
constexpr u64 mask32 = native_module_dma_mask(32);

NativeModuleContext module_context{};
void* held_object = nullptr;
memory::PhysicalFrame held_pages{};
DmaCoherentBuffer held_coherent{};

[[nodiscard]] bool zeroed(const void* memory, usize size)
{
    const auto* bytes = static_cast<const volatile u8*>(memory);
    for (usize i = 0; i < size; ++i)
    {
        if (bytes[i] != 0)
        {
            return false;
        }
    }
    return true;
}

void fill(void* memory, usize size, usize seed)
{
    auto* bytes = static_cast<volatile u8*>(memory);
    for (usize i = 0; i < size; ++i)
    {
        bytes[i] = pattern(i, seed);
    }
}

[[nodiscard]] bool filled(const void* memory, usize size, usize seed)
{
    const auto* bytes = static_cast<const volatile u8*>(memory);
    for (usize i = 0; i < size; ++i)
    {
        if (bytes[i] != pattern(i, seed))
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool same(const memory::PhysicalFrame& a, const memory::PhysicalFrame& b)
{
    return a.address == b.address && a.index == b.index && a.generation == b.generation && a.owner == b.owner;
}

class Device final : public MemoryFixtureDevice
{
public:
    Status exercise_heap(HeapReport& report) override
    {
        constexpr usize sizes[heap_sizes_tested] = {1, 16, 24, held_object_bytes, 512, 1024, 1025, 3000, 8192};
        void* objects[heap_sizes_tested]{};
        for (usize i = 0; i < heap_sizes_tested; ++i)
        {
            const auto context = i % 2 ? AllocationContext::atomic : AllocationContext::kernel;
            auto object = native_module_allocate(module_context, sizes[i], context);
            if (!object)
            {
                return object.status();
            }
            objects[i] = object.value();
            if (!zeroed(objects[i], sizes[i]))
            {
                return Status::fault("module heap object is not zero-filled");
            }
            fill(objects[i], sizes[i], i);
            ++report.allocated;
        }
        for (usize i = 0; i < heap_sizes_tested; ++i)
        {
            if (!filled(objects[i], sizes[i], i))
            {
                return Status::fault("module heap objects overlap");
            }
        }
        // Refusals leave the heap unchanged.
        report.refusals += native_module_allocate(module_context, 0).status().code() == StatusCode::invalid_argument;
        report.refusals += native_module_allocate(module_context, 64, AllocationContext::boot).status().code()
                           == StatusCode::invalid_argument;
        report.refusals += native_module_free(module_context, nullptr, 16).code() == StatusCode::invalid_argument;
        report.refusals += !native_module_free(module_context, objects[3], 8192).ok();
        report.refusals += native_module_allocate(NativeModuleContext{}, 16).status().code() == StatusCode::denied;
        for (usize i = 0; i < heap_sizes_tested; ++i)
        {
            if (sizes[i] == held_object_bytes)
            {
                continue;
            }
            if (auto status = native_module_free(module_context, objects[i], sizes[i]); !status)
            {
                return status;
            }
        }
        report.refusals += !native_module_free(module_context, objects[0], sizes[0]).ok(); // Double release.
        if (!filled(objects[3], held_object_bytes, 3))
        {
            return Status::fault("module heap object changed after a refused release");
        }
        held_object = objects[3];
        report.held = reinterpret_cast<uptr>(held_object);
        return Status::success();
    }

    Status exercise_pages(PageReport& report) override
    {
        for (usize order = 0; order <= held_page_order; ++order)
        {
            const usize count = usize{1} << order;
            const usize bytes = count * page_size;
            auto head = native_module_allocate_pages(
                module_context,
                order,
                order % 2 ? AllocationContext::atomic : AllocationContext::kernel
            );
            if (!head)
            {
                return head.status();
            }
            const auto run = head.value();
            if (run.address % bytes != 0)
            {
                return Status::fault("module page run is not aligned to its size");
            }
            auto* memory = reinterpret_cast<void*>(run.address);
            if (!zeroed(memory, bytes))
            {
                return Status::fault("module page run is not zero-filled");
            }
            fill(memory, bytes, 40 + order);
            auto physical = native_module_physical_address(run.address, bytes);
            if (!physical)
            {
                return physical.status();
            }
            // The last frame's handle leads back to the head.
            auto tail = native_module_page_of(run.address + bytes - 5);
            if (!tail || tail.value().address != run.address + bytes - page_size)
            {
                return Status::fault("module page lookup did not find the run's last frame");
            }
            auto head_of_tail = native_module_page_head(tail.value());
            if (!head_of_tail || !same(head_of_tail.value(), run))
            {
                return Status::fault("module page run head lookup failed");
            }
            auto references = native_module_page_references(run);
            if (!references || references.value() != 1)
            {
                return Status::fault("new module page run does not hold one reference");
            }
            if (auto status = native_module_get_pages(run); !status)
            {
                return status;
            }
            references = native_module_page_references(run);
            if (!references || references.value() != 2)
            {
                return Status::fault("module page run reference was not taken");
            }
            if (auto status = native_module_put_pages(run); !status)
            {
                return status;
            }
            if (count > 1)
            {
                report.refusals += native_module_put_pages(tail.value()).code() == StatusCode::invalid_argument;
            }
            if (!filled(memory, bytes, 40 + order))
            {
                return Status::fault("module page run changed while referenced");
            }
            if (order == held_page_order)
            {
                held_pages = run;
                report.held = run;
                report.held_physical = physical.value();
            }
            else
            {
                if (auto status = native_module_put_pages(run); !status)
                {
                    return status;
                }
                // The handle is stale once the run is free.
                report.refusals += native_module_page_references(run).status().code() == StatusCode::invalid_argument;
                report.refusals += native_module_get_pages(run).code() == StatusCode::invalid_argument;
                report.refusals += native_module_put_pages(run).code() == StatusCode::invalid_argument;
            }
            ++report.runs;
        }
        report.refusals +=
            native_module_allocate_pages(module_context, native_module_max_page_order + 1).status().code()
            == StatusCode::invalid_argument;
        report.refusals += native_module_allocate_pages(module_context, 0, AllocationContext::boot).status().code()
                           == StatusCode::invalid_argument;
        // Module image memory is kernel RAM but not a module page run.
        report.refusals +=
            native_module_page_of(reinterpret_cast<uptr>(&held_pages)).status().code() == StatusCode::not_found;
        return Status::success();
    }

    Status exercise_dma(DmaReport& report) override
    {
        report.coherent_profile = native_module_dma_coherent();
        auto run = native_module_allocate_pages(module_context, 1);
        if (!run)
        {
            return run.status();
        }
        const uptr address = run.value().address;
        constexpr usize bytes = 2 * page_size;
        auto physical = native_module_physical_address(address, bytes);
        if (!physical)
        {
            return physical.status();
        }
        fill(reinterpret_cast<void*>(address), bytes, 77);
        // Whole run to the device, an unaligned window both ways, a heap object
        // from the device.
        auto bus = native_module_dma_map(address, bytes, DmaDirection::to_device, mask32);
        if (!bus || bus.value() != physical.value())
        {
            return bus ? Status::fault("identity DMA bus address differs from the physical address") : bus.status();
        }
        if (auto status = native_module_dma_sync_for_cpu(bus.value(), bytes, DmaDirection::to_device); !status)
        {
            return status;
        }
        if (auto status = native_module_dma_sync_for_device(bus.value(), bytes, DmaDirection::to_device); !status)
        {
            return status;
        }
        if (auto status = native_module_dma_unmap(bus.value(), bytes, DmaDirection::to_device); !status)
        {
            return status;
        }
        ++report.maps;
        auto window = native_module_dma_map(address + 100, 1000, DmaDirection::bidirectional, mask32);
        if (!window || window.value() != physical.value() + 100)
        {
            return window ? Status::fault("DMA window bus address is wrong") : window.status();
        }
        if (auto status = native_module_dma_unmap(window.value(), 1000, DmaDirection::bidirectional); !status)
        {
            return status;
        }
        ++report.maps;
        if (!filled(reinterpret_cast<void*>(address), bytes, 77))
        {
            return Status::fault("DMA cache work changed the buffer");
        }
        auto object = native_module_allocate(module_context, 256);
        if (!object)
        {
            return object.status();
        }
        const auto object_address = reinterpret_cast<uptr>(object.value());
        auto received = native_module_dma_map(object_address, 256, DmaDirection::from_device, mask32);
        auto object_physical = native_module_physical_address(object_address, 256);
        if (!received || !object_physical || received.value() != object_physical.value())
        {
            return Status::fault("heap object DMA mapping failed");
        }
        if (auto status = native_module_dma_sync_for_cpu(received.value(), 256, DmaDirection::from_device); !status)
        {
            return status;
        }
        if (auto status = native_module_dma_sync_for_device(received.value(), 256, DmaDirection::from_device); !status)
        {
            return status;
        }
        if (auto status = native_module_dma_unmap(received.value(), 256, DmaDirection::from_device); !status)
        {
            return status;
        }
        if (auto status = native_module_free(module_context, object.value(), 256); !status)
        {
            return status;
        }
        ++report.maps;
        // Refusals: above the mask, an invalid direction, memory that is not
        // allocated kernel RAM, a bus address with no RAM behind it.
        report.refusals +=
            native_module_dma_map(address, bytes, DmaDirection::to_device, physical.value() - 1).status().code()
            == StatusCode::unsupported;
        report.refusals += native_module_dma_map(address, bytes, static_cast<DmaDirection>(0), mask32).status().code()
                           == StatusCode::invalid_argument;
        constexpr uptr no_ram = ~uptr{0} - (page_size - 1);
        report.refusals +=
            native_module_dma_map(no_ram, 64, DmaDirection::to_device, ~u64{0}).status().code() == StatusCode::fault;
        report.refusals +=
            native_module_dma_unmap(~u64{0} - (page_size - 1), 64, DmaDirection::to_device).code() == StatusCode::fault;
        report.mapped_bus = bus.value();
        report.mapped_address = address;
        if (auto status = native_module_put_pages(run.value()); !status)
        {
            return status;
        }

        auto coherent = native_module_dma_allocate_coherent(module_context, coherent_bytes, mask32);
        if (!coherent)
        {
            return coherent.status();
        }
        if (!zeroed(coherent.value().cpu, coherent_bytes))
        {
            return Status::fault("coherent DMA buffer is not zero-filled");
        }
        fill(coherent.value().cpu, coherent_bytes, 91);
        if (!filled(coherent.value().cpu, coherent_bytes, 91))
        {
            return Status::fault("coherent DMA buffer does not keep its bytes");
        }
        auto coherent_physical = native_module_physical_address(coherent.value().head.address, coherent_bytes);
        if (!coherent_physical || coherent_physical.value() != coherent.value().bus)
        {
            return Status::fault("coherent DMA bus address is not the run's physical address");
        }
        // Another module's reference keeps it from being freed.
        if (auto status = native_module_get_pages(coherent.value().head); !status)
        {
            return status;
        }
        report.refusals += native_module_dma_free_coherent(coherent.value()).code() == StatusCode::busy;
        if (auto status = native_module_put_pages(coherent.value().head); !status)
        {
            return status;
        }
        held_coherent = coherent.value();
        report.coherent = coherent.value();
        return Status::success();
    }

    Status release_held() override
    {
        if (held_object != nullptr)
        {
            if (auto status = native_module_free(module_context, held_object, held_object_bytes); !status)
            {
                return status;
            }
            held_object = nullptr;
        }
        if (held_pages.generation != 0)
        {
            if (auto status = native_module_put_pages(held_pages); !status)
            {
                return status;
            }
            held_pages = {};
        }
        if (held_coherent.cpu != nullptr)
        {
            if (auto status = native_module_dma_free_coherent(held_coherent); !status)
            {
                return status;
            }
            held_coherent = {};
        }
        return Status::success();
    }
};

Device device;

Status init(NativeModuleContext& context)
{
    module_context = context;
    return native_module_publish_device(
        context,
        ModuleDeviceClass::generic,
        device_name,
        interface_name,
        static_cast<MemoryFixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    if (auto status = native_module_withdraw_device(context, device_name); !status)
    {
        return status;
    }
    return device.release_held();
}
} // namespace

OK_NATIVE_MODULE("ok-fixture-memory", "1", init, exit);
