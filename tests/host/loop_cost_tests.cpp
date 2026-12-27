// Real step, scheduler and Linux dispatch with synthetic entries and a stepped clock.
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#include "../../src/smp/cpu_time.hpp"
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/sched/kernel_task_loop.hpp"

namespace ok::arch
{
bool wake_after_uptime{};

Result<time::RealtimeSample> realtime_sample()
{
    if (wake_after_uptime)
    {
        time::RealtimeSample sample{};
        sample.monotonic.nanoseconds = mock::now;
        mock::now += 2'000'000;
        smp::cpu_time[0].end_idle_wait();
        return sample;
    }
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
        f.registers[9] = number == 35 || number == 99 ? info_address : 1;
        f.registers[10] = number == 35 ? 0 : info_address;
    }
    if (post)
    {
        post();
    }
}

void pass(bool direct = true)
{
    smp::bkl_lock();
    if (direct)
    {
        static_cast<void>(native::step_from_kernel_loop(kernel));
    }
    else
    {
        // Same loop handoff with the original one-trap policy.
        smp::bkl_unlock();
        static_cast<void>(native::step(kernel));
        interrupt::lock_kernel_serving_interrupts();
        smp::bkl_mark_work();
    }
    CHECK(smp::kernel_lock.owned_by_current_cpu());
    smp::bkl_unlock();
    CHECK(native::runtime_status() && !native::any_step_active() && !native::entry_stacks.active_on(0));
    CHECK(!kernel.scheduler().cpu_slot(0).occupied());
}

void measure(const char* name, usize count, bool direct)
{
    auto& s = kernel.scheduler();
    const auto locks = smp::bkl_cpus[0].acquired.load();
    const auto dispatches = s.cpu_slot(0).dispatches;
    const auto entries = mock::entries;
    const auto clocks = mock::clock_reads;
    const auto outputs = mock::outputs;
    usize passes = 0;
    do
    {
        pass(direct);
        CHECK(++passes <= 32);
    } while (mock::entries - entries < count);
    CHECK(mock::entries - entries == count);
    std::printf(
        "%s %s entries=%zu passes=%zu picks=%llu bkl=%zu clocks=%zu outputs=%zu\n",
        direct ? "bounded" : "single",
        name,
        count,
        passes,
        static_cast<unsigned long long>(s.cpu_slot(0).dispatches - dispatches),
        static_cast<usize>(smp::bkl_cpus[0].acquired.load() - locks),
        mock::clock_reads - clocks,
        mock::outputs - outputs
    );
    std::fflush(stdout);
    CHECK(passes == (direct || !count ? 1 : count));
    CHECK(s.cpu_slot(0).dispatches - dispatches == (count ? passes : 0u));
}

void costs(bool direct)
{
    auto& s = kernel.scheduler();
    measure("idle", 0, direct);
    CHECK(s.cpu_idle(0));
    auto pid = create(kernel);
    auto& t = s.find(pid)->leader();
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto outputs = mock::outputs;
    const auto queued = t.queue_sequence;
    measure("clock", 8, direct);
    CHECK(t.queue_sequence == queued + (direct ? 1 : 8) && t.queued_cpu == 0);
    CHECK(t.fair_lag_ns == (direct ? 8 : 1) * static_cast<i64>(quantum));
    u64 result[2]{};
    std::memcpy(result, mock::memory.data() + info_address - hw::user_begin, sizeof(result));
    CHECK(result[0] * 1'000'000'000 + result[1] == mock::now);
    CHECK(mock::outputs == outputs + 8 && !t.syscall_pending && t.native_frame.registers[14] == 0);
    CHECK(s.process_cpu_ns(*s.find(pid)) == 8 * quantum);
    mock::entry_trap = {hw::TrapKind::timer};
    measure("tick", 1, direct);
    number = 35; // nanosleep
    const u64 request[2]{1, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, request, sizeof(request));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    measure("block", 1, direct);
    CHECK(t.syscall_pending && t.wait_registration.active() && t.state == sched::ProcessState::blocked);
    release(kernel, pid);
    number = 228;
}

void bounds()
{
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    const auto expect_entries = [](usize count)
    {
        calls = 0;
        const auto before = mock::entries;
        pass();
        CHECK(mock::entries == before + count);
    };
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    s.set_process_deadline(p.process_slot(), mock::now + 3 * quantum);
    expect_entries(3);
    s.set_process_deadline(p.process_slot(), ~u64{0});
    post = []
    {
        if (calls == 2)
        {
            interrupt::post_event(interrupt::EventSource::console);
        }
    };
    expect_entries(2);
    post = nullptr;
    expect_entries(1); // Already posted at admission.
    CHECK(interrupt::take_event(interrupt::EventSource::console));
    static sched::RcuHead head;
    static bool ran;
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            smp::call_rcu(head, [](sched::RcuHead*) { ran = true; });
        }
    };
    expect_entries(2);
    post = nullptr;
    CHECK(sched::kernel_tasks_pending() && !ran);
    expect_entries(1);
    for (int i = 0; !ran && i < 4; ++i)
    {
        static_cast<void>(sched::run_kernel_tasks());
    }
    CHECK(ran);
    bool drained = false;
    const auto handler = +[](void* data, interrupt::IrqLine) { *static_cast<bool*>(data) = true; };
    smp::bkl_lock();
    CHECK(interrupt::start_platform_irqs());
    CHECK(interrupt::bind_platform_irq(8, interrupt::IrqTrigger::edge, handler, &drained));
    smp::bkl_unlock();
    post = []
    {
        if (calls == 2)
        {
            ok_interrupt_top_half(8);
        }
    };
    expect_entries(2);
    post = nullptr;
    CHECK(interrupt::platform_irq_pending() && !drained);
    expect_entries(1);
    CHECK(interrupt::drain_platform_irqs() == 1 && drained);
    CHECK(interrupt::unbind_platform_irq(8, handler, &drained));
    post = []
    {
        if (calls == 2)
        {
            auto& scheduler = kernel.scheduler();
            auto* t = scheduler.current_thread();
            CHECK(scheduler.set_thread_affinity(*scheduler.cpu_slot(0).process, *t, 1));
        }
    };
    expect_entries(2);
    post = []
    {
        if (calls == 2)
        {
            kernel.scheduler().set_process_deadline(kernel.scheduler().cpu_slot(0).process->process_slot(), mock::now);
        }
    };
    expect_entries(2);
    s.set_process_deadline(p.process_slot(), ~u64{0});
    post = [] { mock::entry_trap = {hw::TrapKind::timer}; };
    expect_entries(2);
    mock::entry_trap = {hw::TrapKind::interrupt};
    post = nullptr;
    expect_entries(1);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    cost = 0;
    expect_entries(32);
    cost = quantum;
    static const auto other = create(kernel);
    CHECK(s.block_process(other));
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            CHECK(kernel.scheduler().set_runnable(other));
        }
    };
    expect_entries(2);
    post = nullptr;
    const auto initial = p.leader().dispatch_count;
    expect_entries(1);
    expect_entries(1);
    CHECK(p.leader().dispatch_count == initial + 1 && s.find(other)->leader().dispatch_count == 1);
    release(kernel, other);
    release(kernel, pid);
}

void interrupt_return()
{
    auto& s = kernel.scheduler();
    for (int kind = 0; kind < 4; ++kind)
    {
        const auto pid = create(kernel);
        auto& process = *s.find(pid);
        action(kernel, pid, handler);
        calls = 0;
        static int event;
        event = kind;
        post = []
        {
            if (calls != 2)
            {
                return;
            }
            auto& scheduler = kernel.scheduler();
            auto& owner = *scheduler.cpu_slot(0).process;
            auto id = owner.pid();
            switch (event)
            {
                case 0:
                    CHECK(
                        native::private_generate_signal(kernel, owner, {{sigchld, -6, 1, 0}, id, true})
                        == native::JobSignalOutcome::accepted
                    );
                    break;
                case 1:
                    CHECK(scheduler.stop_process(id, 19));
                    break;
                case 2:
                    CHECK(scheduler.request_group_exit(id, {0, 9}) == 1);
                    break;
                case 3:
                    CHECK(
                        scheduler
                            .claim_transition(
                                id,
                                sched::SchedulerState::kernel_claimer(1),
                                sched::GroupTransition::exec
                            )
                            .kick
                        == 1
                    );
            }
        };
        pass();
        CHECK(calls == 2);
        post = nullptr;
        if (kind == 0)
        {
            CHECK(native::private_signal_maybe_pending(kernel, process, process.leader()));
            mock::entry_trap = {hw::TrapKind::timer};
            pass();
            CHECK(mock::last_frame.pc == handler);
            mock::entry_trap = {hw::TrapKind::syscall, 256};
        }
        if (kind == 1)
        {
            CHECK(s.run_queue(0).empty() && s.continue_process(pid));
        }
        if (kind == 2)
        {
            CHECK(s.exit_pending(pid));
        }
        if (kind == 3)
        {
            CHECK(process.leader().syscall_deferred && process.leader().syscall_pending);
            CHECK(s.group_quiesced(pid, sched::SchedulerState::kernel_claimer(1)));
            s.unfreeze(pid, sched::SchedulerState::kernel_claimer(1));
        }
        release(kernel, pid);
    }
}

void acquire_display()
{
    auto& owner = *kernel.scheduler().cpu_slot(0).process;
    const ok_seat_lease lease{sizeof(ok_seat_lease), OK_SEAT_UAPI_VERSION, 0, 0, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, &lease, sizeof(lease));
    smp::bkl_lock();
    CHECK(native::seat_control(kernel, owner, OK_SEAT_IOC_ACQUIRE, info_address) == 0);
    smp::bkl_unlock();
}

void display_turn()
{
    const auto pid = create(kernel);
    calls = 0;
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            acquire_display();
        }
    };
    pass();
    CHECK(calls == 2 && display::seat().holds(pid));
    post = nullptr;
    pass();
    CHECK(calls == 3 && native::display_service_due());
    smp::bkl_lock();
    CHECK(display::seat().release(pid));
    smp::bkl_unlock();
    pass();
    CHECK(calls == 11 && !native::display_service_due());
    release(kernel, pid);
}

void uptime()
{
    const auto pid = create(kernel);
    calls = 0;
    mock::now = 10'000'000'000 - quantum;
    post = [] { number = 99; }; // sysinfo after clock_gettime
    pass();
    post = nullptr;
    number = 228;
    u64 seconds{};
    std::memcpy(&seconds, mock::memory.data() + info_address - hw::user_begin, sizeof(seconds));
    CHECK(calls == 2 && seconds == 10);
    activate(kernel, pid, pid);
    mock::now = 11'000'000'000;
    bool complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_SYSINFO, {info_address}}, complete) == 0 && complete);
    posix::SystemInfo info{};
    std::memcpy(&info, mock::memory.data() + info_address - hw::user_begin, sizeof(info));
    CHECK(info.uptime == 11);
    release(kernel, pid);
}

void proc_snapshot()
{
    const auto source = kernel_proc_source(kernel);
    mock::now = 5'000'000'000;
    smp::cpu_time[0].begin_idle_wait();
    const auto before = source.system(source.context).times[0];
    mock::now += 1'000'000;
    arch::wake_after_uptime = true;
    const auto after = source.system(source.context).times[0];
    arch::wake_after_uptime = false;
    CHECK(after.system == before.system && after.idle == before.idle + 3'000'000);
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

int main(int argc, char** argv)
{
    const bool direct = argc == 1;
    CHECK(direct || (argc == 2 && std::strcmp(argv[1], "single") == 0));
    [[maybe_unused]] u64 (*const forks)(Kernel&, u64, u64) = &fork;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    mock::spaces_enabled = true;
    smp::bkl_frozen_check = native::group_frozen;
    native::shared_capture.set_entry(native::enter_unlocked);
    mock::owned_hook = trap;
    mock::memory[site - hw::user_begin] = std::byte{0x0f};
    mock::memory[site + 1 - hw::user_begin] = std::byte{0x05};
    kernel.scheduler().set_accounting_clock([]() noexcept { return arch::monotonic_nanoseconds().value(); });
    const auto violations = smp::lock_violation_count(0);
    signals();
    costs(direct);
    if (direct)
    {
        bounds();
        interrupt_return();
        proc_snapshot();
        display_turn();
        uptime();
    }
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("OK_LOOP_COST scope=model guest=0");
}
