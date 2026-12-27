#pragma once

// Configuration registers of the functions on PCI bus 0. Most boards reach
// them through one address register and one data register for the whole
// machine, so two CPUs, or two modules on them, that select a register at the
// same time access each other's device. The kernel owns the pair and its lock
// (rank pci_config, a leaf): drivers call these and touch neither the
// registers nor a lock of their own, which would be one lock per module.
//
//   i386, x86_64   ports 0xcf8 and 0xcfc
//   mips, mips64   the GT-64120's pair, through KSEG1
//   ppc            the e500 host bridge's pair
//   loongarch64    the virt board's ECAM window, one access per register
//   others         none: their boards use virtio-mmio
//
// Callable on every profile, from any context that may take a leaf spin lock,
// interrupt handlers included. Values are the registers' own, in CPU order.

#include "ok/arch/arch.hpp"
#include "ok/core/types.hpp"

namespace ok::arch
{

struct PciFunction
{
    u8 slot{0};     // 0..31
    u8 function{0}; // 0..7
};

[[nodiscard]] consteval bool pci_config_available()
{
    using enum Architecture;
    constexpr auto a = configured_architecture();
    return a == i386 || a == x86_64 || a == loongarch64 || a == mips || a == mips64 || a == ppc;
}

// `offset` is a multiple of 4 below 256. A read of anything else, of an absent
// function or on a profile without PCI gives all ones, as the bus does; such a
// write does nothing.
[[nodiscard]] u32 pci_config_read(PciFunction function, u16 offset);
void pci_config_write(PciFunction function, u16 offset, u32 value);

// Clears, then sets bits, in one hold: other users of the function see no
// half-done change. The status half of the register at 4 clears where ones
// are written, so it is written as zero except for the bits in `set`.
void pci_config_update(PciFunction function, u16 offset, u32 clear, u32 set);

} // namespace ok::arch
