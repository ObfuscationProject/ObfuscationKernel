#pragma once

#include "../../driver/pci_internal.hpp"
#include "../../interrupt/pci_irq.hpp"
#include "ok/arch/dma.hpp"
#include "ok/smp/bringup.hpp"
#include "timer.hpp"

namespace ok::arch::x86
{
// The IDT reserves 64..95 for direct local APIC messages. Source masking
// belongs to the endpoint. A late message still needs a local EOI.
template <class Lines>
class PcMessages
{
    Lines lines_{};
    u32 boot_id_{};
    using Line = interrupt::IrqLine;

public:
    Status initialize()
    {
        if (local_hz)
        {
            boot_id_ = lapic::reg(lapic::id) >> 24;
        }
        return lines_.initialize();
    }

    auto name() const
    {
        return lines_.name();
    }

    usize line_count() const
    {
        return 64;
    }

    bool loses_masked_edges() const
    {
        if constexpr (requires { lines_.loses_masked_edges(); })
        {
            return lines_.loses_masked_edges();
        }
        return false;
    }

    Status configure(Line l, interrupt::IrqTrigger t)
    {
        if (l < 32)
        {
            return lines_.configure(l, t);
        }
        if (l >= line_count() || t != interrupt::IrqTrigger::edge)
        {
            return Status::denied("reserved MSI vector");
        }
        return {};
    }

    Status mask(Line l)
    {
        return l < 32 ? lines_.mask(l) : Status{};
    }

    Status unmask(Line l)
    {
        return l < 32 ? lines_.unmask(l) : Status{};
    }

    Status acknowledge(Line l)
    {
        return l < 32 ? lines_.acknowledge(l) : Status{};
    }

    Status end_of_interrupt(Line l)
    {
        if (l < 32)
        {
            return lines_.end_of_interrupt(l);
        }
        lapic::end_of_interrupt();
        return {};
    }

    Status route(Line l, ok::smp::CpuId cpu, const void* binding = nullptr)
    {
        if (l < 32)
        {
            if constexpr (interrupt::RoutableIrqChip<Lines>)
            {
                return lines_.route(l, cpu);
            }
            return cpu ? Status::unsupported("PIC targets CPU 0") : Status{};
        }
        const auto* t = static_cast<const interrupt::MessageTarget*>(binding);
        if (!t || !local_hz || cpu >= ok::smp::max_cpus || !(ok::smp::online_mask() & (1u << cpu)))
        {
            return Status::unsupported("local APIC unavailable");
        }
        const u64 id = cpu ? ok::smp::cpu_record(cpu).hardware_id : boot_id_;
        if (id > 254)
        {
            return Status::unsupported("MSI requires an xAPIC destination");
        }
        const u32 address = 0xfee00000 | (static_cast<u32>(id) << 12);
        const ok::smp::RankedSpinGuard guard(interrupt::message_lock);
        if (pci_config_read(t->function, 0) == ~0u)
        {
            return Status{StatusCode::no_device};
        }
        if (t->table)
        {
            const u32 mask = t->table[3];
            t->table[3] = 1;
            dma_barrier();
            t->table[0] = address;
            dma_barrier();
            t->table[3] = mask;
            if (t->table[0] != address)
            {
                return Status::io_error("MSI-X route rejected");
            }
        }
        else
        {
            managed_pci_write(t->function, t->msi_address, address);
            if (pci_config_read(t->function, t->msi_address) != address)
            {
                return Status::io_error("MSI route rejected");
            }
        }
        return {};
    }
};
} // namespace ok::arch::x86
