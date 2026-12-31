#pragma once

#include "../interrupt/pci_irq.hpp"
#include "ok/arch/dma.hpp"
#include "pci_bus.hpp"

namespace ok::pci
{
using Mapping = memory::KernelMapping;
using Attribute = memory::MappingAttribute;
using Line = interrupt::IrqLine;
using Kind = PciInterrupt;

template <class Ops>
class Service
{
    using Fabric = Bus<Ops>;

    struct Map
    {
        Node* node{};
        Mapping mapping{};
    };

    struct Buffer
    {
        Node* node{};
        memory::DmaCoherentBuffer value{};
    };

    std::array<Buffer, 128> buffers{};

    struct Vector
    {
        Node* node{};
        Kind kind{};
        u16 index{}, cap{};
        Line line{};
        interrupt::IrqHandler handler{};
        void* data{};
        interrupt::MessageTarget target{};
        bool bound{};
    };

    std::array<Map, 128> maps{};
    std::array<Vector, 128> irqs{};

    Vector* lookup(Node& n, u16 index)
    {
        for (auto& v : irqs)
        {
            if (v.node == &n && v.index == index)
            {
                return &v;
            }
        }
        return nullptr;
    }

    static Status update(Node& n, u16 off, u32 clear, u32 set)
    {
        if (!Fabric::present(n))
        {
            return missing;
        }
        auto a = n.device.address;
        const u32 old = Ops::read(a, off);
        if (old == ~0u)
        {
            return missing;
        }
        const u32 value = (old & ~clear) | set;
        if (off == 4)
        {
            return Fabric::command(n, value);
        }
        Ops::write(a, off, value);
        const auto check = Ops::read(a, off);
        if (check == ~0u)
        {
            return missing;
        }
        return ((check ^ value) & (clear | set)) ? Status::io_error("PCI control did not latch") : Status{};
    }

    static Status mask(Vector& v, bool masked)
    {
        auto& n = *v.node;
        if (!Fabric::present(n))
        {
            return missing;
        }
        if (v.kind == Kind::intx)
        {
            return update(n, 4, 0x400, masked ? 0x400 : 0);
        }
        const smp::RankedSpinGuard guard(interrupt::message_lock);
        if (v.kind == Kind::msi)
        {
            return update(n, v.cap, 1u << 16, masked ? 0 : 1u << 16);
        }
        auto* table = v.target.table;
        table[3] = masked ? 1 : 0;
        arch::dma_barrier();
        return table[3] == (masked ? 1u : 0u) ? Status{} : Status::io_error("MSI-X vector mask failed");
    }

    static Result<volatile u32*> table(Node& n, u16 cap, u16 index)
    {
        const auto a = n.device.address;
        const auto control = Ops::read(a, cap);
        const usize entries = 1 + ((control >> 16) & 2047);
        const u32 info = Ops::read(a, cap + 4);
        const usize bir = info & 7;
        const u32 offset = info & ~7u;
        if (index >= entries || bir >= 6 || !n.bars[bir].placed)
        {
            return Status::invalid_argument("invalid MSI-X entry");
        }
        const auto& b = n.bars[bir].bar;
        if (b.io || offset > b.size || 16 * entries > b.size - offset)
        {
            return Status::invalid_argument("MSI-X table outside BAR");
        }
        if (!n.table.size)
        {
            if (auto s = update(n, cap, 0x80000000, 0x40000000); !s)
            {
                return s;
            }
            auto mapped = Ops::map(n.owner, b.physical + offset, entries * 16, Attribute::uncached);
            if (!mapped)
            {
                return mapped.status();
            }
            n.table = mapped.value();
            // No stale entry may fire when Function Mask is cleared.
            auto* base = reinterpret_cast<volatile u32*>(n.table.address);
            for (usize i = 0; i < entries; ++i)
            {
                base[i * 4 + 3] = 1;
            }
            arch::dma_barrier();
        }
        if (16 * entries != n.table.size)
        {
            return Status::io_error("MSI-X table changed");
        }
        return reinterpret_cast<volatile u32*>(n.table.address) + index * 4;
    }

    static Status prepare(Vector& v, const interrupt::Message& msg)
    {
        auto& n = *v.node;
        const auto a = n.device.address;
        const u16 cap = v.cap;
        v.target.function = a;
        if (v.kind == Kind::msix)
        {
            if (cap > 0xf4)
            {
                return Status::invalid_argument("truncated MSI-X capability");
            }
            auto entry = table(n, cap, v.index);
            if (!entry)
            {
                return entry.status();
            }
            auto* words = entry.value();
            v.target.table = words;
            if (words[3] != 1)
            {
                return Status::io_error("MSI-X table not masked");
            }
            words[0] = static_cast<u32>(msg.address);
            words[1] = static_cast<u32>(msg.address >> 32);
            words[2] = msg.data;
            arch::dma_barrier();
            return words[2] == msg.data ? Status{} : Status::io_error("MSI-X entry readback failed");
        }
        const auto control = Ops::read(a, cap);
        const bool wide = control & (1u << 23), per_vector = control & (1u << 24);
        const u16 data = cap + (wide ? 12 : 8);
        if (data > (per_vector ? 0xf4 : 0xfc) || (!wide && msg.address >> 32))
        {
            return Status::unsupported("invalid MSI capability or address");
        }
        if (auto s = update(n, cap, 0x710000, 0); !s)
        {
            return s;
        }
        v.target.msi_address = cap + 4;
        Ops::write(a, cap + 4, static_cast<u32>(msg.address));
        if (wide)
        {
            Ops::write(a, cap + 8, static_cast<u32>(msg.address >> 32));
        }
        Ops::write(a, data, msg.data);
        if (per_vector)
        {
            Ops::write(a, data + 4, 0);
        }
        if ((Ops::read(a, data) & 65535) != msg.data)
        {
            return Status::io_error("MSI data readback failed");
        }
        return {};
    }

    bool other(const Node& n, const Vector* except = nullptr) const
    {
        for (const auto& v : irqs)
        {
            if (&v != except && v.node == &n)
            {
                return true;
            }
        }
        return false;
    }

    static Status close_table(Node& n)
    {
        if (!n.table.size)
        {
            return {};
        }
        if (auto s = Ops::unmap(n.owner, n.table); !s)
        {
            return s;
        }
        n.table = {};
        return {};
    }

    Status retire(Vector& v)
    {
        auto& n = *v.node;
        if (Fabric::present(n))
        {
            if (auto s = mask(v, true); !s && Fabric::present(n))
            {
                return s;
            }
            if (v.kind == Kind::msix && !other(n, &v))
            {
                if (auto s = update(n, v.cap, 0x80000000, 0x40000000); !s && Fabric::present(n))
                {
                    return s;
                }
            }
        }
        if (v.bound)
        {
            if (auto s = Ops::unbind(v.line, v.handler, v.data, v.kind == Kind::intx ? nullptr : &v.target); !s)
            {
                return s;
            }
            v.bound = false;
        }
        if (!other(n, &v))
        {
            if (auto s = close_table(n); !s)
            {
                return s;
            }
        }
        v = {};
        return {};
    }

public:
    Fabric bus{};

    Result<Node*> owned(const NativeModuleContext& c, Address a)
    {
        auto* n = bus.find(a);
        if (!n)
        {
            return missing;
        }
        if (!n->owns(c))
        {
            return Status::denied("unclaimed PCI function");
        }
        return n;
    }

    Result<interrupt::PlatformLine> intx(Node& n)
    {
        auto p = bus.pin(n);
        if (!p)
        {
            return p.status();
        }
        const auto root = p.value().root;
        if (const auto* h = boot::pci_hosts.find(root.segment, root.bus); h && h->route_count)
        {
            const auto* r = h->route(root.bus, root.slot, root.function, p.value().pin);
            if (!r)
            {
                return Status::not_found("firmware has no INTx route");
            }
            return interrupt::PlatformLine{
                r->line,
                r->edge ? interrupt::IrqTrigger::edge : interrupt::IrqTrigger::level
            };
        }
        return Ops::legacy(root.slot, p.value().pin, p.value().line);
    }

    static Result<PciBar> bar(Node& n, u8 index)
    {
        if (!Fabric::present(n))
        {
            return missing;
        }
        if (index >= 6 || !n.bars[index].placed)
        {
            return Status::not_found("PCI BAR not assigned");
        }
        return n.bars[index].bar;
    }

    Result<Mapping> map(Node& n, u8 index, u64 offset, usize size, Attribute attr)
    {
        auto resource = bar(n, index);
        if (!resource)
        {
            return resource.status();
        }
        const auto& b = resource.value();
        if (b.io || !size || offset >= b.size || size > b.size - offset
            || (attr == Attribute::write_combining && !b.prefetch))
        {
            return Status::invalid_argument("invalid PCI mapping");
        }
        for (auto& m : maps)
        {
            if (m.node)
            {
                continue;
            }
            auto result = Ops::map(n.owner, b.physical + offset, size, attr);
            if (result)
            {
                m = {&n, result.value()};
            }
            return result;
        }
        return Status::no_space("PCI mappings full");
    }

    Status unmap(Node& n, const Mapping& mapping)
    {
        for (auto& m : maps)
        {
            if (m.node != &n || m.mapping.record != mapping.record || m.mapping.generation != mapping.generation
                || m.mapping.address != mapping.address || m.mapping.size != mapping.size)
            {
                continue;
            }
            if (auto s = Ops::unmap(n.owner, m.mapping); !s)
            {
                return s;
            }
            m = {};
            return {};
        }
        return Status::denied("mapping does not belong to PCI function");
    }

    Result<memory::DmaCoherentBuffer> allocate(Node& n, usize size, u64 mask)
    {
        if (!Fabric::present(n))
        {
            return missing;
        }
        for (auto& b : buffers)
        {
            if (b.node)
            {
                continue;
            }
            auto result = Ops::allocate(n.owner, size, mask);
            if (result)
            {
                b = {&n, result.value()};
            }
            return result;
        }
        return Status::no_space("PCI DMA allocations full");
    }

    Status free(Node& n, const memory::DmaCoherentBuffer& buffer)
    {
        for (auto& b : buffers)
        {
            if (b.node != &n || b.value.head.generation != buffer.head.generation || b.value.cpu != buffer.cpu
                || b.value.bus != buffer.bus || b.value.size != buffer.size)
            {
                continue;
            }
            if (auto s = Ops::free(b.value); !s)
            {
                return s;
            }
            b = {};
            return {};
        }
        return Status::denied("DMA buffer does not belong to PCI function");
    }

    static Status drain(Node& n)
    {
        auto cap = Fabric::capability(n, 0x10);
        if (!cap)
        {
            return cap.status().code() == StatusCode::not_found ? Status{} : cap.status();
        }
        if (cap.value() > 0xf4)
        {
            return Status::invalid_argument("truncated PCIe capabilities");
        }
        for (unsigned i = 0; i <= 100; ++i)
        {
            const auto status = Ops::read(n.device.address, cap.value() + 8);
            if (status == ~0u)
            {
                return missing;
            }
            if (!(status & (1u << 21)))
            {
                return {};
            }
            if (i == 100)
            {
                break;
            }
            if (auto s = Ops::delay(1); !s)
            {
                return s;
            }
        }
        return Status::busy("PCIe transactions pending");
    }

    static Status master(Node& n, bool enabled)
    {
        return update(n, 4, 4, enabled ? 4 : 0);
    }

    Status reset(Node& n)
    {
        if (other(n))
        {
            return Status::busy("retire interrupts before FLR");
        }
        auto cap = Fabric::capability(n, 0x10);
        if (!cap)
        {
            return cap.status().code() == StatusCode::not_found ? Status::unsupported("no PCIe FLR") : cap.status();
        }
        const u16 off = cap.value();
        const auto a = n.device.address;
        const auto device = Ops::read(a, off + 4);
        if (off > 0xf4 || device == ~0u || !(device & (1u << 28)))
        {
            return Status::unsupported("no PCIe FLR");
        }
        if (auto s = master(n, false); !s)
        {
            return s;
        }
        if (auto s = drain(n); !s)
        {
            return s;
        }
        const auto ctl = Ops::read(a, off + 8);
        if (ctl == ~0u)
        {
            return missing;
        }
        Ops::write(a, off + 8, (ctl & 65535) | 0x8000);
        if (auto s = Ops::delay(100); !s)
        {
            return s;
        }
        if (!Fabric::present(n))
        {
            return missing;
        }
        // Existing mappings and the claim survive even a failed reprogram.
        return Fabric::activate(n);
    }

    Result<Line> irq(Node& n, Kind kind, u16 index, smp::CpuId cpu, interrupt::IrqHandler handler, void* data)
    {
        if (!Fabric::present(n))
        {
            return missing;
        }
        if (!handler || (kind != Kind::msix && index)
            || (kind != Kind::intx && kind != Kind::msi && kind != Kind::msix))
        {
            return Status::invalid_argument("invalid PCI interrupt request");
        }
        Vector* slot = nullptr;
        for (auto& v : irqs)
        {
            if (!v.node)
            {
                slot = &v;
            }
            if (v.node == &n && (v.kind != kind || v.index == index))
            {
                return Status::busy("PCI interrupt already allocated");
            }
        }
        if (!slot)
        {
            return Status::no_space("PCI interrupt slots full");
        }
        auto& v = *slot;
        v = {nullptr, kind, index, 0, 0, handler, data};
        interrupt::PlatformLine source{};
        if (kind == Kind::intx)
        {
            auto line = intx(n);
            if (!line)
            {
                return line.status();
            }
            source = line.value();
        }
        else
        {
            const auto a = n.device.address;
            const auto* host = boot::pci_hosts.find(a.segment, a.bus);
            if (!host)
            {
                return Status::unsupported("no PCI host");
            }
            auto cap = Fabric::capability(n, kind == Kind::msi ? 5 : 0x11);
            if (!cap)
            {
                return cap.status().code() == StatusCode::not_found ? Status::unsupported("no message capability")
                                                                    : cap.status();
            }
            v.cap = cap.value();
            for (usize i = 0; i < interrupt::max_irq_lines; ++i)
            {
                auto msg = Ops::message(*host, i);
                if (!msg)
                {
                    return msg.status();
                }
                if (Ops::bound(msg.value().line))
                {
                    continue;
                }
                source = {msg.value().line, interrupt::IrqTrigger::edge};
                v.node = &n;
                if (auto s = prepare(v, msg.value()); !s)
                {
                    v.node = nullptr;
                    if (!other(n))
                    {
                        if (auto undo = close_table(n); !undo)
                        {
                            return undo;
                        }
                    }
                    return s;
                }
                break;
            }
            if (!v.node)
            {
                return Status::no_space("no free PCI message");
            }
        }
        v.node = &n;
        v.line = source.line;
        auto status =
            Ops::bind(source, cpu, handler, data, kind == Kind::intx ? nullptr : &v.target, n.owner.generation);
        v.bound = status.ok();
        if (status && kind == Kind::msix)
        {
            status = update(n, v.cap, 0x40000000, 0x80000000);
        }
        if (status)
        {
            status = mask(v, false);
        }
        if (!status)
        {
            if (auto s = retire(v); !s)
            {
                return s;
            }
            return status;
        }
        return v.line;
    }

    Status route(Node& n, u16 index, smp::CpuId cpu)
    {
        auto* v = lookup(n, index);
        if (!v)
        {
            return Status::not_found("no PCI vector");
        }
        if (!Fabric::present(n))
        {
            return missing;
        }
        return Ops::route(v->line, cpu);
    }

    Status mask(Node& n, u16 index, bool masked)
    {
        auto* v = lookup(n, index);
        return v ? mask(*v, masked) : Status::not_found("no PCI vector");
    }

    Status free_irq(Node& n, u16 index)
    {
        auto* v = lookup(n, index);
        return v ? retire(*v) : Status::not_found("no PCI vector");
    }

    Status release(Node& n)
    {
        for (auto& v : irqs)
        {
            if (v.node == &n && Fabric::present(n))
            {
                if (auto s = mask(v, true); !s && Fabric::present(n))
                {
                    // Messages are transfers too, so this silences a vector that cannot be masked.
                    static_cast<void>(master(n, false));
                    return s;
                }
            }
        }
        if (Fabric::present(n))
        {
            if (auto s = master(n, false); !s && Fabric::present(n))
            {
                return s;
            }
            if (auto s = drain(n); !s && Fabric::present(n))
            {
                return s;
            }
        }
        for (auto& v : irqs)
        {
            if (v.node == &n)
            {
                if (auto s = retire(v); !s)
                {
                    return s;
                }
            }
        }
        if (auto s = close_table(n); !s)
        {
            return s;
        }
        for (auto& m : maps)
        {
            if (m.node == &n)
            {
                if (auto s = unmap(n, m.mapping); !s)
                {
                    return s;
                }
            }
        }
        for (auto& b : buffers)
        {
            if (b.node == &n)
            {
                if (auto s = free(n, b.value); !s)
                {
                    return s;
                }
            }
        }
        return Fabric::restore(n);
    }

    Status cleanup(const NativeModuleContext& owner)
    {
        for (usize i = 0; i < bus.count; ++i)
        {
            if (bus.nodes[i].owns(owner))
            {
                if (auto s = release(bus.nodes[i]); !s)
                {
                    return s;
                }
            }
        }
        return {};
    }
};
} // namespace ok::pci
