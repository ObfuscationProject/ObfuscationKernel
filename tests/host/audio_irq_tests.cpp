// Hosted router model. No interrupt controller or device executes.
#include "ok/interrupt/platform.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;

void ok::smp::detail::rcu_checkpoint(const char*)
{
}

int main()
{
    static_assert(smp::lock_debug_enabled);
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    assert(!smp::lock_debug_max_depth(0));
    assert(!router.bound(3));
    assert(smp::lock_debug_max_depth(0) == 1 && !smp::lock_debug_depth(0));
    std::puts("PASS hosted playback IRQ publication and teardown");
}
