#include "driver/pci_bus.hpp"
#include "interrupt/pci_irq.hpp"
#include "ok/arch/pci_window.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;
using enum arch::Architecture;
using interrupt::controller_message;

namespace
{
struct NoHardware
{
};

pci::Bus<NoHardware> inventory;

void messages()
{
    auto lapic = controller_message<x86_64>(31, true);
    assert(lapic && lapic.value().address == 0xfee00000 && lapic.value().line == 63 && lapic.value().data == 95);
    assert(!controller_message<i386>(0, false) && !controller_message<i386>(32, true));
    assert(controller_message<i386>(0, true).value().data == 64);

    constexpr u64 frame = 0x8020000;
    constexpr u32 typer = 80u << 16 | 64;
    auto spi = controller_message<aarch64>(63, false, frame, typer);
    assert(spi && spi.value().address == frame + 64 && spi.value().line == 143 && spi.value().data == 143);
    assert(controller_message<arm32>(0, false, frame, typer).value().line == 80);
    assert(!controller_message<arm32>(64, false, frame, typer));
    assert(!controller_message<aarch64>(0, false, 0, typer));
    assert(!controller_message<aarch64>(0, false, frame, 0x100001));

    auto eio = controller_message<loongarch64>(191);
    assert(eio && eio.value().address == 0x2ff00000 && eio.value().line == 255 && eio.value().data == 255);
    assert(!controller_message<loongarch64>(192));
    assert(!controller_message<rv32>(0) && !controller_message<rv64>(0));
    assert(!controller_message<mips>(0) && !controller_message<mips64>(0) && !controller_message<ppc>(0));
}

void aperture()
{
    static_assert(arch::pci_driver_window<arm32>().base == arch::pci_driver_window<aarch64>().base);
    static_assert(arch::pci_driver_window<rv32>().size && arch::pci_driver_window<rv64>().size);
    auto& host = boot::pci_hosts.hosts[0];
    boot::pci_hosts.count = 1;
    host.first_bus = 3;
    host.last_bus = 7;
    host.ecam = 0x400300000;
    assert(host.register_address(3, 0, 0, 0) == 0x400300000);
    assert(host.register_address(7, 31, 7, 4092) == 0x4007ffffc);
    assert(host.register_address(4, 1, 2, 256) == 0x40040a100);
    assert(inventory.protects(0x4007fffff, 1) && !inventory.protects(0x400800000, 1));
    host.ranges[0] = {0x80000000, 0x100000000, 0x1000000, true};
    host.count = 1;
    assert(inventory.protects(0xffffffff, 2) && !inventory.protects(0xffffffff, 1));
    auto& bar = inventory.nodes[0].bars[1];
    inventory.count = 1;
    bar.bar.physical = 0x100800;
    bar.bar.size = 128;
    assert(inventory.protects(0x100010, 4) && !inventory.protects(0x101000, 4));
}
} // namespace

int main()
{
    messages();
    aperture();
    std::puts("PCI_PLATFORM_PASS scope=model");
}
