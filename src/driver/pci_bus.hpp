#pragma once

#include "../boot/pci.hpp"
#include "ok/driver/pci.hpp"

namespace ok::pci
{
using Address = arch::PciFunction;
constexpr usize capacity = 256;
constexpr auto missing = Status{StatusCode::no_device, "PCI function removed"};

constexpr bool overlap(u64 a, u64 n, u64 b, u64 m)
{
    return n && m && (a < b ? b - a < n : a - b < m);
}

struct Resource
{
    PciBar bar{};
    u64 saved{};
    u32 attributes{};
    bool placed{};
};

struct Node
{
    PciDevice device{};
    std::array<Resource, 6> bars{};
    usize parent{};
    std::array<u32, 6> windows{};
    memory::KernelMapping table{};
    u32 buses{}, command{};
    u8 secondary{}, last{};
    bool assigned{}, bad{}, removed{}, reserved{};
    NativeModuleContext owner{};

    bool bridge() const
    {
        return device.header == 1;
    }

    bool owns(const NativeModuleContext& c) const
    {
        return c.generation && owner.generation == c.generation && owner.slot == c.slot;
    }
};

struct Pin
{
    Address root{};
    u8 pin{}, line{};
};

template <class Config>
class Bus
{
public:
    std::array<Node, capacity> nodes{};
    usize count{};

    Node* find(Address a)
    {
        for (usize i = 0; i < count; ++i)
        {
            if (nodes[i].device.address == a)
            {
                return &nodes[i];
            }
        }
        return nullptr;
    }

    static bool present(Node& n)
    {
        const auto& d = n.device;
        if (!n.removed && Config::read(d.address, 0) != (u32{d.device} << 16 | d.vendor))
        {
            n.removed = true;
        }
        return !n.removed;
    }

    static Status command(Node& n, u32 value)
    {
        if (!present(n))
        {
            return missing;
        }
        const auto a = n.device.address;
        Config::write(a, 4, value & 0xffff);
        const u32 read = Config::read(a, 4);
        if (read == ~0u)
        {
            return missing;
        }
        // The handler of an interrupt that is already pending may set the line's disable bit again.
        const u32 checked = value & 0x400 ? 0x407 : 0x7;
        return ((value ^ read) & checked) ? Status::io_error("PCI command rejected") : Status{};
    }

    static Result<u16> capability(Node& n, u16 id, bool extended = false)
    {
        if (!present(n))
        {
            return missing;
        }
        const auto a = n.device.address;
        u32 off = 0x100;
        if (!extended)
        {
            const auto status = Config::read(a, 4);
            if (status == ~0u)
            {
                return missing;
            }
            off = (status & 0x100000) ? Config::read(a, 0x34) & 255 : 0;
        }
        for (unsigned steps = 0; off && steps < (extended ? 960u : 48u); ++steps)
        {
            if ((off & 3) || off < (extended ? 0x100u : 0x40u) || off > (extended ? 0xffcu : 0xfcu))
            {
                return Status::invalid_argument("invalid PCI capability pointer");
            }
            const auto header = Config::read(a, static_cast<u16>(off));
            if (header == ~0u || !header)
            {
                if (!present(n))
                {
                    return missing;
                }
                off = 0;
                break;
            }
            if ((header & (extended ? 65535u : 255u)) == id)
            {
                return static_cast<u16>(off);
            }
            off = extended ? header >> 20 : (header >> 8) & 255;
        }
        if (off)
        {
            return Status::invalid_argument("cyclic PCI capabilities");
        }
        return Status::not_found("PCI capability absent");
    }

    Result<Pin> pin(Node& n)
    {
        if (!present(n))
        {
            return missing;
        }
        auto a = n.device.address;
        const auto word = Config::read(a, 0x3c);
        if (word == ~0u)
        {
            return missing;
        }
        u8 pin = static_cast<u8>(word >> 8);
        if (!pin || pin > 4)
        {
            return Status::not_found("no INTx pin");
        }
        for (usize at = n.parent; at != capacity; at = nodes[at].parent)
        {
            pin = static_cast<u8>(1 + (pin - 1 + a.slot) % 4);
            a = nodes[at].device.address;
        }
        return Pin{a, pin, static_cast<u8>(word)};
    }

    Status scan(const boot::PciHost& host)
    {
        const usize first = count;

        // A frame per bus keeps malformed or deep trees off the kernel stack.
        struct Frame
        {
            usize parent{}, next{}, end{};
            u8 bus{}, limit{}, high{};
        };

        std::array<Frame, 256> stack{};
        usize depth = 0;
        std::array<bool, 256> visited{};
        unsigned root = host.first_bus;
        stack[0] = {capacity, count, 0, host.first_bus, host.last_bus, host.first_bus};
        for (;;)
        {
            auto& frame = stack[depth];
            if (!frame.end)
            {
                if (visited[frame.bus])
                {
                    return Status::invalid_argument("overlapping PCI bus routing");
                }
                visited[frame.bus] = true;
                if (auto s = probe_bus(host.segment, frame.bus, frame.parent); !s)
                {
                    return s;
                }
                frame.end = count;
                // Reserve all valid sibling ranges before assigning a new one.
                for (usize i = frame.next; i < count; ++i)
                {
                    auto& n = nodes[i];
                    if (!n.bridge())
                    {
                        continue;
                    }
                    const u8 low = static_cast<u8>(n.buses >> 8), high = static_cast<u8>(n.buses >> 16);
                    if (static_cast<u8>(n.buses) != frame.bus || low <= frame.bus || high < low || high > frame.limit)
                    {
                        continue;
                    }
                    bool clash = visited[low];
                    for (usize j = frame.next; j < i; ++j)
                    {
                        if (nodes[j].secondary && nodes[j].secondary <= high && nodes[j].last >= low)
                        {
                            clash = true;
                        }
                    }
                    if (!clash)
                    {
                        n.secondary = low;
                        n.last = high;
                    }
                }
                // A duplicate secondary must stop answering before either
                // sibling is scanned.
                for (usize i = frame.next; i < count; ++i)
                {
                    const auto& n = nodes[i];
                    if (n.bridge() && !n.secondary && (n.buses & 0xffff00))
                    {
                        Config::write(n.device.address, 0x18, n.buses & 0xff000000);
                    }
                }
            }
            if (frame.next == frame.end)
            {
                if (!depth)
                {
                    // Additional root buses need not have a type-1 parent.
                    do
                    {
                        ++root;
                    } while (root <= host.last_bus && visited[root]);
                    if (root > host.last_bus)
                    {
                        break;
                    }
                    const auto id = static_cast<u8>(root);
                    frame = {capacity, count, 0, id, host.last_bus, id};
                    continue;
                }
                auto& bridge = nodes[frame.parent];
                if (bridge.assigned)
                {
                    bridge.last = frame.high;
                    if (auto s = number(bridge); !s)
                    {
                        return s;
                    }
                }
                auto& up = stack[--depth];
                if (up.high < bridge.last)
                {
                    up.high = bridge.last;
                }
                continue;
            }
            const auto index = frame.next++;
            auto& n = nodes[index];
            if (!n.bridge())
            {
                continue;
            }
            if (!n.secondary)
            {
                unsigned start = frame.bus + 1, limit = frame.limit;
                for (usize i = first; i < frame.end; ++i)
                {
                    const auto& sibling = nodes[i];
                    if (sibling.parent != frame.parent || !sibling.secondary)
                    {
                        continue;
                    }
                    if (start >= sibling.secondary && start <= sibling.last)
                    {
                        start = unsigned(sibling.last) + 1;
                        i = first - 1;
                    }
                }
                if (start > limit)
                {
                    return Status::no_space("no PCI bus number");
                }
                for (usize i = first; i < frame.end; ++i)
                {
                    const auto& sibling = nodes[i];
                    if (sibling.parent == frame.parent && sibling.secondary > start && sibling.secondary <= limit)
                    {
                        limit = sibling.secondary - 1;
                    }
                }
                n.secondary = static_cast<u8>(start);
                n.last = static_cast<u8>(limit);
                n.assigned = true;
                if (auto s = number(n); !s)
                {
                    return s;
                }
            }
            stack[++depth] = {index, count, 0, n.secondary, n.last, n.secondary};
        }
        return place(host, first);
    }

    Status shutdown()
    {
        for (usize i = 0; i < count; ++i)
        {
            if (nodes[i].owner.generation)
            {
                return Status::busy("PCI function still owned");
            }
        }
        // Children still need their parent's active bus numbers during rollback.
        for (usize i = count; i; --i)
        {
            auto& n = nodes[i - 1];
            if (!n.bridge() || !n.reserved)
            {
                continue;
            }
            const auto a = n.device.address;
            if (present(n))
            {
                if (auto s = command(n, n.command & ~7u); !s && present(n))
                {
                    return s;
                }
                for (unsigned j = 0; j < n.windows.size() && present(n); ++j)
                {
                    Config::write(a, 0x1c + 4 * j, n.windows[j]);
                }
                if (present(n))
                {
                    Config::write(a, 0x18, n.buses);
                    if (auto s = command(n, n.command); !s && present(n))
                    {
                        return s;
                    }
                }
            }
            Config::release(a);
            n.reserved = false;
        }
        return {};
    }

    static Status claim(Node& n, const NativeModuleContext& owner)
    {
        if (!present(n))
        {
            return missing;
        }
        if (!owner.generation || n.bridge() || n.bad)
        {
            return Status::denied("PCI function unavailable");
        }
        if (n.owner.generation)
        {
            return Status::busy("PCI function already claimed");
        }
        if (auto status = Config::reserve(n.device.address); !status)
        {
            return status;
        }
        n.owner = owner;
        if (auto s = activate(n); !s)
        {
            if (auto undo = restore(n); !undo)
            {
                return undo;
            }
            return s;
        }
        return {};
    }

    static Status activate(Node& n)
    {
        u32 enable = (n.command & ~7u) | 0x400;
        if (auto s = command(n, enable); !s)
        {
            return s;
        }
        // The firmware may have left a message source enabled.
        for (const u16 id : {u16{5}, u16{0x11}})
        {
            auto cap = capability(n, id);
            if (!cap)
            {
                if (cap.status().code() != StatusCode::not_found)
                {
                    return cap.status();
                }
                continue;
            }
            const u32 bit = id == 5 ? 0x10000 : 0x80000000;
            const auto a = n.device.address;
            const auto word = Config::read(a, cap.value());
            if (word == ~0u)
            {
                return missing;
            }
            if (word & bit)
            {
                Config::write(a, cap.value(), word & ~bit);
                if (Config::read(a, cap.value()) & bit)
                {
                    return Status::io_error("cannot disable firmware MSI");
                }
            }
        }
        for (usize i = 0; i < n.bars.size(); ++i)
        {
            const auto& resource = n.bars[i];
            if (!resource.placed)
            {
                continue;
            }
            if (!program(n, i, resource.bar.bus))
            {
                return Status::io_error("PCI BAR did not latch");
            }
            enable |= resource.bar.io ? 1 : 2;
        }
        return command(n, enable);
    }

    static Status restore(Node& n)
    {
        if (present(n))
        {
            if (auto s = command(n, (n.command & ~7u) | 0x400); !s)
            {
                return s;
            }
            for (usize i = 0; i < n.bars.size(); ++i)
            {
                const auto& r = n.bars[i];
                if (r.placed && !program(n, i, r.saved))
                {
                    return Status::io_error("PCI BAR rollback failed");
                }
            }
            if (auto s = command(n, n.command & ~4u); !s)
            {
                return s;
            }
        }
        Config::release(n.device.address);
        n.owner = {};
        return {};
    }

    template <arch::Architecture A = arch::configured_architecture()>
    bool protects(u64 physical, usize size) const
    {
        if (!size || size - 1 > ~u64{0} - physical)
        {
            return false;
        }
        const u64 base = physical & ~u64{4095}, end = (physical + size - 1) | 4095;
        if (end - base == ~u64{0})
        {
            return true;
        }
        const u64 length = end - base + 1;
        if constexpr (A == arch::Architecture::loongarch64)
        {
            // Rescue input relocates its BARs after the inventory is built.
            if (overlap(base, length, 0x40000000, 32 * 0x10000))
            {
                return true;
            }
        }
        for (usize i = 0; i < boot::pci_hosts.count; ++i)
        {
            const auto& h = boot::pci_hosts.hosts[i];
            if (h.ecam && overlap(base, length, h.ecam, h.config_size()))
            {
                return true;
            }
            for (usize j = 0; j < h.count; ++j)
            {
                const auto& r = h.ranges[j];
                if (!r.io && overlap(base, length, r.physical, r.size))
                {
                    return true;
                }
            }
        }
        return reserved(base, length);
    }

    bool reserved(u64 physical, u64 length) const
    {
        for (usize i = 0; i < count; ++i)
        {
            for (const auto& r : nodes[i].bars)
            {
                if (!r.bar.io
                    && (overlap(physical, length, r.bar.physical, r.bar.size)
                        || (r.saved && overlap(physical, length, r.saved, r.bar.size))))
                {
                    return true;
                }
            }
        }
        return false;
    }

private:
    static Status number(Node& n)
    {
        const auto a = n.device.address;
        const u32 value = (n.buses & 0xff000000) | u32{n.last} << 16 | u32{n.secondary} << 8 | a.bus;
        Config::write(a, 0x18, value);
        return Config::read(a, 0x18) == value ? Status{} : Status::io_error("bridge numbering failed");
    }

    Status probe_bus(u16 segment, u8 bus, usize parent)
    {
        for (u8 slot = 0; slot < 32; ++slot)
        {
            for (u8 fn = 0; fn < 8; ++fn)
            {
                const Address a{slot, fn, bus, segment};
                const u32 id = Config::read(a, 0);
                if ((id & 65535) == 65535 || !(id & 65535))
                {
                    if (!fn)
                    {
                        break;
                    }
                    continue;
                }
                const auto type = Config::read(a, 0xc);
                const auto code = Config::read(a, 8);
                const auto cmd = Config::read(a, 4);
                if (type == ~0u || cmd == ~0u || code == ~0u)
                {
                    continue;
                }
                if (count == capacity)
                {
                    return Status::overflow("PCI function inventory full");
                }
                auto& n = nodes[count++];
                n.device = {
                    a,
                    static_cast<u16>(id),
                    static_cast<u16>(id >> 16),
                    code >> 8,
                    static_cast<u8>(code),
                    static_cast<u8>((type >> 16) & 127)
                };
                n.parent = parent;
                n.command = cmd & 65535;
                if (n.bridge())
                {
                    n.buses = Config::read(a, 0x18);
                    for (unsigned j = 0; j < 6; ++j)
                    {
                        n.windows[j] = Config::read(a, 0x1c + 4 * j);
                    }
                    n.windows[0] &= 65535; // Secondary status is write-one-to-clear.
                    if (auto s = command(n, n.command & ~7u); !s)
                    {
                        return s;
                    }
                    if (auto s = Config::reserve(a); !s)
                    {
                        return s;
                    }
                    n.reserved = true;
                }
                else if (n.device.header || (code >> 24) == 6)
                {
                    n.bad = true; // Never size the host bridge or ISA bridge as endpoints.
                }
                else
                {
                    if (auto s = command(n, n.command & ~7u); !s)
                    {
                        n.bad = true;
                    }
                    else
                    {
                        probe_bars(n);
                        if (auto s = command(n, n.command & ~(n.bad ? 7u : 4u)); !s)
                        {
                            n.bad = true;
                        }
                    }
                }
                if (!fn && !(type & 0x800000))
                {
                    break;
                }
            }
        }
        return {};
    }

    static void probe_bars(Node& n)
    {
        const auto a = n.device.address;
        for (usize i = 0; i < 6; ++i)
        {
            const u16 off = static_cast<u16>(0x10 + 4 * i);
            const u32 low = Config::read(a, off);
            const bool io = low & 1, wide = !io && (low & 6) == 4;
            if (low == ~0u || (!io && (low & 2)) || (wide && i == 5))
            {
                n.bad = true;
                return;
            }
            const u32 high = wide ? Config::read(a, off + 4) : 0;
            const u32 flags = io ? 3 : 15;
            Config::write(a, off, ~0u);
            if (wide)
            {
                Config::write(a, off + 4, ~0u);
            }
            const u32 mask = Config::read(a, off);
            const u32 upper = wide ? Config::read(a, off + 4) : ~0u;
            if (wide)
            {
                Config::write(a, off + 4, high);
            }
            Config::write(a, off, low);
            if (!present(n) || Config::read(a, off) != low || (wide && Config::read(a, off + 4) != high))
            {
                n.bad = true;
                return;
            }
            if (!mask && !low)
            {
                continue;
            }
            const u64 bits = (u64{upper} << 32) | (mask & ~flags);
            const u64 size = ~bits + 1;
            if (!size || (size & (size - 1)) || ((mask ^ low) & flags) || (!wide && !(mask & ~flags)))
            {
                n.bad = true;
                return;
            }
            auto& r = n.bars[i];
            r.attributes = low & flags;
            r.saved = (u64{high} << 32) | (low & ~flags);
            r.bar = {0, 0, size, io, wide, !io && bool(low & 8)};
            if (wide)
            {
                ++i;
            }
        }
    }

    static bool program(Node& n, usize i, u64 bus)
    {
        if (!present(n))
        {
            return false;
        }
        const auto a = n.device.address;
        const auto& r = n.bars[i];
        const u16 off = static_cast<u16>(0x10 + i * 4);
        const u32 low = static_cast<u32>(bus) | r.attributes;
        if (r.bar.wide)
        {
            Config::write(a, off + 4, static_cast<u32>(bus >> 32));
        }
        Config::write(a, off, low);
        return Config::read(a, off) == low && (!r.bar.wide || Config::read(a, off + 4) == bus >> 32);
    }

    struct Span
    {
        u64 low{~u64{0}}, high{};

        void include(u64 at, u64 size, u64 granule)
        {
            const auto start = at & ~(granule - 1), end = (at + size - 1) | (granule - 1);
            if (low > start)
            {
                low = start;
            }
            if (high < end)
            {
                high = end;
            }
        }

        bool valid() const
        {
            return low <= high;
        }
    };

    static unsigned kind(const PciBar& b)
    {
        return b.io ? 0 : b.prefetch ? 2 : 1;
    }

    bool below(usize child, usize bridge) const
    {
        for (usize at = nodes[child].parent; at != capacity; at = nodes[at].parent)
        {
            if (at == bridge)
            {
                return true;
            }
        }
        return false;
    }

    Span span(usize bridge, unsigned space) const
    {
        Span out;
        for (usize i = bridge + 1; i < count; ++i)
        {
            if (below(i, bridge))
            {
                for (const auto& r : nodes[i].bars)
                {
                    if (r.placed && kind(r.bar) == space)
                    {
                        out.include(r.bar.bus, r.bar.size, space ? 0x100000 : 4096);
                    }
                }
            }
        }
        return out;
    }

    // A forwarding aperture also owns the gaps between its BARs.
    bool fits(usize index, const PciBar& b, u64 at, u64& next) const
    {
        const auto granule = b.io ? 4096u : 0x100000u;
        next = 0;
        for (usize i = 0; i < count; ++i)
        {
            for (const auto& other : nodes[i].bars)
            {
                if (!other.placed || other.bar.io != b.io)
                {
                    continue;
                }
                if (overlap(at, b.size, other.bar.bus, other.bar.size))
                {
                    next = other.bar.bus + other.bar.size;
                    return false;
                }
            }
            if (!nodes[i].bridge())
            {
                continue;
            }
            const bool child = below(index, i);
            for (unsigned k = b.io ? 0 : 1; k <= (b.io ? 0u : 2u); ++k)
            {
                auto window = span(i, k);
                if (child && kind(b) == k)
                {
                    window.include(at, b.size, granule);
                    for (usize j = 0; j < count; ++j)
                    {
                        if (below(j, i))
                        {
                            continue;
                        }
                        for (const auto& r : nodes[j].bars)
                        {
                            if (r.placed && r.bar.io == b.io && r.bar.bus <= window.high
                                && r.bar.bus + r.bar.size - 1 >= window.low)
                            {
                                next = ((r.bar.bus + r.bar.size - 1) | (granule - 1)) + 1;
                                return false;
                            }
                        }
                    }
                }
                else if (window.valid() && at <= window.high && at + b.size - 1 >= window.low)
                {
                    next = window.high + 1;
                    return false;
                }
            }
        }
        return true;
    }

    bool assign(usize index, Resource& r, const boot::PciRange& range, bool firmware)
    {
        auto& b = r.bar;
        if (b.io != range.io || (firmware && (!r.saved || (r.saved & (b.size - 1)))))
        {
            return false;
        }
        bool high = b.wide && sizeof(uptr) == 8;
        for (usize p = nodes[index].parent; p != capacity; p = nodes[p].parent)
        {
            // Only the prefetchable aperture has upper address registers.
            high &= b.prefetch && (nodes[p].windows[2] & 0x10001) == 0x10001;
        }
        if (range.wide && !high)
        {
            return false;
        }
        u64 start = firmware ? r.saved : range.bus;
        while (start <= ~u64{0} - (b.size - 1))
        {
            const u64 at = (start + b.size - 1) & ~(b.size - 1);
            if (!range.contains(at, b.size) || (!high && at + b.size - 1 > 0xffffffffu))
            {
                break;
            }
            const auto physical = range.physical + (at - range.bus);
            if (sizeof(uptr) == 4 && physical + b.size - 1 > 0xffffffffu)
            {
                break;
            }
            u64 next = 0;
            bool config = false;
            for (usize j = 0; !b.io && j < boot::pci_hosts.count; ++j)
            {
                const auto& host = boot::pci_hosts.hosts[j];
                if (host.ecam && overlap(physical, b.size, host.ecam, host.config_size()))
                {
                    next = at + (host.ecam + host.config_size() - physical);
                    config = true;
                    break;
                }
            }
            if (!config && fits(index, b, at, next))
            {
                b.bus = at;
                b.physical = physical;
                r.placed = true;
                return true;
            }
            if (firmware || next <= at)
            {
                break;
            }
            start = next;
        }
        return false;
    }

    Status place(const boot::PciHost& host, usize first)
    {
        // Reserve firmware assignments before filling any holes.
        for (unsigned pass = 0; pass < 3; ++pass)
        {
            for (usize i = first; i < count; ++i)
            {
                auto& n = nodes[i];
                if (n.bad)
                {
                    continue;
                }
                for (auto& r : n.bars)
                {
                    if (!r.bar.size || r.placed)
                    {
                        continue;
                    }
                    for (usize j = 0; j < host.count; ++j)
                    {
                        const auto& range = host.ranges[j];
                        if (pass && range.wide != (pass == 1))
                        {
                            continue;
                        }
                        if (assign(i, r, range, !pass))
                        {
                            break;
                        }
                    }
                    if (pass == 2 && !r.placed && !r.bar.io)
                    {
                        n.bad = true;
                    }
                }
            }
        }
        for (usize i = count; i > first; --i)
        {
            auto& n = nodes[i - 1];
            if (n.bridge())
            {
                if (auto s = forward(i - 1); !s)
                {
                    return s;
                }
                continue;
            }
            for (const auto& r : n.bars)
            {
                if (r.bar.size && (!r.placed || r.bar.bus != r.saved))
                {
                    n.command &= ~(r.bar.io ? 1u : 2u);
                    if (auto s = command(n, n.command & ~4u); !s)
                    {
                        n.bad = true;
                    }
                }
            }
        }
        return {};
    }

    Status forward(usize i)
    {
        auto& n = nodes[i];
        const auto a = n.device.address;
        auto io = span(i, 0), mem = span(i, 1), pre = span(i, 2);
        const auto pair = [](Span s) -> u32
        { return static_cast<u32>(((s.low >> 16) & 0xfff0) | (s.high & 0xfff00000)); };
        const auto io_type = Config::read(a, 0x1c) & 0x101;
        const auto pre_type = Config::read(a, 0x24) & 0x10001;
        Config::write(a, 0x1c, static_cast<u32>(((io.low >> 8) & 0xf0) | (io.high & 0xf000)) | io_type);
        Config::write(a, 0x30, static_cast<u32>((io.low >> 16) & 65535) | (io.high & 0xffff0000u));
        Config::write(a, 0x20, pair(mem));
        Config::write(a, 0x28, static_cast<u32>(pre.low >> 32));
        Config::write(a, 0x2c, static_cast<u32>(pre.high >> 32));
        Config::write(a, 0x24, pair(pre) | pre_type);
        if ((io.valid() && ((Config::read(a, 0x1c) & 0xf0f0) != (((io.low >> 8) & 0xf0) | (io.high & 0xf000))))
            || (mem.valid() && Config::read(a, 0x20) != pair(mem))
            || (pre.valid()
                && ((Config::read(a, 0x24) & 0xfff0fff0) != pair(pre) || Config::read(a, 0x28) != pre.low >> 32
                    || Config::read(a, 0x2c) != pre.high >> 32)))
        {
            return Status::io_error("PCI bridge window rejected");
        }
        return command(n, (n.command & ~7u) | 4 | (io.valid() ? 1 : 0) | (mem.valid() || pre.valid() ? 2 : 0));
    }
};
} // namespace ok::pci
