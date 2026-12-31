#if defined(OK_KERNEL_FREESTANDING)
#include "ok/arch/clock.hpp"
#include "ok/arch/kernel_mappings.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/module_services.hpp"
#include "pci_internal.hpp"
#include "pci_service.hpp"

namespace ok
{
namespace pci
{
namespace
{
struct Hardware
{
    static u32 read(Address a, u16 off)
    {
        return arch::pci_config_read(a, off);
    }

    static void write(Address a, u16 off, u32 value)
    {
        arch::managed_pci_write(a, off, value);
    }

    static Result<Mapping> map(const NativeModuleContext& owner, u64 physical, usize size, Attribute attr)
    {
        return native_module_loader()
            .kernel_mappings()
            .map_device<arch::KernelMappingOps>(owner.slot, physical, size, attr);
    }

    static Status unmap(const NativeModuleContext& owner, const Mapping& mapping)
    {
        return native_module_loader().kernel_mappings().unmap<arch::KernelMappingOps>(owner.slot, mapping);
    }

    static constexpr auto allocate = native_module_dma_allocate_coherent;
    static constexpr auto free = native_module_dma_free_coherent;
    static constexpr auto reserve = arch::reserve_pci_config;
    static constexpr auto release = arch::release_pci_config;
    static constexpr auto legacy = interrupt::pci_intx_line;
    static constexpr auto message = interrupt::pci_message;
    static constexpr auto bound = interrupt::platform_irq_bound;
    static constexpr auto bind = interrupt::bind_pci_irq;
    static constexpr auto unbind = interrupt::unbind_pci_irq;
    static constexpr auto route = interrupt::retarget_platform_irq;

    static Status delay(unsigned ms)
    {
        const auto start = arch::monotonic_nanoseconds();
        if (!start)
        {
            return start.status();
        }
        for (usize i = 0; i < 100000000; ++i)
        {
            auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return now.status();
            }
            if (now.value() - start.value() >= u64{ms} * 1000000)
            {
                return {};
            }
            arch::ArchOperations::spin_pause();
        }
        return Status::io_error("FLR clock stalled");
    }
};

constinit Service<Hardware> devices{};
auto& fabric = devices.bus;
using Fabric = Bus<Hardware>;

// Unbinding may wait for a remote snapshot. Never spin in a callback
// behind the caller waiting for it.
constinit std::atomic_flag active{};

struct Guard
{
    bool held = !active.test_and_set(std::memory_order_acquire);

    ~Guard()
    {
        if (held)
        {
            active.clear(std::memory_order_release);
        }
    }
};

constexpr auto busy = Status::busy("PCI management operation in progress");
constinit bool stopped{};
constinit std::array<u32, max_native_modules> retired{};

template <class F>
auto access(const NativeModuleContext& c, Address a, F call, bool claim = false) -> decltype(call(fabric.nodes[0]))
{
    Guard guard;
    if (!guard.held)
    {
        return busy;
    }
    const bool domain = c.slot == memory::kernel_memory_slot && c.generation;
    if (stopped || (!domain && (!native_module_loader().memory_slot(c) || retired[c.slot] == c.generation)))
    {
        return Status::denied("inactive PCI owner");
    }
    if (!claim)
    {
        auto checked = devices.owned(c, a);
        if (!checked)
        {
            return checked.status();
        }
        return call(*checked.value());
    }
    auto* n = fabric.find(a);
    if (!n)
    {
        return missing;
    }
    return call(*n);
}
} // namespace

Status initialize()
{
    arch::discover_pci_hosts();
    for (usize i = 0; i < boot::pci_hosts.count; ++i)
    {
        if (auto status = fabric.scan(boot::pci_hosts.hosts[i]); !status)
        {
            return status;
        }
    }
    return {};
}

#if defined(OK_ENABLE_TEST_POINTS)
bool guest_check()
{
    for (usize i = 0; i < fabric.count; ++i)
    {
        auto& n = fabric.nodes[i];
        const auto& d = n.device;
        if (d.vendor != 0x1af4 || (d.device != 0x1001 && d.device != 0x1042))
        {
            continue;
        }
        if (!Fabric::present(n) || n.bad || (Hardware::read(d.address, 4) & 4))
        {
            return false;
        }
        for (const auto& r : n.bars)
        {
            if (r.placed && !r.bar.io && r.bar.size && !(r.bar.bus & (r.bar.size - 1)))
            {
                if (!Fabric::claim(n, {~u32{0}, 1}))
                {
                    return false;
                }
                const auto command = Hardware::read(d.address, 4);
                const auto* host = boot::pci_hosts.find(d.address.segment, d.address.bus);
                const bool routed = host && (!host->route_count || devices.intx(n));
                return Fabric::restore(n) && (command & 6) == 2 && routed;
            }
        }
    }
    return false;
}

#endif

bool reserved(u64 physical, usize size)
{
    return fabric.protects(physical, size);
}

Status cleanup(const NativeModuleContext& owner)
{
    Guard guard;
    if (!guard.held)
    {
        return busy;
    }
    // A destructor must not reacquire a claim after the final drain.
    if (owner.slot < retired.size())
    {
        retired[owner.slot] = owner.generation;
    }
    return devices.cleanup(owner);
}

Status shutdown()
{
    Guard guard;
    if (!guard.held)
    {
        return busy;
    }
    stopped = true;
    return fabric.shutdown();
}
} // namespace pci

Result<PciDevice> native_module_pci_device(usize index)
{
    pci::Guard guard;
    if (!guard.held)
    {
        return pci::busy;
    }
    if (index >= pci::fabric.count)
    {
        return Status::not_found("end of PCI inventory");
    }
    auto& n = pci::fabric.nodes[index];
    if (!pci::Fabric::present(n))
    {
        return pci::missing;
    }
    return n.device;
}

Result<u16> native_module_pci_capability(pci::Address a, u16 id, bool extended)
{
    pci::Guard guard;
    if (!guard.held)
    {
        return pci::busy;
    }
    auto* n = pci::fabric.find(a);
    if (!n)
    {
        return pci::missing;
    }
    return pci::Fabric::capability(*n, id, extended);
}

Result<interrupt::PlatformLine> native_module_pci_intx(pci::Address a)
{
    pci::Guard guard;
    if (!guard.held)
    {
        return pci::busy;
    }
    auto* n = pci::fabric.find(a);
    if (!n)
    {
        return pci::missing;
    }
    return pci::devices.intx(*n);
}

Status native_module_pci_claim(const NativeModuleContext& c, pci::Address a)
{
    return pci::access(c, a, [&](auto& n) { return pci::Fabric::claim(n, c); }, true);
}

Status native_module_pci_release(const NativeModuleContext& c, pci::Address a)
{
    return pci::access(c, a, [](auto& n) { return pci::devices.release(n); });
}

Result<PciBar> native_module_pci_bar(const NativeModuleContext& c, pci::Address a, u8 i)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.bar(n, i); });
}

Result<pci::Mapping> native_module_pci_map(
    const NativeModuleContext& c,
    pci::Address a,
    u8 i,
    u64 offset,
    usize size,
    pci::Attribute attr
)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.map(n, i, offset, size, attr); });
}

Status native_module_pci_unmap(const NativeModuleContext& c, pci::Address a, const pci::Mapping& mapping)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.unmap(n, mapping); });
}

Result<memory::DmaCoherentBuffer> native_module_pci_allocate_coherent(
    const NativeModuleContext& c,
    pci::Address a,
    usize size,
    u64 mask
)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.allocate(n, size, mask); });
}

Status native_module_pci_free_coherent(
    const NativeModuleContext& c,
    pci::Address a,
    const memory::DmaCoherentBuffer& buffer
)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.free(n, buffer); });
}

Status native_module_pci_master(const NativeModuleContext& c, pci::Address a, bool enabled)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.master(n, enabled); });
}

Status native_module_pci_reset(const NativeModuleContext& c, pci::Address a)
{
    return pci::access(c, a, [](auto& n) { return pci::devices.reset(n); });
}

Result<pci::Line> native_module_pci_irq(
    const NativeModuleContext& c,
    pci::Address a,
    PciInterrupt kind,
    u16 index,
    smp::CpuId cpu,
    interrupt::IrqHandler handler,
    void* data
)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.irq(n, kind, index, cpu, handler, data); });
}

Status native_module_pci_mask(const NativeModuleContext& c, pci::Address a, u16 index, bool masked)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.mask(n, index, masked); });
}

Status native_module_pci_route(const NativeModuleContext& c, pci::Address a, u16 index, smp::CpuId cpu)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.route(n, index, cpu); });
}

Status native_module_pci_free_irq(const NativeModuleContext& c, pci::Address a, u16 index)
{
    return pci::access(c, a, [&](auto& n) { return pci::devices.free_irq(n, index); });
}
} // namespace ok
#endif
