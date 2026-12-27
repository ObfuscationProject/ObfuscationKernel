// Exercise the real classifier. Stop at the first raw diagnostic byte,
// before privileged I/O, with CPU identity deliberately unavailable.
#include "../../src/arch/x86_64/execution.cpp"

#include <cassert>
#include <csetjmp>
#include <cstdio>

using namespace ok;

static std::jmp_buf fault;
static bool resumed;

extern "C" void ok_platform_console_write_char(char)
{
    std::longjmp(fault, 1);
}

u32 arch::detail::NativeInstructions<arch::Architecture::x86_64>::cpu_index() noexcept
{
    assert(false);
}

void smp::detail::rcu_resume(const char*)
{
    resumed = true;
}

void interrupt::record_timer_latency(TimerWake, u64, u64)
{
    assert(false);
}

bool interrupt::platform_irqs_started()
{
    assert(false);
}

extern "C" void ok_interrupt_top_half(interrupt::IrqLine)
{
    assert(false);
}

extern "C" void ok_interrupt_tick()
{
    assert(false);
}

extern "C" void ok_interrupt_wake()
{
    assert(false);
}

void check_fault(uptr vector)
{
    arch::execution::SavedTrap saved{};
    saved.cs = 8;
    saved.vector = vector;
    if (!setjmp(fault))
    {
        arch::execution::ok_x86_execution_kernel_trap(&saved);
        assert(false);
    }
    assert(!resumed);
}

int main()
{
    for (uptr vector = 0; vector < 32; ++vector)
    {
        check_fault(vector);
    }
    check_fault(512);
    arch::execution::SavedTrap saved{};
    saved.vector = 255;
    arch::execution::ok_x86_execution_kernel_trap(&saved);
    assert(resumed);
    std::puts("x86 kernel vector classification: pass");
    return 0;
}
