#pragma once

// The kernel serializes the board's configuration cycles, including a
// complete command update. Callers use aligned dwords in CPU byte order.

#include "ok/arch/arch.hpp"
#include "ok/core/types.hpp"

namespace ok::arch
{

struct PciFunction
{
    u8 slot{0};     // 0..31
    u8 function{0}; // 0..7
    u8 bus{0};
    u16 segment{0};

    constexpr bool operator==(const PciFunction&) const = default;
};

[[nodiscard]] consteval bool pci_config_available()
{
    return true;
}

// ECAM supports offsets below 4096, register pairs below 256. Invalid or
// absent reads return all ones and invalid writes have no effect.
[[nodiscard]] u32 pci_config_read(PciFunction function, u16 offset);
void pci_config_write(PciFunction function, u16 offset, u32 value);

// Clears, then sets bits, in one hold: other users of the function see no
// half-done change. The status half of the register at 4 clears where ones
// are written, so it is written as zero except for the bits in `set`.
void pci_config_update(PciFunction function, u16 offset, u32 clear, u32 set);

} // namespace ok::arch
