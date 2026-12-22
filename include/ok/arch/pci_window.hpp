#pragma once

// Where distribution PCI drivers place the memory BARs of the devices they
// take, per profile: one MiB for each of bus 0's 32 slots, at an address that
// every kernel and user address space reaches uncached and that is the same
// on the CPU and on the PCI bus. The kernel owns the choice because it owns
// the translation; drivers take it from here and keep no copy.
//
//   i386, x86_64   0xe0000000: the PC boards put no RAM at or above it below
//                  4 GiB, whatever the machine's memory size, and firmware
//                  places its own BARs from the top of the PCI hole down.
//   loongarch64    0x50000000, inside the virt board's PCIe memory window.
//   mips, mips64   0x10000000, the GT-64120 window, reached through KSEG1.
//   ppc            0xc0000000, the e500 outbound window (boot TLB1 entry).
//   others         none: their boards use virtio-mmio.

#include "ok/arch/arch.hpp"
#include "ok/core/types.hpp"

namespace ok::arch
{

struct PciDriverWindow
{
    u64 base{0};
    u64 size{0};
};

inline constexpr u64 pci_driver_slot_size = 0x100000;

template <Architecture A> [[nodiscard]] consteval PciDriverWindow pci_driver_window()
{
    using enum Architecture;
    constexpr u64 size = 32 * pci_driver_slot_size;
    if constexpr (A == i386 || A == x86_64)
        return {0xe0000000, size};
    else if constexpr (A == loongarch64)
        return {0x50000000, size};
    else if constexpr (A == mips || A == mips64)
        return {0x10000000, size};
    else if constexpr (A == ppc)
        return {0xc0000000, size};
    else
        return {};
}

// The window of one slot on the configured profile, as the bus sees it (MIPS
// drivers add the KSEG1 offset themselves); 0 where there is no window.
[[nodiscard]] constexpr uptr pci_driver_slot(u8 slot)
{
    constexpr auto window = pci_driver_window<configured_architecture()>();
    return window.size != 0 && slot < 32 ? static_cast<uptr>(window.base + slot * pci_driver_slot_size) : 0;
}

} // namespace ok::arch
