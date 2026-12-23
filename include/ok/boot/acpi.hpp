#pragma once

#include "ok/core/types.hpp"

#include <array>
#include <span>

namespace ok::boot
{

struct CpuTopologyMap;

inline constexpr usize max_acpi_table_bytes = 256 * 1024;

// Physical memory access for firmware table discovery. window returns exactly
// size readable bytes at physical, or an empty span when that range cannot be
// read; nothing outside a returned window is ever touched. Windows must stay
// valid until the parse call returns. Hosted tests supply synthetic memory, the
// kernel its boot identity map.
struct PhysicalReader
{
    using Window = std::span<const std::byte> (*)(void* context, u64 physical, usize size);
    Window window{};
    void* context{};
};

// One MADT I/O APIC: its registers and the first global system interrupt
// (GSI) its redirection entries carry.
struct IoApicDescription
{
    u32 id{};
    u64 address{};
    u32 gsi_base{};
};

// How a GSI is wired: an ISA interrupt source override's MPS INTI flags, with
// "conforms to the bus" already resolved (ISA: edge, active high).
struct GsiWiring
{
    u32 gsi{};
    bool level{};
    bool active_low{};
};

// The MADT's interrupt controller description for the x86 I/O APIC path. An
// ISA IRQ without an override is the GSI of the same number, edge-triggered
// and active high; a GSI no ISA IRQ reaches is a PCI line, level-triggered and
// active low.
struct MadtInterrupts
{
    static constexpr usize max_io_apics = 4;
    static constexpr usize isa_irqs = 16;

    std::array<IoApicDescription, max_io_apics> io_apics{};
    usize io_apic_count{};
    // Indexed by ISA IRQ; `overridden` marks the IRQs an override names.
    std::array<GsiWiring, isa_irqs> isa{};
    std::array<bool, isa_irqs> overridden{};
    bool pcat_compat{}; // The board also has the dual 8259 pair.
    bool truncated{};   // More I/O APICs than max_io_apics.
    // A malformed I/O APIC or override entry: nothing else is recorded and
    // the I/O APIC must not be used. The CPU map is unaffected.
    bool rejected{};

    [[nodiscard]] constexpr GsiWiring isa_irq(u8 irq) const
    {
        if (irq >= isa_irqs)
        {
            return {irq, false, false};
        }
        return overridden[irq] ? isa[irq] : GsiWiring{irq, false, false};
    }

    // The wiring of `gsi`: an ISA IRQ's that reaches it, otherwise PCI's.
    [[nodiscard]] constexpr GsiWiring gsi(u32 number) const
    {
        for (u8 irq = 0; irq < isa_irqs; ++irq)
        {
            if (isa_irq(irq).gsi == number && (overridden[irq] || !reached_by_override(number)))
            {
                return isa_irq(irq);
            }
        }
        return {number, true, true};
    }

private:
    [[nodiscard]] constexpr bool reached_by_override(u32 number) const
    {
        for (u8 irq = 0; irq < isa_irqs; ++irq)
        {
            if (overridden[irq] && isa[irq].gsi == number)
            {
                return true;
            }
        }
        return false;
    }
};

// Scan the first KiB of the EBDA (real-mode segment at 0x40E) and then
// 0xE0000-0xFFFFF on 16-byte boundaries for an "RSD PTR " structure whose
// ACPI 1.0 checksum, and for revision 2+ its length and extended checksum, hold.
Status find_acpi_rsdp(PhysicalReader reader, u64& rsdp);

// Follow the XSDT (revision 2+ with a nonzero address) or the RSDT to the MADT
// and record its usable local APIC and x2APIC entries. Enabled entries are
// present CPUs; online-capable but not enabled entries are recorded disabled;
// entries with neither flag are skipped. The boot CPU is unknown until the
// caller marks its own APIC id with mark_boot_cpu. With `interrupts`, also
// record the I/O APIC and ISA interrupt source override entries; a malformed
// one marks them rejected instead of failing the parse. Failure leaves both
// outputs unchanged; no table length is trusted beyond the reader's window.
Status parse_acpi_madt(PhysicalReader reader, u64 rsdp, CpuTopologyMap& output, MadtInterrupts* interrupts = nullptr);

// The ACPI controls of a soft power-off and a reset (src/arch/terminal_power.cpp).
enum class AcpiSpace : u8
{
    memory = 0,
    io = 1,
};

struct AcpiRegister
{
    bool present{};
    AcpiSpace space{AcpiSpace::io};
    u64 address{};
    u8 width{}; // access bytes: 1, 2 or 4
};

struct AcpiPowerControl
{
    // Fixed hardware: PM1a/PM1b control blocks (16-bit I/O); hardware-reduced:
    // the sleep control register. Each takes SLP_TYP | SLP_EN.
    AcpiRegister pm1a_control{};
    AcpiRegister pm1b_control{};
    AcpiRegister sleep_control{};
    bool hardware_reduced{};
    bool s5{};            // DSDT \_S5_ found
    u8 s5_a{};            // SLP_TYPa
    u8 s5_b{};            // SLP_TYPb
    AcpiRegister reset{}; // FADT RESET_REG with RESET_REG_SUP set
    u8 reset_value{};
};

// Follow the XSDT or RSDT to the FADT, take its PM1 control blocks (64-bit X_
// fields first), sleep control register, reset register (only with the
// RESET_REG_SUP flag) and the DSDT's \_S5_ package. Registers outside system
// memory and system I/O, and widths other than 1, 2 or 4 bytes, are left
// absent. Failure leaves output unchanged; no length is trusted beyond the
// reader's window.
Status parse_acpi_power(PhysicalReader reader, u64 rsdp, AcpiPowerControl& output);

// What the FADT says of the PC's CMOS clock.
struct AcpiCmosClock
{
    bool absent{};      // IAPC_BOOT_ARCH: CMOS RTC Not Present
    u8 century_index{}; // the CENTURY field, a CMOS RAM index; 0 for none
};

// A CENTURY outside CMOS RAM (0x0e..0x7f) names no register and reads as 0.
// Failure leaves output unchanged.
Status parse_acpi_cmos_clock(PhysicalReader reader, u64 rsdp, AcpiCmosClock& output);

} // namespace ok::boot
