// The loader may defer only the exiting module's managed handlers.
#include "ok/interrupt/irq_chip.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;
using namespace ok::interrupt;

namespace
{
ModelIrqChip chip;
IrqRouter router(chip);

void handle(void* context, IrqLine)
{
    ++*static_cast<unsigned*>(context);
}
} // namespace

int main()
{
    assert(chip.initialize());
    unsigned a{}, b{}, unmanaged{};
    const auto code = reinterpret_cast<uptr>(handle);
    const auto data = reinterpret_cast<uptr>(&a);
    assert(router.bind(10, IrqTrigger::level, handle, &a, 0, 0, nullptr, false, 7));
    assert(router.bind(10, IrqTrigger::level, handle, &b, 0, 0, nullptr, false, 8));
    assert(router.bind(11, IrqTrigger::level, handle, &unmanaged));
    assert(router.handlers_within(data, sizeof(a), 7) == 0);
    assert(router.handlers_within(data, sizeof(a), 8) == 1);
    assert(router.handlers_within(data, sizeof(a)) == 1);
    assert(router.handlers_within(code, 1, 7) == 2);
    assert(router.handlers_within(code, 1) == 3);
    assert(router.top_half(10));
    assert(router.unbind(10, handle, &a));
    assert(router.handlers_within(data, sizeof(a)) == 0);
    assert(router.drain() == 1 && !a && b == 1 && !unmanaged);
    assert(router.unbind(10, handle, &b));
    assert(router.unbind(11, handle, &unmanaged));

    assert(router.bind(16, IrqTrigger::edge, handle, &a, 0, 0, nullptr, true, 7));
    assert(!router.bind(16, IrqTrigger::edge, handle, &b));
    assert(router.top_half(16));
    assert(router.handlers_within(code, 1, 7) == 0);
    assert(router.handlers_within(code, 1) == 1);
    assert(router.unbind(16, handle, &a));
    assert(!router.drain() && !a);
    assert(!router.handlers_within(code, 1));
    std::puts("PCI_UNLOAD_PASS scope=model");
}
