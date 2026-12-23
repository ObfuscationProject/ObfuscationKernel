// Fixture module "ok-fixture-mappings": exercises the kernel mapping exports
// a Linux-API compatibility layer builds vmap, ioremap and ioremap_wc on
// (ok/core/module_services.hpp, GPU plan K1 row 3). It maps a scattered
// page array (where the profile has a kernel window), a contiguous run in
// all three attributes and a device register the kernel names, checks the
// bytes through every alias and checks the refusals. The kernel check
// inspects the window entries behind the mappings it keeps.

#include "mappings_fixture.hpp"

namespace
{
using namespace ok;
using namespace ok::test::mappings_fixture;

constexpr usize page_size = 4096;

NativeModuleContext module_context{};
memory::PhysicalFrame runs[3]{};
memory::PhysicalFrame pair{};
KernelMapping kept_vmaps[4]{};
KernelMapping kept_ioremaps[2]{};

void fill(uptr address, usize size, usize seed)
{
    auto* bytes = reinterpret_cast<volatile u8*>(address);
    for (usize i = 0; i < size; ++i)
    {
        bytes[i] = pattern(i, seed);
    }
}

[[nodiscard]] bool filled(uptr address, usize size, usize seed)
{
    const auto* bytes = reinterpret_cast<const volatile u8*>(address);
    for (usize i = 0; i < size; ++i)
    {
        if (bytes[i] != pattern(i, seed))
        {
            return false;
        }
    }
    return true;
}

// Writes the cached alias back before another alias reads it (the data-cache
// work of a non-coherent profile; ordering only elsewhere).
Status write_back(uptr address, usize size)
{
    auto bus = native_module_dma_map(address, size, DmaDirection::to_device, native_module_dma_mask(64));
    if (!bus)
    {
        return bus.status();
    }
    return native_module_dma_unmap(bus.value(), size, DmaDirection::to_device);
}

[[nodiscard]] u32 read_register(uptr address, u32 width)
{
    if (width == 1)
    {
        return *reinterpret_cast<const volatile u8*>(address);
    }
    return *reinterpret_cast<const volatile u32*>(address);
}

class Device final : public MappingsFixtureDevice
{
public:
    Status exercise_vmap(VmapReport& report) override
    {
        for (auto& run : runs)
        {
            auto allocated = native_module_allocate_pages(module_context, 0);
            if (!allocated)
            {
                return allocated.status();
            }
            run = allocated.value();
        }
        auto allocated_pair = native_module_allocate_pages(module_context, 1);
        if (!allocated_pair)
        {
            return allocated_pair.status();
        }
        pair = allocated_pair.value();
        fill(runs[0].address, page_size, 1);
        fill(runs[2].address, page_size, 3);
        fill(pair.address, 2 * page_size, 5);
        if (auto status = write_back(runs[0].address, page_size); !status)
        {
            return status;
        }
        if (auto status = write_back(runs[2].address, page_size); !status)
        {
            return status;
        }
        if (auto status = write_back(pair.address, 2 * page_size); !status)
        {
            return status;
        }
        report.run_address = pair.address;
        auto run_physical = native_module_physical_address(pair.address, 2 * page_size);
        if (!run_physical)
        {
            return run_physical.status();
        }
        report.run_physical = run_physical.value();

        // A scattered array: page C, then page A. Their frames are never
        // adjacent in that order (C was allocated after A).
        const memory::PhysicalFrame scattered[2] = {runs[2], runs[0]};
        auto first = native_module_physical_address(runs[2].address, page_size);
        auto second = native_module_physical_address(runs[0].address, page_size);
        if (!first || !second)
        {
            return Status::fault("scattered pages have no physical address");
        }
        report.scattered_physical[0] = first.value();
        report.scattered_physical[1] = second.value();
        const bool adjacent = second.value() == first.value() + page_size;
        auto mapped = native_module_vmap(module_context, scattered, 2, MappingAttribute::cached);
        if (native_module_kernel_translation())
        {
            if (!mapped)
            {
                return mapped.status();
            }
            const uptr at = mapped.value().address;
            if (mapped.value().size != 2 * page_size || mapped.value().granted != MappingAttribute::cached
                || !filled(at, page_size, 3) || !filled(at + page_size, page_size, 1))
            {
                return Status::fault("scattered vmap does not show its pages in order");
            }
            // A store through the mapping reaches the page.
            reinterpret_cast<volatile u8*>(at + page_size)[17] = 0xa5;
            if (reinterpret_cast<const volatile u8*>(runs[0].address)[17] != 0xa5)
            {
                return Status::fault("a store through the vmap did not reach its page");
            }
            reinterpret_cast<volatile u8*>(runs[0].address)[17] = pattern(17, 1);
            report.scattered = mapped.value();
            report.discontiguous_mapped = true;
            kept_vmaps[0] = mapped.value();
            ++report.maps;
        }
        else if (!adjacent)
        {
            if (mapped || mapped.status().code() != StatusCode::unsupported)
            {
                return Status::fault("a discontiguous vmap without kernel translation was not refused");
            }
            ++report.refusals;
        }
        else
        {
            return Status::fault("scattered pages turned out adjacent");
        }

        // The contiguous run in all three attributes.
        const memory::PhysicalFrame run_pages[2] = {pair, {pair.address + page_size, pair.index + 1, pair.owner, 0}};
        const MappingAttribute attributes[3] =
            {MappingAttribute::cached, MappingAttribute::write_combining, MappingAttribute::uncached};
        KernelMapping* slots[3] = {&report.contiguous, &report.write_combining, &report.uncached};
        for (usize i = 0; i < 3; ++i)
        {
            auto run_mapping = native_module_vmap(module_context, run_pages, 2, attributes[i]);
            if (!run_mapping)
            {
                return run_mapping.status();
            }
            if (run_mapping.value().granted != native_module_mapping_grant(attributes[i], MappingKind::pages)
                || run_mapping.value().size != 2 * page_size || !filled(run_mapping.value().address, 2 * page_size, 5))
            {
                return Status::fault("contiguous vmap does not show its run");
            }
            *slots[i] = run_mapping.value();
            kept_vmaps[1 + i] = run_mapping.value();
            ++report.maps;
        }

        // Refusals leave nothing mapped.
        report.refusals +=
            native_module_vmap(module_context, nullptr, 1).status().code() == StatusCode::invalid_argument;
        report.refusals +=
            native_module_vmap(module_context, scattered, 0).status().code() == StatusCode::invalid_argument;
        report.refusals +=
            native_module_vmap(module_context, scattered, memory::kernel_mapping_max_array + 1).status().code()
            == StatusCode::invalid_argument;
        report.refusals +=
            native_module_vmap(module_context, scattered, 2, static_cast<MappingAttribute>(7)).status().code()
            == StatusCode::invalid_argument;
        const memory::PhysicalFrame misaligned[1] = {{runs[1].address + 8, runs[1].index, runs[1].owner, 0}};
        report.refusals +=
            native_module_vmap(module_context, misaligned, 1).status().code() == StatusCode::invalid_argument;
        // A page that is not allocated kernel RAM: the third run, released.
        const memory::PhysicalFrame released[1] = {runs[1]};
        if (auto status = native_module_put_pages(runs[1]); !status)
        {
            return status;
        }
        runs[1] = {};
        report.refusals += native_module_vmap(module_context, released, 1).status().code() == StatusCode::fault;
        // A forged generation, a foreign kind and a second unmap.
        KernelMapping forged = report.contiguous;
        ++forged.generation;
        report.refusals += native_module_vunmap(module_context, forged).code() == StatusCode::invalid_argument;
        auto extra = native_module_vmap(module_context, run_pages, 2, MappingAttribute::cached);
        if (!extra)
        {
            return extra.status();
        }
        if (auto status = native_module_vunmap(module_context, extra.value()); !status)
        {
            return status;
        }
        report.refusals += native_module_vunmap(module_context, extra.value()).code() == StatusCode::invalid_argument;
        report.refusals +=
            native_module_iounmap(module_context, report.contiguous).code() == StatusCode::invalid_argument;
        ++report.maps;
        return Status::success();
    }

    Status exercise_ioremap(const MmioProbe& probe, IoremapReport& report) override
    {
        auto uncached = native_module_ioremap(module_context, probe.physical, probe.width, MappingAttribute::uncached);
        if (!uncached)
        {
            return uncached.status();
        }
        kept_ioremaps[0] = uncached.value();
        auto combining =
            native_module_ioremap(module_context, probe.physical, probe.width, MappingAttribute::write_combining);
        if (!combining)
        {
            return combining.status();
        }
        kept_ioremaps[1] = combining.value();
        if (uncached.value().granted != native_module_mapping_grant(MappingAttribute::uncached, MappingKind::device)
            || combining.value().granted
                   != native_module_mapping_grant(MappingAttribute::write_combining, MappingKind::device)
            || (uncached.value().address & (page_size - 1)) != (probe.physical & (page_size - 1)))
        {
            return Status::fault("ioremap granted the wrong attribute or lost the page offset");
        }
        report.uncached = uncached.value();
        report.write_combining = combining.value();
        if (probe.scratch)
        {
            // Through one alias, back through the other.
            const u32 before = read_register(uncached.value().address, 1);
            const u8 value = static_cast<u8>(before ^ 0x5a);
            *reinterpret_cast<volatile u8*>(uncached.value().address) = value;
            report.uncached_value = read_register(uncached.value().address, 1);
            report.write_combining_value = read_register(combining.value().address, 1);
            report.scratch_written = value;
            if (report.uncached_value != value || report.write_combining_value != value)
            {
                return Status::fault("the scratch register did not keep the value written through ioremap");
            }
        }
        else
        {
            report.uncached_value = read_register(uncached.value().address, probe.width);
            report.write_combining_value = read_register(combining.value().address, probe.width);
            if (report.uncached_value != probe.expected || report.write_combining_value != probe.expected)
            {
                return Status::fault("the device register reads differently through ioremap");
            }
        }
        report.maps += 2;
        // Refusals: RAM, an empty range, a cached device mapping, a vmap
        // handle, and a second unmap.
        auto ram = native_module_physical_address(pair.address, page_size);
        if (!ram)
        {
            return ram.status();
        }
        report.refusals += native_module_ioremap(module_context, ram.value(), page_size).status().code()
                           == StatusCode::invalid_argument;
        report.refusals +=
            native_module_ioremap(module_context, probe.physical, 0).status().code() == StatusCode::invalid_argument;
        report.refusals +=
            native_module_ioremap(module_context, probe.physical, 4, MappingAttribute::cached).status().code()
            == StatusCode::invalid_argument;
        report.refusals += native_module_vunmap(module_context, report.uncached).code() == StatusCode::invalid_argument;
        auto extra = native_module_ioremap(module_context, probe.physical, probe.width);
        if (!extra)
        {
            return extra.status();
        }
        if (auto status = native_module_iounmap(module_context, extra.value()); !status)
        {
            return status;
        }
        report.refusals += native_module_iounmap(module_context, extra.value()).code() == StatusCode::invalid_argument;
        ++report.maps;
        return Status::success();
    }

    Status release() override
    {
        for (auto& mapping : kept_vmaps)
        {
            if (mapping.generation != 0)
            {
                if (auto status = native_module_vunmap(module_context, mapping); !status)
                {
                    return status;
                }
                mapping = {};
            }
        }
        for (auto& mapping : kept_ioremaps)
        {
            if (mapping.generation != 0)
            {
                if (auto status = native_module_iounmap(module_context, mapping); !status)
                {
                    return status;
                }
                mapping = {};
            }
        }
        for (auto& run : runs)
        {
            if (run.generation != 0)
            {
                if (auto status = native_module_put_pages(run); !status)
                {
                    return status;
                }
                run = {};
            }
        }
        if (pair.generation != 0)
        {
            if (auto status = native_module_put_pages(pair); !status)
            {
                return status;
            }
            pair = {};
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
        static_cast<MappingsFixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    if (auto status = native_module_withdraw_device(context, device_name); !status)
    {
        return status;
    }
    return device.release();
}
} // namespace

OK_NATIVE_MODULE("ok-fixture-mappings", "1", init, exit);
