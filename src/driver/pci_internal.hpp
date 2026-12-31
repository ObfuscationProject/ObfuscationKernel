#pragma once
#include "ok/arch/pci_config.hpp"
#include "ok/core/module_abi.hpp"
#include "ok/memory/module_memory.hpp"

namespace ok::arch
{
void discover_pci_hosts();
Status reserve_pci_config(PciFunction);
void release_pci_config(PciFunction);
void managed_pci_write(PciFunction, u16 offset, u32 value);
// pci_config_update() for the owner of a reserved function.
void managed_pci_update(PciFunction, u16 offset, u32 clear, u32 set);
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

// A driver domain owns its function like a module, under a slot that no module has.
// Every domain counts its generations by itself.
constexpr NativeModuleContext domain_owner(u32 place, u32 generation)
{
    return {static_cast<u32>(memory::kernel_memory_slot), generation << 1 | place};
}
} // namespace ok::pci
