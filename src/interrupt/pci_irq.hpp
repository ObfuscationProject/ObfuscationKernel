#pragma once

#include "../boot/pci.hpp"
#include "ok/driver/pci.hpp"

namespace ok::interrupt
{
struct Message
{
    IrqLine line{};
    u64 address{};
    u32 data{};
};

template <arch::Architecture A>
Result<Message> controller_message(usize index, bool apic = false, u64 frame = 0, u32 typer = 0)
{
    using enum arch::Architecture;
    if constexpr (A == i386 || A == x86_64)
    {
        if (apic && index < 32)
        {
            return Message{static_cast<IrqLine>(32 + index), 0xfee00000, static_cast<u32>(64 + index)};
        }
    }
    else if constexpr (A == aarch64 || A == arm32)
    {
        const u32 first = (typer >> 16) & 0x3ff;
        const u32 count = typer & 0x3ff;
        if (frame && first >= 32 && index < count && first + index < max_irq_lines)
        {
            return Message{static_cast<IrqLine>(first + index), frame + 0x40, static_cast<u32>(first + index)};
        }
    }
    else if constexpr (A == loongarch64)
    {
        if (index < 192)
        {
            return Message{static_cast<IrqLine>(64 + index), 0x2ff00000, static_cast<u32>(64 + index)};
        }
    }
    return Status::unsupported("no MSI vector on this controller");
}

struct MessageTarget
{
    arch::PciFunction function{};
    u16 msi_address{};
    volatile u32* table{};
};

inline constinit smp::RankedSpinLock<smp::LockRank::pci_message> message_lock{};
Result<Message> pci_message(const boot::PciHost& host, usize index);
Status unbind_pci_irq(IrqLine line, IrqHandler handler, void* context, MessageTarget* message);
Status bind_pci_irq(
    PlatformLine source,
    smp::CpuId cpu,
    IrqHandler handler,
    void* data,
    MessageTarget* message,
    u32 generation
);
} // namespace ok::interrupt
