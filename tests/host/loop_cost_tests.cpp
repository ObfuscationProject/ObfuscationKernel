// Real step, scheduler and Linux dispatch with synthetic entries and a stepped clock.
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/sched/kernel_task_loop.hpp"

namespace ok::arch
{
Result<time::RealtimeSample> realtime_sample()
{
    return Status::not_initialized();
}
} // namespace ok::arch

namespace
{
Kernel kernel;
constexpr u64 quantum = 250'000;
u64 cost = quantum;
usize calls{};
u64 number{228}; // x86_64 clock_gettime
void (*post)(){};

void trap(hw::AddressSpace&, hw::UserFrame& f, const hw::KernelEntryStackView&)
{
    CHECK(!smp::kernel_lock.owned_by_current_cpu());
    CHECK(native::runtime_step_active[0] && native::entry_stacks.active_on(0));
    CHECK(kernel.scheduler().cpu_slot(0).occupied());
    mock::now += cost;
    if (mock::entry_trap.kind == hw::TrapKind::syscall)
    {
        CHECK(++calls <= 128);
        f.pc = site + 2;
        f.registers[14] = number;
        f.registers[9] = number == 35 ? info_address : 1;
        f.registers[10] = number == 35 ? 0 : info_address;
    }
    if (post)
    {
        post();
    }
}

void pass()
{
    smp::bkl_lock();
    static_cast<void>(native::step_from_kernel_loop(kernel));
    CHECK(smp::kernel_lock.owned_by_current_cpu());
    smp::bkl_unlock();
    CHECK(native::runtime_status() && !native::any_step_active() && !native::entry_stacks.active_on(0));
    CHECK(!kernel.scheduler().cpu_slot(0).occupied());
}

void measure(const char* name, usize count)
{
    auto& s = kernel.scheduler();
    const auto dispatches = s.cpu_slot(0).dispatches;
    const auto entries = mock::entries;
    const auto clocks = mock::clock_reads;
    const auto outputs = mock::outputs;
    usize passes = 0;
    do
    {
        pass();
        CHECK(++passes <= 32);
    } while (mock::entries - entries < count);
    CHECK(mock::entries - entries == count);
    std::printf(
        "%s entries=%zu passes=%zu picks=%llu clocks=%zu outputs=%zu\n",
        name,
        count,
        passes,
        static_cast<unsigned long long>(s.cpu_slot(0).dispatches - dispatches),
        mock::clock_reads - clocks,
        mock::outputs - outputs
    );
    std::fflush(stdout);
}

void costs()
{
    auto& s = kernel.scheduler();
    measure("idle", 0);
    CHECK(s.cpu_idle(0));
    auto pid = create(kernel);
    auto& t = s.find(pid)->leader();
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto outputs = mock::outputs;
    measure("clock", 8);
    CHECK(mock::outputs == outputs + 8 && !t.syscall_pending && t.native_frame.registers[14] == 0);
    CHECK(s.process_cpu_ns(*s.find(pid)) == 8 * quantum);
    mock::entry_trap = {hw::TrapKind::timer};
    measure("tick", 1);
    number = 35; // nanosleep
    const u64 request[2]{1, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, request, sizeof(request));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    measure("block", 1);
    CHECK(t.syscall_pending && t.wait_registration.active() && t.state == sched::ProcessState::blocked);
    release(kernel, pid);
    number = 228;
}

void signals()
{
    auto& s = kernel.scheduler();
    auto pid = create(kernel);
    auto& p = *s.find(pid);
    action(kernel, pid, handler);
    for (bool directed : {true, false})
    {
        smp::return_work[0].begin();
        CHECK(
            native::private_generate_signal(kernel, p, {{sigchld, directed ? -6 : 0, 1, 0}, pid, directed})
            == native::JobSignalOutcome::accepted
        );
        CHECK(smp::return_work[0].pending());
    }
    smp::return_work[0].begin();
    CHECK(native::file_io::prepare_stop(s, p, 19));
    CHECK(smp::return_work[0].pending());
    native::file_io::stops[p.process_slot()].store(0);
    release(kernel, pid);
}
} // namespace

int main()
{
    [[maybe_unused]] u64 (*const forks)(Kernel&, u64, u64) = &fork;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    mock::spaces_enabled = true;
    native::shared_capture.set_entry(native::enter_unlocked);
    mock::owned_hook = trap;
    mock::memory[site - hw::user_begin] = std::byte{0x0f};
    mock::memory[site + 1 - hw::user_begin] = std::byte{0x05};
    kernel.scheduler().set_accounting_clock([]() noexcept { return arch::monotonic_nanoseconds().value(); });
    const auto violations = smp::lock_violation_count(0);
    signals();
    costs();
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("OK_LOOP_COST scope=model guest=0");
}
