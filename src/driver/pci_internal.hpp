#pragma once
#include "ok/arch/pci_config.hpp"
#include "ok/core/module_abi.hpp"

namespace ok::arch
{
void discover_pci_hosts();
Status reserve_pci_config(PciFunction);
void release_pci_config(PciFunction);
void managed_pci_write(PciFunction, u16 offset, u32 value);
} // namespace ok::arch

namespace ok::pci
{
Status initialize();
#if defined(OK_ENABLE_TEST_POINTS)
bool guest_check();
#endif
bool reserved(u64 address, usize size);
Status cleanup(const NativeModuleContext& owner);
Status shutdown();
} // namespace ok::pci
