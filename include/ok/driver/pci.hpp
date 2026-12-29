#pragma once

#include "ok/arch/pci_config.hpp"
#include "ok/core/module_abi.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/memory/kernel_mappings.hpp"

namespace ok
{
struct PciDevice
{
    arch::PciFunction address{};
    u16 vendor{}, device{};
    u32 class_code{};
    u8 revision{}, header{};
};

struct PciBar
{
    u64 bus{}, physical{}, size{};
    bool io{}, wide{}, prefetch{};
};

enum class PciInterrupt : u8
{
    intx,
    msi,
    msix
};

// Inventory is stable until shutdown. A removed entry reports no_device.
Result<PciDevice> native_module_pci_device(usize index);
Result<u16> native_module_pci_capability(arch::PciFunction address, u16 id, bool extended = false);
Result<interrupt::PlatformLine> native_module_pci_intx(arch::PciFunction address);

// The context owns the entire function. Release also retires its IRQs and mappings.
Status native_module_pci_claim(const NativeModuleContext&, arch::PciFunction);
Status native_module_pci_release(const NativeModuleContext&, arch::PciFunction);
Result<PciBar> native_module_pci_bar(const NativeModuleContext&, arch::PciFunction, u8 bar);
Result<memory::KernelMapping> native_module_pci_map(
    const NativeModuleContext&,
    arch::PciFunction,
    u8 bar,
    u64 offset,
    usize size,
    memory::MappingAttribute attribute = memory::MappingAttribute::uncached
);
Status native_module_pci_unmap(const NativeModuleContext&, arch::PciFunction, const memory::KernelMapping&);
Result<memory::DmaCoherentBuffer> native_module_pci_allocate_coherent(
    const NativeModuleContext&,
    arch::PciFunction,
    usize size,
    u64 mask
);
Status native_module_pci_free_coherent(const NativeModuleContext&, arch::PciFunction, const memory::DmaCoherentBuffer&);
Status native_module_pci_master(const NativeModuleContext&, arch::PciFunction, bool enabled);
Status native_module_pci_reset(const NativeModuleContext&, arch::PciFunction);

// One call per MSI-X table entry. INTx and single-message MSI take index zero.
Result<interrupt::IrqLine> native_module_pci_irq(
    const NativeModuleContext&,
    arch::PciFunction,
    PciInterrupt kind,
    u16 index,
    smp::CpuId cpu,
    interrupt::IrqHandler handler,
    void* data
);
Status native_module_pci_mask(const NativeModuleContext&, arch::PciFunction, u16 index, bool masked);
Status native_module_pci_route(const NativeModuleContext&, arch::PciFunction, u16 index, smp::CpuId cpu);
Status native_module_pci_free_irq(const NativeModuleContext&, arch::PciFunction, u16 index);
} // namespace ok
