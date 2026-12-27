// Hosted router model. No interrupt controller or device executes.
#include "hosted_race.hpp"
#include "ok/audio/node.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/kernel_work.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;

void ok::smp::detail::rcu_checkpoint(const char*)
{
}

namespace
{
using namespace interrupt;
using Binding = DeviceIrq<DeviceWait::audio>;

template <class T>
concept HasRequestGate = requires(T& binding) { binding.request_gate(); };
static_assert(!HasRequestGate<Binding>);

struct Device
{
    unsigned calls{};
    bool nested{};
    Binding irq{*this, handle};

    static void handle(void* context, IrqLine)
    {
        auto& self = *static_cast<Device*>(context);
        ++self.calls;
        if (self.nested)
        {
            assert(unbind_device_irq(self.irq).code() == StatusCode::busy && self.irq.bound());
            // No completion from the other CPU for the entire retry budget.
            const smp::ScopedHostedCpu remote(1);
            const smp::ServingGate<smp::LockRank::audio>::Guard guard(audio::service_gate);
            assert(guard.status() && unbind_device_irq(self.irq).code() == StatusCode::busy);
            assert(self.irq.bound() && platform_irq_handlers_within(reinterpret_cast<uptr>(&self), sizeof(self)));
        }
    }
};

void shared_line()
{
    Device sound, other;
    assert(start_platform_irqs());
    assert(bind_device_irq(sound.irq, 5, IrqTrigger::level));
    assert(!bind_device_irq(sound.irq, 6, IrqTrigger::level));
    assert(bind_platform_irq(5, IrqTrigger::level, Device::handle, &other));
    assert(!unbind_platform_irq(5, Device::handle, &sound));
    assert(platform_irq_handlers_within(reinterpret_cast<uptr>(&sound), sizeof(sound)) == 1);
    assert(platform_irq_handlers_within(reinterpret_cast<uptr>(Device::handle), 1) == 2);
    sound.nested = true;
    ok_interrupt_top_half(5);
    assert(drain_platform_irqs() == 1 && sound.calls == 1 && other.calls == 1);
    smp::arm_bkl_checks();
    {
        const smp::ServingGate<smp::LockRank::audio>::Guard guard(audio::service_gate);
        assert(guard.status() && unbind_device_irq(sound.irq) && !sound.irq.bound());
    }
    assert(platform_irq_bound(5) && !platform_irq_handlers_within(reinterpret_cast<uptr>(&sound), sizeof(sound)));
    ok_interrupt_top_half(5);
    assert(drain_platform_irqs() == 1 && sound.calls == 1 && other.calls == 2);
    assert(unbind_platform_irq(5, Device::handle, &other) && !platform_irq_bound(5));
    assert(!test::lock_violations() && !test::lock_checks());
}
} // namespace

int main()
{
    static_assert(smp::lock_debug_enabled);
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    assert(!smp::lock_debug_max_depth(0));
    assert(!router.bound(3));
    assert(smp::lock_debug_max_depth(0) == 1 && !smp::lock_debug_depth(0));
    shared_line();
    std::puts("PASS hosted playback IRQ publication and teardown");
}
