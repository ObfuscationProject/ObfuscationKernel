#include "driver/pci_bus.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;
using namespace ok::pci;

namespace
{
struct Registers
{
    static inline u32 words[4][16]{};
    static inline unsigned writes{}, releases{};
    static inline bool gone{};

    static u32 read(Address a, u16 offset)
    {
        return gone && a.slot == 3 ? ~0u : words[a.slot][offset / 4];
    }

    static void write(Address a, u16 offset, u32 value)
    {
        assert(!gone || a.slot != 3);
        assert(a.slot != 1 || releases == 2);
        ++writes;
        words[a.slot][offset / 4] = value;
        if (a.slot == 3 && offset == 4)
        {
            gone = true;
        }
    }

    static void release(Address a)
    {
        assert(a.slot == 3 - releases);
        ++releases;
    }
};

Bus<Registers> bus;
} // namespace

int main()
{
    bus.count = 4;
    for (u8 i = 1; i <= 3; ++i)
    {
        auto& n = bus.nodes[i];
        n.device = {{i, 0, static_cast<u8>(i - 1)}, 0x1234, 0xabcd, 0x060400, 0, 1};
        Registers::words[i][0] = 0xabcd1234;
        n.reserved = true;
        n.command = 2;
        n.windows[1] = 0x80708000;
        n.buses = 0x030100;
    }
    bus.nodes[0].owner = {1, 7};
    assert(bus.shutdown().code() == StatusCode::busy);
    assert(!Registers::writes && !Registers::releases);
    bus.nodes[0].owner = {};
    assert(bus.shutdown());
    assert(Registers::gone && Registers::releases == 3);
    for (u8 i = 1; i <= 3; ++i)
    {
        assert(!bus.nodes[i].reserved);
        if (i != 3)
        {
            assert(Registers::words[i][1] == 2);
            assert(Registers::words[i][6] == 0x030100);
            assert(Registers::words[i][8] == 0x80708000);
        }
    }
    const auto writes = Registers::writes;
    assert(bus.shutdown() && Registers::writes == writes && Registers::releases == 3);
    std::puts("PCI_SHUTDOWN_PASS scope=model");
}
