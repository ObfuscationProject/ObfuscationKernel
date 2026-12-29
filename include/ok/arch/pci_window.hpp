#pragma once

// Legacy bus-zero placement hints. Managed devices use the host ranges
// and the translated physical address returned by the PCI service.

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

template <Architecture A>
[[nodiscard]] consteval PciDriverWindow pci_driver_window()
{
    using enum Architecture;
    constexpr u64 size = 32 * pci_driver_slot_size;
    if constexpr (A == i386 || A == x86_64)
    {
        return {0xe0000000, size};
    }
    else if constexpr (A == aarch64 || A == arm32)
    {
        return {0x10000000, size};
    }
    else if constexpr (A == rv32 || A == rv64)
    {
        return {0x40000000, size};
    }
    else if constexpr (A == loongarch64)
    {
        return {0x50000000, size};
    }
    else if constexpr (A == mips || A == mips64)
    {
        return {0x10000000, size};
    }
    else if constexpr (A == ppc)
    {
        return {0xc0000000, size};
    }
    else
    {
        return {};
    }
}

// Where a slot goes when firmware put another device over its place in the
// window above; the size is 0 on the profiles that have no such place.
template <Architecture A>
[[nodiscard]] consteval PciDriverWindow pci_driver_spare_window()
{
    using enum Architecture;
    if constexpr (A == i386 || A == x86_64)
    {
        return {0xf8000000, 32 * pci_driver_slot_size};
    }
    else
    {
        return {};
    }
}

// The window of one slot on the configured profile, as the bus sees it (MIPS
// drivers add the KSEG1 offset themselves); 0 where there is no window.
[[nodiscard]] constexpr uptr pci_driver_slot(u8 slot, bool spare = false)
{
    constexpr auto first = pci_driver_window<configured_architecture()>();
    constexpr auto second = pci_driver_spare_window<configured_architecture()>();
    const auto& window = spare ? second : first;
    return window.size != 0 && slot < 32 ? static_cast<uptr>(window.base + slot * pci_driver_slot_size) : 0;
}

} // namespace ok::arch
