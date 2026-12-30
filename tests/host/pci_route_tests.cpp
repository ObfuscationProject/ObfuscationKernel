#include "driver/pci_bus.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;
using namespace ok::interrupt;

namespace
{
struct Chip
{
    const void* destination{};
    ModelIrqChip model{};

    Status initialize()
    {
        return model.initialize();
    }

    Status configure(IrqLine line, IrqTrigger trigger)
    {
        return model.configure(line, trigger);
    }

    Status mask(IrqLine line)
    {
        return model.mask(line);
    }

    Status unmask(IrqLine line)
    {
        return model.unmask(line);
    }

    Status acknowledge(IrqLine line)
    {
        return model.acknowledge(line);
    }

    Status end_of_interrupt(IrqLine line)
    {
        return model.end_of_interrupt(line);
    }

    usize line_count() const
    {
        return model.line_count();
    }

    auto name() const
    {
        return model.name();
    }

    Status route(IrqLine line, smp::CpuId cpu, const void* message = nullptr)
    {
        if (!message)
        {
            return Status::denied("message line has no destination");
        }
        destination = message;
        return model.route(line, cpu);
    }
};

Chip chip;
IrqRouter router(chip);
pci::Bus<Chip> inventory;

void handle(void*, IrqLine)
{
}
} // namespace

int main()
{
    assert(chip.initialize());
    unsigned first{}, second{};
    assert(router.bind(16, IrqTrigger::edge, handle, nullptr, 0, 0, &first, true, 7));
    assert(chip.destination == &first);
    assert(!router.unbind(16, handle, nullptr));
    assert(router.unbind(16, handle, nullptr, &first));
    assert(!router.bind(16, IrqTrigger::edge, handle, nullptr));
    assert(router.bind(16, IrqTrigger::edge, handle, nullptr, 1, 0, &second, true, 8));
    assert(chip.destination == &second);
    chip.destination = nullptr;
    assert(router.retarget_away(1, [](IrqLine) { return smp::CpuId{0}; }) == 1);
    assert(chip.destination == &second);
    chip.destination = nullptr;
    assert(router.retarget(16, 1) && chip.destination == &second);
    assert(router.unbind(16, handle, nullptr, &second));
    using enum arch::Architecture;
    assert(inventory.protects<loongarch64>(0x3fffffff, 2));
    assert(inventory.protects<loongarch64>(0x401f8000, 4));
    assert(!inventory.protects<loongarch64>(0x40200000, 1));
    assert(!inventory.protects<x86_64>(0x401f8000, 4));
    std::puts("PCI_ROUTE_PASS scope=model");
}
