// Linux interval timers through the actual private runtime with hosted copies
// and a model clock. Model coverage only: no guest, interrupt or hardware timer.
#define OK_ENABLE_TEST_POINTS 1
#define OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_PIPE_WRITE_SIGNAL_MODEL 1
#define OK_TIMER_SIGNAL_MODEL 1
#include "native_clock_model.hpp"

// Include architecture SMP hooks after the runtime's execution-space definitions.
#include "../../src/arch/x86_common/pit.hpp"
#include "../../src/smp/cpu_time.hpp"
#include "../../src/smp/rcu_lifecycle.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/sched/kernel_task_loop.hpp"

#include <source_location>

namespace
{
usize checks{};

void expect(bool value, std::source_location at = std::source_location::current())
{
    ++checks;
    if (!value)
    {
        std::fprintf(stderr, "LINUX_TIMERS_FAIL line=%u checks=%zu\n", at.line(), checks);
        std::abort();
    }
}

constexpr u64 ms = 1'000'000;
constexpr uptr site = hw::user_begin + 1024, handler = hw::user_begin + 2048, scratch = hw::user_begin + 128;
constexpr uptr spec = scratch + 256, old_spec = scratch + 320, event = scratch + 384, id_out = scratch + 512;
constexpr uptr action_at = scratch + 576;
using Op = lu::Operation;

struct Group
{
    sched::ProcessId pid{};
    sched::ThreadId peer{};
};

sched::ThreadControlBlock& thread(Kernel& kernel, u64 pid, u64 tid)
{
    auto* t = kernel.scheduler().find_thread(pid, tid);
    CHECK(t);
    return *t;
}

void reset_frame(sched::ThreadControlBlock& t)
{
    auto& f = t.native_frame;
    f = {};
    f.flags = 0x202;
    f.sp = hw::user_begin + 8192;
    f.pc = site;
    const auto fp = native::X86SignalFrame::reset_fp();
    for (usize i = 0; i < fp.size(); ++i)
    {
        f.fp_state[i] = static_cast<u8>(fp[i]);
    }
}

Group create(Kernel& kernel, bool init = false, usize members = 2)
{
    const auto context = kernel.arch().make_user_context({site, hw::user_begin + 8192});
    auto made = init ? kernel.scheduler().create_init_process(context)
                     : kernel.scheduler().create_user_process("linux-timers", context);
    CHECK(made);
    auto* p = kernel.scheduler().find(made.value());
    p->resources().personality = sched::UserPersonality::linux;
    p->resources().native_space = {0x100000 + p->pid() * 4096, static_cast<u32>(p->pid() % 16), 1};
    CHECK(native::allocate(p->resources().native_pages, hw::user_begin, hw::page_read | hw::page_execute));
    sched::ThreadId peer{};
    for (usize i = 1; i < members; ++i)
    {
        const auto added = kernel.scheduler().create_thread(p->pid(), p->leader().context);
        CHECK(added);
        peer = added.value();
    }
    for (auto& t : p->thread_records())
    {
        CHECK(native::prepare_native_thread(t));
        t.native_active = true;
        reset_frame(t);
    }
    CHECK(kernel.scheduler().set_runnable(p->pid()));
    native::runtime_kernel = &kernel;
    native::started = true;
    return {p->pid(), peer};
}

void retire(Kernel& kernel, Group g)
{
    native::release_process(kernel, g.pid);
    if (auto* p = kernel.scheduler().find(g.pid); p && p->state() != sched::ProcessState::zombie)
    {
        CHECK(kernel.scheduler().exit_process(g.pid, 0));
    }
    CHECK(kernel.scheduler().reap_process(g.pid));
    expect(native::runtime_status().ok());
}

void action(Kernel& kernel, Group g, u32 signal, u64 disposition = handler)
{
    auto* a = native::private_signal_table(kernel, g.pid)->find(signal);
    CHECK(a);
    *a = {};
    a->handler = disposition;
    if (disposition > 1)
    {
        a->flags = 0x04000004;
        a->restorer = handler + 4;
    }
}

native::PrivateProcessQueue& shared(Kernel& kernel, Group g)
{
    auto* q = native::private_signal_shared(kernel, g.pid);
    CHECK(q);
    return *q;
}

bool pending(Kernel& kernel, Group g, u32 signal)
{
    return shared(kernel, g).pending_mask().contains(signal);
}

sched::PendingSignalInfo take(Kernel& kernel, Group g)
{
    native::PrivateProcessQueue::Delivery delivery;
    CHECK(shared(kernel, g).peek({}, delivery) && shared(kernel, g).consume(delivery));
    return delivery.info;
}

u64 get(uptr address, usize bytes = 8)
{
    u64 value{};
    for (usize i = 0; i < bytes; ++i)
    {
        value |= static_cast<u64>(mock::memory[address - hw::user_begin + i]) << (8 * i);
    }
    return value;
}

void put(uptr address, u64 value, usize bytes = 8)
{
    for (usize i = 0; i < bytes; ++i)
    {
        mock::memory[address - hw::user_begin + i] = static_cast<std::byte>(value >> (8 * i));
    }
}

// struct itimerval / itimerspec: interval, then value.
void itimerval(uptr at, u64 interval_us, u64 value_us)
{
    put(at, interval_us / 1000000);
    put(at + 8, interval_us % 1000000);
    put(at + 16, value_us / 1000000);
    put(at + 24, value_us % 1000000);
}

void itimerspec(uptr at, u64 interval, u64 value)
{
    put(at, interval / 1000000000);
    put(at + 8, interval % 1000000000);
    put(at + 16, value / 1000000000);
    put(at + 24, value % 1000000000);
}

u64 spec_interval(uptr at)
{
    return get(at) * 1000000000 + get(at + 8);
}

u64 spec_value(uptr at)
{
    return get(at + 16) * 1000000000 + get(at + 24);
}

void sigevent(u64 value, u32 signal, u32 notify, u32 tid = 0)
{
    for (usize i = 0; i < 64; ++i)
    {
        mock::memory[event - hw::user_begin + i] = std::byte{};
    }
    put(event, value);
    put(event + 8, signal, 4);
    put(event + 12, notify, 4);
    put(event + 16, tid, 4);
}

i64 call(Kernel& kernel, Group g, u64 tid, Op op, std::array<u64, 6> a)
{
    auto& t = thread(kernel, g.pid, tid);
    auto& f = t.native_frame;
    f.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(op);
    f.registers[9] = a[0];
    f.registers[10] = a[1];
    f.registers[11] = a[2];
    f.registers[5] = a[3];
    f.registers[7] = a[4];
    f.registers[6] = a[5];
    i64 result = -999;
    expect(native::private_timer_call(kernel, *kernel.scheduler().find(g.pid), t, result));
    return result;
}

// sigaction through the runtime's rt_sigaction, whose discard reaches the timers.
void sigaction(Kernel& kernel, Group g, u32 signal, u64 disposition)
{
    using Codec = native::SignalActionCodec<lu::Profile::x86_64>;
    sched::SignalAction next{};
    next.handler = disposition;
    if (disposition > 1)
    {
        next.flags = 0x04000004;
        next.restorer = handler + 4;
    }
    const auto bytes = Codec::encode(next);
    for (usize i = 0; i < bytes.size(); ++i)
    {
        mock::memory[action_at - hw::user_begin + i] = bytes[i];
    }
    auto& t = thread(kernel, g.pid, g.pid);
    auto& f = t.native_frame;
    f.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::rt_sigaction);
    f.registers[9] = signal;
    f.registers[10] = action_at;
    f.registers[11] = 0;
    f.registers[5] = 8;
    bool complete = true;
    i64 result = -999;
    expect(
        native::private_signal_call(kernel, *kernel.scheduler().find(g.pid), t, complete, result) && complete
        && result == 0
    );
}

void service(Kernel& kernel, u64 at)
{
    mock::now = at;
    static_cast<void>(native::private_timer_service(kernel, at));
    expect(native::runtime_status().ok());
}

// Exercise the step's real return-work reset and idle admission with no runnable owner.
void quiet(Kernel& kernel, Group g, u64 deadline)
{
    auto& scheduler = kernel.scheduler();
    CHECK(scheduler.block_process(g.pid));
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        static_cast<void>(native::step(kernel));
        expect(native::runtime_status().ok() && !smp::return_work[0].pending());
        expect(!native::private_timer_review_pending() && scheduler.earliest_deadline() == deadline);
        expect(native::idle());
    }
    scheduler.leave_idle(0);
    CHECK(scheduler.set_runnable(g.pid));
}

void service_due(Kernel& kernel, u64 at)
{
    mock::now = at;
    std::array<u16, sched::max_processes> slots{};
    auto count = kernel.scheduler().expire_deadlines(at, slots);
    expect(count == 1);
    native::private_timer_service_due(kernel, at, {slots.data(), count});
}

void idle_timers(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    scheduler.set_accounting_clock([]() noexcept -> u64 { return mock::now; });
    for (u32 which : {0u, 1u, 2u})
    {
        const auto g = create(kernel);
        const u32 signal = which ? 25 + which : 14;
        action(kernel, g, signal);
        mock::now = 100 * ms;
        itimerval(scratch, 0, 5000);
        expect(call(kernel, g, g.pid, Op::setitimer, {which, scratch, 0}) == 0);
        mock::now = which ? 1000 * ms : 105 * ms - 1;
        quiet(kernel, g, which ? ~u64{0} : 105 * ms);
        expect(!pending(kernel, g, signal));
        if (!which)
        {
            service_due(kernel, 105 * ms);
        }
        else
        {
            const auto slot = scheduler.find(g.pid)->process_slot();
            // A quiet slice on a secondary needs no boot CPU turn.
            smp::return_work[0].begin();
            sched::idle_window.begin();
            {
                const smp::ScopedHostedCpu remote{1};
                const smp::BklGuard owner;
                native::private_timer_accounted(slot, g.pid);
            }
            expect(sched::idle_window.valid() && !smp::return_work[0].pending());
            sched::idle_window.end();
            CHECK(scheduler.activate_thread(g.pid, g.peer));
            scheduler.account_user_mode(sched::SchedulerState::UserEntry::begin);
            expect(native::private_timer_review_pending());
            // A module wait consumes no user interval, even with a selected owner.
            expect(!native::private_timer_review_pending(false));
            expect(native::private_timer_cpu_deadline(kernel) == 1005 * ms);
            // ITIMER_PROF crosses its threshold in the syscall, after the trap.
            mock::now = (which == 2 ? 1001 : 1005) * ms;
            scheduler.account_user_mode(sched::SchedulerState::UserEntry::trapped);
            mock::now = 1005 * ms;
            CHECK(scheduler
                      .register_current_wait(sched::ThreadWaitReason::device_read, 1, sched::WaitClass::interruptible));
            scheduler.put_prev(0);
            CHECK(scheduler.block_process(g.pid));
            static_cast<void>(scheduler.enter_idle(0));
            smp::return_work[0].begin();
            expect(native::idle());
            if (which == 1)
            {
                const smp::ScopedHostedCpu remote{1};
                const smp::BklGuard owner;
                native::private_timer_accounted(slot, g.pid);
                expect(pending(kernel, g, signal) && !native::private_timer_review_pending());
            }
            else
            {
                // A contended poster hands off to CPU 0. Other secondaries can sleep.
                sched::idle_window.begin();
                {
                    const smp::BklGuard busy;
                    const smp::ScopedHostedCpu remote{1};
                    native::private_timer_accounted(slot, g.pid);
                    expect(!native::private_timer_review_pending());
                }
                expect(!sched::idle_window.valid());
                sched::idle_window.end();
                {
                    const smp::ScopedHostedCpu bystander{2};
                    expect(!native::private_timer_review_pending());
                }
                smp::return_work[0].begin();
                expect(!native::idle() && !pending(kernel, g, signal));
                expect(native::private_timer_review_pending(false));
                native::StepLock lock;
                expect(native::housekeeping(kernel, lock, 0, mock::now));
            }
            scheduler.leave_idle(0);
            CHECK(scheduler.set_runnable(g.pid));
            expect(!native::private_timer_review_pending());
        }
        expect(pending(kernel, g, signal) && take(kernel, g).signal == signal);
        retire(kernel, g);
    }
    scheduler.set_accounting_clock(nullptr);
}

void cpu_timers(Kernel& kernel)
{
    const auto g = create(kernel);
    auto& scheduler = kernel.scheduler();
    mock::now = ms;
    scheduler.set_accounting_clock([]() noexcept -> u64 { return mock::now; });
    CHECK(kernel.posix().activate(g.pid));
    action(kernel, g, 26);
    action(kernel, g, 27);
    itimerval(scratch, 10000, 10000);
    for (u32 which : {1u, 2u})
    {
        expect(call(kernel, g, g.pid, Op::setitimer, {which, scratch, 0}) == 0);
    }
    service(kernel, 12 * ms);
    expect(pending(kernel, g, 27) && !pending(kernel, g, 26));
    expect(call(kernel, g, g.pid, Op::getitimer, {1, scratch + 64}) == 0 && get(scratch + 88) == 10000);
    scheduler.account_user_mode(sched::SchedulerState::UserEntry::begin);
    mock::now += 11 * ms;
    scheduler.account_user_mode(sched::SchedulerState::UserEntry::trapped);
    service(kernel, mock::now);
    expect(pending(kernel, g, 26));
    expect(call(kernel, g, g.pid, Op::getitimer, {1, scratch + 64}) == 0 && get(scratch + 88) == 9000);
    scheduler.set_accounting_clock(nullptr);
    retire(kernel, g);
}

void itimer_real(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 1000 * ms;
    // Unknown selectors and malformed timevals change nothing.
    itimerval(scratch, 0, 30000);
    expect(call(kernel, g, g.pid, Op::setitimer, {3, scratch, 0}) == -22);
    expect(call(kernel, g, g.pid, Op::getitimer, {3, scratch + 64}) == -22);
    itimerval(scratch, 1000000, 30000);
    put(scratch + 8, 1000000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == -22);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, 8, 0}) == -14);
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 80) == 0
        && get(scratch + 88) == 0
    );
    // One shot after 30 ms; the old setting reads back zero.
    itimerval(scratch, 0, 30000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, scratch + 64}) == 0 && get(scratch + 88) == 0);
    mock::now += 10 * ms;
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 88) == 20000);
    service(kernel, 1029 * ms);
    expect(!pending(kernel, g, 14));
    mock::now = 1030 * ms;
    {
        const smp::ScopedHostedCpu remote{1};
        auto* owner = kernel.scheduler().find(g.pid);
        const auto before = smp::kernel_cpus[1].bkl_asserts.load();
        const bool armed = smp::bkl_checks_armed.exchange(true);
        native::private_timer_selected(kernel, *owner, mock::now);
        smp::bkl_checks_armed.store(armed);
        expect(smp::kernel_cpus[1].bkl_asserts.load() == before);
    }
    expect(pending(kernel, g, 14));
    expect(take(kernel, g) == sched::PendingSignalInfo{14, 128, 0, 0});
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 88) == 0);
    service(kernel, 1100 * ms);
    expect(!pending(kernel, g, 14));
    // An interval timer queues one SIGALRM while it stays blocked and rearms on
    // its grid only after the dequeue.
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask.set(14);
    }
    mock::now = 2000 * ms;
    itimerval(scratch, 10000, 10000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    service(kernel, 2010 * ms);
    expect(pending(kernel, g, 14));
    service(kernel, 2045 * ms);
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 72) == 10000
        && get(scratch + 80) == 0 && get(scratch + 88) == 0
    );
    expect(take(kernel, g).signal == 14);
    service(kernel, 2046 * ms);
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 88) == 4000);
    service(kernel, 2050 * ms);
    expect(pending(kernel, g, 14) && take(kernel, g).signal == 14);
    // An ignored SIGALRM is dropped and leaves the timer inactive with its interval.
    action(kernel, g, 14, 1);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask = {};
    }
    service(kernel, 2051 * ms);
    service(kernel, 2060 * ms);
    expect(!pending(kernel, g, 14));
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 72) == 10000
        && get(scratch + 88) == 0
    );
    service(kernel, 2100 * ms);
    expect(!pending(kernel, g, 14));
    // A queued SIGALRM that sigaction discards was never dequeued: Linux leaves
    // the timer expired, so neither getitimer nor a later step rearms it.
    action(kernel, g, 14);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask.set(14);
    }
    mock::now = 2200 * ms;
    itimerval(scratch, 10000, 10000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    service(kernel, 2210 * ms);
    expect(pending(kernel, g, 14));
    sigaction(kernel, g, 14, 1);
    expect(!pending(kernel, g, 14));
    sigaction(kernel, g, 14, handler);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask = {};
    }
    service(kernel, 2215 * ms);
    service(kernel, 2230 * ms);
    expect(!pending(kernel, g, 14));
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 72) == 10000
        && get(scratch + 80) == 0 && get(scratch + 88) == 0
    );
    // A SIGALRM already dequeued rearmed the timer (Linux posixtimer_rearm_itimer);
    // ignoring it afterwards discards nothing and the timer keeps running.
    mock::now = 2300 * ms;
    itimerval(scratch, 10000, 10000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    service(kernel, 2310 * ms);
    expect(pending(kernel, g, 14) && take(kernel, g).signal == 14);
    mock::now = 2312 * ms;
    sigaction(kernel, g, 14, 1);
    sigaction(kernel, g, 14, handler);
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 88) == 8000);
    service(kernel, 2320 * ms);
    expect(pending(kernel, g, 14) && take(kernel, g).signal == 14);
    itimerval(scratch, 0, 0);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    // alarm rounds the old remainder up and shares the timer with setitimer.
    action(kernel, g, 14, 0);
    mock::now = 3000 * ms;
    expect(call(kernel, g, g.pid, Op::alarm, {5}) == 0);
    mock::now = 4200 * ms;
    expect(call(kernel, g, g.pid, Op::alarm, {2}) == 4);
    mock::now = 4700 * ms;
    expect(call(kernel, g, g.pid, Op::alarm, {0}) == 2);
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 80) == 0
        && get(scratch + 88) == 0
    );
    // alarm returns unsigned int: a setitimer remainder past 2^32 s wraps.
    itimerval(scratch, 0, 5000000000ULL * 1000000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    expect(call(kernel, g, g.pid, Op::alarm, {0}) == 705032704);
    // An expiry not served yet still reads as one microsecond.
    mock::now = 5000 * ms;
    itimerval(scratch, 0, 10000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    mock::now = 5020 * ms;
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 88) == 1);
    // The new setting holds although the old value could not be copied out.
    itimerval(scratch, 0, 2000000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 8}) == -14);
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 80) == 2);
    expect(call(kernel, g, g.pid, Op::getitimer, {0, 8}) == -14);
    retire(kernel, g);
}

void posix_timers(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 10000 * ms;
    action(kernel, g, 40);
    // Ids count up per process; a NULL sigevent means SIGALRM carrying the id.
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0 && get(id_out, 4) == 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0 && get(id_out, 4) == 1);
    expect(call(kernel, g, g.pid, Op::timer_create, {4, 0, id_out}) == -22);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 8, id_out}) == -14);
    // A refused sigevent still consumes its id, as in Linux.
    sigevent(0x55, 40, 3);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == -22);
    sigevent(0x55, 0, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == -22);
    sigevent(0x55, 65, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == -22);
    sigevent(0x55, 40, 4, 999);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == -22);
    sigevent(0x55, 40, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 6);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, 8}) == -14);
    // A relative interval timer: the record carries id, value and overrun.
    itimerspec(spec, 10 * ms, 20 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {6, 0, spec, 0}) == 0);
    service(kernel, 10019 * ms);
    expect(!pending(kernel, g, 40));
    mock::now = 10020 * ms;
    {
        const smp::ScopedHostedCpu remote{1};
        native::private_timer_selected(kernel, *kernel.scheduler().find(g.pid), mock::now);
    }
    expect(pending(kernel, g, 40));
    expect(kernel.scheduler().earliest_deadline() == ~u64{0});
    expect(call(kernel, g, g.pid, Op::alarm, {1}) == 0);
    expect(kernel.scheduler().earliest_deadline() == 11020 * ms);
    // A queued signal and a later alarm must not obscure a peer's sleep.
    CHECK(kernel.scheduler().activate_thread(g.pid, g.peer));
    const auto wait = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::deadline, 1);
    CHECK(wait && kernel.scheduler().arm_wait_deadline(wait.value(), 10021 * ms));
    kernel.scheduler().put_prev(0);
    expect(kernel.scheduler().earliest_deadline() == 10021 * ms);
    std::array<u16, sched::max_processes> due{};
    const auto wakes = kernel.scheduler().wakes(sched::WakeSource::timer);
    expect(kernel.scheduler().expire_deadlines(10021 * ms, due) == 0);
    expect(kernel.scheduler().wakes(sched::WakeSource::timer) == wakes + 1);
    expect(kernel.scheduler().earliest_deadline() == 11020 * ms);
    expect(call(kernel, g, g.pid, Op::alarm, {0}) == 1);
    mock::now = 10055 * ms;
    native::private_timer_service_due(kernel, mock::now, {});
    expect(kernel.scheduler().earliest_deadline() == ~u64{0});
    native::PrivateProcessQueue::Delivery queued;
    quiet(kernel, g, ~u64{0});
    expect(shared(kernel, g).peek({}, queued));
    native::private_timer_preview(g.pid, queued.info);
    expect(queued.info == (sched::PendingSignalInfo{40, -2, 0, 0, 0, 6, 3, 0x55}));
    // The x86_64 SA_SIGINFO frame sees SI_TIMER, si_tid, si_overrun and si_value.
    auto* p = kernel.scheduler().find(g.pid);
    auto& leader = thread(kernel, g.pid, g.pid);
    reset_frame(leader);
    expect(native::private_signal_deliver(kernel, *p, leader));
    expect(leader.native_frame.pc == handler && leader.native_frame.registers[9] == 40);
    const auto info = leader.native_frame.registers[10];
    expect(
        get(info, 4) == 40 && get(info + 8, 4) == 0xfffffffe && get(info + 16, 4) == 6 && get(info + 20, 4) == 3
        && get(info + 24) == 0x55
    );
    leader.native_signal_mask = {};
    // Once the queue lets go, reads can stay under local admission.
    const auto* delivered = native::find_posix(native::find_timers(g.pid), 6);
    expect(delivered && !delivered->delivered);
    // timer_getoverrun reports the delivered overrun; the timer rearmed past the dequeue.
    mock::now = 10056 * ms;
    expect(call(kernel, g, g.pid, Op::timer_getoverrun, {6}) == 3);
    expect(
        call(kernel, g, g.pid, Op::timer_gettime, {6, old_spec}) == 0 && spec_interval(old_spec) == 10 * ms
        && spec_value(old_spec) == 4 * ms
    );
    // Reprogramming drops the queued record and returns the forwarded old setting.
    service(kernel, 10060 * ms);
    expect(pending(kernel, g, 40));
    itimerspec(spec, 0, 50 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {6, 0, spec, old_spec}) == 0 && !pending(kernel, g, 40));
    expect(spec_interval(old_spec) == 10 * ms && spec_value(old_spec) == 10 * ms);
    expect(call(kernel, g, g.pid, Op::timer_getoverrun, {6}) == 0);
    // An absolute expiry in the past fires at the next step.
    itimerspec(spec, 0, 9000 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {6, 1, spec, 0}) == 0);
    service(kernel, 10061 * ms);
    expect(pending(kernel, g, 40) && take(kernel, g).timer == 6);
    // timer_delete removes the queued record and the id.
    itimerspec(spec, 0, 1 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {6, 0, spec, 0}) == 0);
    service(kernel, 10062 * ms);
    expect(pending(kernel, g, 40));
    expect(call(kernel, g, g.pid, Op::timer_delete, {6}) == 0 && !pending(kernel, g, 40));
    expect(call(kernel, g, g.pid, Op::timer_gettime, {6, old_spec}) == -22);
    expect(
        call(kernel, g, g.pid, Op::timer_getoverrun, {6}) == -22 && call(kernel, g, g.pid, Op::timer_delete, {6}) == -22
    );
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, 0, 0}) == -22);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, 8, 0}) == -14);
    itimerspec(spec, 0, 1 * ms);
    put(spec + 24, 1000000000);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == -22);
    expect(call(kernel, g, g.pid, Op::timer_settime, {-1ULL, 0, spec, 0}) == -22);
    // Two default timers share SIGALRM: the second record waits for the first's dequeue.
    mock::now = 11000 * ms;
    itimerspec(spec, 0, 5 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    expect(call(kernel, g, g.pid, Op::timer_settime, {1, 0, spec, 0}) == 0);
    service(kernel, 11005 * ms);
    expect(take(kernel, g) == (sched::PendingSignalInfo{14, -2, 0, 0, 0, 0, 0, 0}) && !pending(kernel, g, 14));
    service(kernel, 11006 * ms);
    expect(take(kernel, g) == (sched::PendingSignalInfo{14, -2, 0, 0, 0, 1, 0, 1}));
    // SIGEV_NONE never signals; timer_gettime forwards its interval.
    sigevent(0, 0, 1);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 8);
    mock::now = 12000 * ms;
    itimerspec(spec, 10 * ms, 10 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {8, 0, spec, 0}) == 0);
    service(kernel, 12020 * ms);
    service(kernel, 12035 * ms);
    native::PrivateProcessQueue::Delivery none;
    expect(!shared(kernel, g).peek({}, none));
    expect(call(kernel, g, g.pid, Op::timer_gettime, {8, old_spec}) == 0 && spec_value(old_spec) == 5 * ms);
    // SIGEV_THREAD_ID queues on its target thread only.
    action(kernel, g, 41);
    sigevent(0x77, 41, 4, static_cast<u32>(g.peer));
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 9);
    itimerspec(spec, 0, 1 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {9, 0, spec, 0}) == 0);
    service(kernel, 12036 * ms);
    expect(native::private_signal_queue(thread(kernel, g.pid, g.peer))->timer_queued(41, 9) && !pending(kernel, g, 41));
    // A blocked target with an unqualified wait leaves the expiry owed.
    auto& peer = thread(kernel, g.pid, g.peer);
    native::PrivateSignalQueue::Delivery directed;
    CHECK(
        native::private_signal_queue(peer)->peek({}, directed) && native::private_signal_queue(peer)->consume(directed)
    );
    expect(call(kernel, g, g.pid, Op::timer_settime, {9, 0, spec, 0}) == 0);
    peer.state = sched::ProcessState::blocked;
    const auto retried = native::private_timer_counters().retried;
    service(kernel, 12037 * ms);
    expect(
        !native::private_signal_queue(peer)->timer_queued(41, 9)
        && native::private_timer_counters().retried == retried + 1
    );
    peer.state = sched::ProcessState::runnable;
    service(kernel, 12038 * ms);
    expect(native::private_signal_queue(peer)->timer_queued(41, 9));
    // An ignored interval timer parks; once unignored its record reports what it skipped.
    action(kernel, g, 42, 1);
    sigevent(0, 42, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 10);
    mock::now = 13000 * ms;
    itimerspec(spec, 10 * ms, 10 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {10, 0, spec, 0}) == 0);
    service(kernel, 13010 * ms);
    service(kernel, 13035 * ms);
    expect(!pending(kernel, g, 42));
    action(kernel, g, 42);
    service(kernel, 13036 * ms);
    native::PrivateProcessQueue::Delivery parked;
    expect(shared(kernel, g).peek({}, parked) && parked.info.timer == 10 && parked.info.overrun == 2);
    // A queued periodic record that sigaction discards parks until the signal is
    // unignored, then queues again (posixtimer_sig_ignore/unignore).
    take(kernel, g);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask.set(42);
    }
    service(kernel, 13046 * ms);
    expect(pending(kernel, g, 42));
    // Still blocked: Linux keeps the record on its ignored list, not pending.
    sigaction(kernel, g, 42, 1);
    expect(!pending(kernel, g, 42));
    const auto settled = native::private_timer_counters().dequeued;
    service(kernel, 13047 * ms);
    service(kernel, 13080 * ms);
    expect(!pending(kernel, g, 42) && native::private_timer_counters().dequeued == settled);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask = {};
    }
    sigaction(kernel, g, 42, handler);
    service_due(kernel, 13081 * ms);
    native::PrivateProcessQueue::Delivery requeued;
    expect(shared(kernel, g).peek({}, requeued) && requeued.info.timer == 10 && requeued.info.overrun == 4);
    // A SIGEV_THREAD_ID target that exits takes its queued record along; the
    // timer is never dequeued and never rearms.
    itimerspec(spec, 10 * ms, 1 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {9, 0, spec, 0}) == 0);
    peer.native_signal_mask.set(41);
    service(kernel, 13082 * ms);
    expect(native::private_signal_queue(peer)->timer_queued(41, 9));
    // Retirement of the slot decides liveness independently of dispatch state.
    auto& timer = *native::find_posix(native::find_timers(g.pid), 9);
    peer.slot_state = sched::ThreadSlotState::exited;
    expect(native::target_gone(kernel, g.pid, timer) && !native::record_queued(kernel, g.pid, timer));
    const auto before_exit = native::private_timer_counters();
    service(kernel, 13083 * ms);
    service(kernel, 13200 * ms);
    expect(
        native::private_timer_counters().dequeued == before_exit.dequeued
        && native::private_timer_counters().signalled == before_exit.signalled
    );
    peer.slot_state = sched::ThreadSlotState::live;
    // A target that dequeued its record before exiting: the dequeue rearmed the
    // timer, and timer_getoverrun reports what that record carried.
    itimerspec(spec, 10 * ms, 1 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {9, 0, spec, 0}) == 0);
    service(kernel, 13201 * ms);
    service(kernel, 13232 * ms);
    native::PrivateSignalQueue::Delivery exiting;
    CHECK(
        native::private_signal_queue(peer)->peek({}, exiting) && native::private_signal_queue(peer)->consume(exiting)
    );
    expect(exiting.info.timer == 9 && exiting.info.overrun == 3);
    const auto before_retire = native::private_timer_counters().dequeued;
    native::private_signal_thread_retire(g.pid, g.peer, peer.entry_stack);
    expect(native::private_timer_counters().dequeued == before_retire + 1);
    expect(call(kernel, g, g.pid, Op::timer_getoverrun, {9}) == 3);
    peer.native_signal_mask = {};
    // Eight timers per process; the ninth fails with EAGAIN.
    for (u32 id = 11; id < 14; ++id)
    {
        expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0 && get(id_out, 4) == id);
    }
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == -11);
    // An owed expiry counts as queued when sigaction ignores its signal: of two
    // periodic timers on one legacy signal the second waits behind the first,
    // and both park, queueing nothing while the signal stays ignored.
    for (u32 id = 11; id < 14; ++id)
    {
        expect(call(kernel, g, g.pid, Op::timer_delete, {id}) == 0);
    }
    action(kernel, g, 12);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask.set(12);
    }
    sigevent(0, 12, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 14);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 15);
    mock::now = 14000 * ms;
    itimerspec(spec, 10 * ms, 10 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {14, 0, spec, 0}) == 0);
    expect(call(kernel, g, g.pid, Op::timer_settime, {15, 0, spec, 0}) == 0);
    const auto coalesced = native::private_timer_counters().retried;
    service(kernel, 14010 * ms);
    expect(pending(kernel, g, 12) && native::private_timer_counters().retried == coalesced + 1);
    sigaction(kernel, g, 12, 1);
    expect(!pending(kernel, g, 12));
    const auto parked_dequeues = native::private_timer_counters().dequeued;
    service(kernel, 14011 * ms);
    service(kernel, 14050 * ms);
    expect(!pending(kernel, g, 12) && native::private_timer_counters().dequeued == parked_dequeues);
    for (auto& t : kernel.scheduler().find(g.pid)->thread_records())
    {
        t.native_signal_mask = {};
    }
    sigaction(kernel, g, 12, handler);
    service(kernel, 14051 * ms);
    native::PrivateProcessQueue::Delivery first;
    expect(shared(kernel, g).peek({}, first) && first.info.timer == 14 && first.info.overrun == 4);
    retire(kernel, g);
}

void secondary_dequeue(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 15000 * ms;
    auto* process = kernel.scheduler().find(g.pid);
    for (auto& t : process->thread_records())
    {
        t.native_signal_mask.set(40);
    }
    sigevent(0x55, 40, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == 0);
    itimerspec(spec, ms, ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    service(kernel, 15001 * ms);
    expect(pending(kernel, g, 40) && kernel.scheduler().earliest_deadline() == ~u64{0});
    {
        const smp::ScopedHostedCpu secondary{1};
        mock::now = 15004 * ms;
        {
            native::StepLock lock;
            auto now = mock::now;
            expect(native::housekeeping(kernel, lock, smp::current_cpu(), now));
            native::PrivateProcessQueue::Delivery queued;
            // A queued record no longer forces secondary housekeeping.
            expect(shared(kernel, g).peek({}, queued) && queued.info.overrun == 0);
            native::private_timer_preview(g.pid, queued.info);
            expect(queued.info.overrun == 3);
        }
        // Two more periods pass before the syscall takes the queued record.
        mock::now = 15006 * ms;
        put(scratch, u64{1} << 39);
        auto& t = thread(kernel, g.pid, g.pid);
        auto& f = t.native_frame;
        f.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::rt_sigtimedwait);
        f.registers[9] = scratch;
        f.registers[10] = action_at;
        f.registers[11] = 0;
        f.registers[5] = 8;
        bool complete = true;
        i64 result{};
        expect(native::private_signal_call(kernel, *process, t, complete, result) && complete && result == 40);
        expect(get(action_at + 20, 4) == 5 && kernel.scheduler().earliest_deadline() == 15007 * ms);
        expect(call(kernel, g, g.pid, Op::timer_getoverrun, {0}) == 5);
        service(kernel, 15007 * ms);
        native::PrivateProcessQueue::Delivery next;
        expect(shared(kernel, g).peek({}, next) && next.info.overrun == 0);
        mock::now = 15009 * ms;
        std::array<std::byte, 128> record{};
        expect(native::signalfd_take(kernel, *process, t, t.native_signal_mask, record) == 128);
        expect(record[32] == std::byte{2} && kernel.scheduler().earliest_deadline() == 15010 * ms);

        service(kernel, 15010 * ms);
        mock::now = 15013 * ms;
        action(kernel, g, 40);
        reset_frame(t);
        t.native_signal_mask = {};
        expect(native::private_signal_deliver(kernel, *process, t));
        expect(get(t.native_frame.registers[10] + 20, 4) == 3 && kernel.scheduler().earliest_deadline() == 15014 * ms);
    }
    retire(kernel, g);
}

void secondary_retry(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 16000 * ms;
    action(kernel, g, 12);
    sigevent(0, 12, 0);
    itimerspec(spec, 0, ms);
    for (u32 id : {0, 1})
    {
        expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0 && get(id_out, 4) == id);
        expect(call(kernel, g, g.pid, Op::timer_settime, {id, 0, spec, 0}) == 0);
    }
    service(kernel, 16001 * ms);
    const auto retried = native::private_timer_counters().retried;
    mock::now = 16002 * ms - 1;
    quiet(kernel, g, 16002 * ms);
    expect(native::private_timer_counters().retried == retried && take(kernel, g).timer == 0);
    // The retry deadline admits CPU 1 even if CPU 0 is still asleep.
    mock::now = 16002 * ms;
    {
        const smp::ScopedHostedCpu secondary{1};
        native::StepLock lock;
        auto now = mock::now;
        expect(native::housekeeping(kernel, lock, smp::current_cpu(), now));
        expect(pending(kernel, g, 12) && take(kernel, g).timer == 1);
    }
    retire(kernel, g);
}

void cancel_shared_alarm(Kernel& kernel)
{
    const auto g = create(kernel);
    for (auto& t : kernel.scheduler().find(g.pid)->live_threads())
    {
        t.native_signal_mask.set(14);
    }
    mock::now = 17000 * ms;
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0);
    itimerspec(spec, ms, ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    itimerval(scratch, 1000, 2000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    service(kernel, 17001 * ms);
    // ITIMER_REAL coalesces into the existing POSIX timer's SIGALRM.
    service(kernel, 17002 * ms);
    expect(pending(kernel, g, 14));
    sigevent(0, 0, lu::sigev_none);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
    expect(call(kernel, g, g.pid, Op::timer_delete, {1}) == 0 && pending(kernel, g, 14));
    mock::now += 2 * ms + ms / 10;
    expect(call(kernel, g, g.pid, Op::timer_delete, {0}) == 0);
    expect(!pending(kernel, g, 14) && kernel.scheduler().earliest_deadline() == 17005 * ms);
    retire(kernel, g);
}

void timer_id_wrap(Kernel& kernel)
{
    const auto g = create(kernel);
    auto* timers = native::acquire_timers(g.pid);
    CHECK(timers);
    constexpr i32 last = 0x7fffffff;
    static_assert(native::next_timer_id(last) == 0);
    timers->next_id = last;
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0);
    expect(get(id_out, 4) == last && timers->next_id == 0);
    timers->next_id = last; // Collide with the still-live last id.
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0);
    expect(get(id_out, 4) == 0 && timers->next_id == 1);
    retire(kernel, g);
}

void job_timer_dequeue(Kernel& kernel, bool flush)
{
    const auto g = create(kernel);
    auto& process = *kernel.scheduler().find(g.pid);
    mock::now = 18000 * ms;
    for (auto& t : process.live_threads())
    {
        t.native_signal_mask.set(20);
    }
    // Two shared timers contend for one legacy slot. A third is directed.
    const unsigned count = flush ? 3 : 1;
    for (unsigned i = 0; i < count; ++i)
    {
        sigevent(i, 20, i == 2 ? 4 : 0, g.peer);
        expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
        itimerspec(spec, ms, ms);
        expect(call(kernel, g, g.pid, Op::timer_settime, {i, 0, spec, 0}) == 0);
    }
    service(kernel, 18001 * ms + ms / 10);
    expect(pending(kernel, g, 20));
    mock::now += 2 * ms;
    if (flush)
    {
        expect(native::private_generate_signal(kernel, process, {{18}}) == native::JobSignalOutcome::ignored);
    }
    else
    {
        process.leader().native_signal_mask = {};
        const native::SignalHold hold;
        expect(
            native::jobctl_take_stop(*native::private_signal_find(g.pid), process.leader(), process.process_slot())
            == 20
        );
    }
    expect(!pending(kernel, g, 20));
    expect(kernel.scheduler().earliest_deadline() == 18004 * ms);
    for (unsigned i = 0; i < count; ++i)
    {
        expect(call(kernel, g, g.pid, Op::timer_getoverrun, {i}) == 2);
    }
    service(kernel, mock::now);
    expect(!pending(kernel, g, 20));
    retire(kernel, g);
}

void stop_before_interrupt(Kernel& kernel, bool poll)
{
    auto& scheduler = kernel.scheduler();
    const auto parent = create(kernel);
    CHECK(kernel.posix().activate(parent.pid));
    mock::spaces_enabled = true;
    bool complete = true;
    const auto child = native::dispatch(kernel, parent.pid, {OK_SYS_FORK, {}}, complete);
    CHECK(child > 0 && complete);
    const Group g{static_cast<u64>(child)};
    CHECK(scheduler.set_process_group(parent.pid, child, child));
    CHECK(kernel.posix().activate(g.pid));
    auto& t = thread(kernel, g.pid, g.pid);
    action(kernel, g, 20);
    action(kernel, g, 40);
    t.syscall_pending = true;
    if (poll)
    {
        t.native_frame.registers[14] = 7;
        native::PollRequest request{.timeout = {1, 0}, .timed = true, .linux_events = true};
        CHECK(native::begin_poll(kernel, g.pid, request, complete) == 0 && !complete);
    }
    else
    {
        t.native_frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::nanosleep);
        CHECK(native::begin_sleep(kernel, g.pid, mock::now, {1, 0}, false, complete) && !complete);
    }
    const auto ticket = t.wait_registration.ticket();
    const auto deadline = scheduler.deadline_of(ticket.index);
    CHECK(shared(kernel, g).enqueue({20}) == native::PrivateProcessQueue::Enqueue::queued);
    CHECK(shared(kernel, g).enqueue({40}) == native::PrivateProcessQueue::Enqueue::queued);
    CHECK(scheduler.probe_wait(ticket));
    native::private_jobctl_settle(kernel);
    action(kernel, g, 20, 0);
    {
        const native::SignalHold hold;
        expect(
            native::resume_interrupted_wait(kernel, {g.pid, g.pid}, mock::now, true) == native::InterruptedWait::stay
        );
    }
    expect(scheduler.find(g.pid)->job_control().stopped && t.syscall_pending);
    expect(scheduler.wait_pending(ticket) && scheduler.deadline_of(ticket.index) == deadline);
    expect(!pending(kernel, g, 20) && pending(kernel, g, 40));
    scheduler.put_prev(0);
    CHECK(scheduler.continue_process(g.pid));
    expect(t.probe && t.queued_cpu != sched::no_cpu);
    retire(kernel, g);
    retire(kernel, parent);
}

void interrupted_sleep(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 17000 * ms;
    action(kernel, g, 40);
    auto& peer = thread(kernel, g.pid, g.pid);
    peer.native_signal_mask.set(40);
    sigevent(0, 40, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
    itimerspec(spec, ms, ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);

    auto& sleeper = thread(kernel, g.pid, g.peer);
    expect(kernel.scheduler().activate_thread(g.pid, g.peer).ok());
    sleeper.native_frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::nanosleep);
    sleeper.syscall_pending = true;
    bool complete = true;
    expect(native::begin_sleep(kernel, g.pid, mock::now, {1, 0}, false, complete).ok() && !complete);
    peer.native_active = false;
    expect(native::step(kernel));
    expect(sleeper.syscall_pending);
    service(kernel, 17001 * ms);
    expect(pending(kernel, g, 40));
    peer.native_active = true;
    put(scratch, u64{1} << 39);
    native::before_signal_delivery = [](Kernel& k, sched::ThreadControlBlock& t)
    {
        expect(t.native_frame.registers[14] == static_cast<u64>(-4));
        native::before_signal_delivery = nullptr;
        const smp::ScopedHostedCpu other{1};
        if (native::signal_gate.try_enter())
        {
            auto& sibling = thread(k, t.owner, t.owner);
            auto& f = sibling.native_frame;
            f.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::rt_sigtimedwait);
            f.registers[9] = scratch;
            f.registers[10] = f.registers[11] = 0;
            f.registers[5] = 8;
            bool done = true;
            i64 result{};
            expect(native::private_signal_call(k, *k.scheduler().find(t.owner), sibling, done, result));
            native::signal_gate.leave();
            expect(done && result == 40);
        }
    };
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&)
    { expect(!native::signal_gate.held()); };
    const auto entries = mock::entries;
    expect(native::step(kernel));
    mock::owned_hook = nullptr;
    expect(!native::before_signal_delivery && mock::entries == entries + 1);
    expect(mock::last_frame.pc == handler && mock::last_frame.registers[9] == 40);
    expect(!pending(kernel, g, 40) && kernel.scheduler().earliest_deadline() == 17002 * ms);
    retire(kernel, g);
}

void realtime_timers(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::realtime_fail = false;
    mock::epoch = {1000, 0};
    mock::now = 20000 * ms;
    action(kernel, g, 43);
    sigevent(0, 43, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {0, event, id_out}) == 0);
    // TIMER_ABSTIME on CLOCK_REALTIME follows the wall clock, including a jump.
    itimerspec(spec, 0, 1000500 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 1, spec, 0}) == 0);
    expect(call(kernel, g, g.pid, Op::timer_gettime, {0, old_spec}) == 0 && spec_value(old_spec) == 500 * ms);
    expect(kernel.scheduler().earliest_deadline() == 20500 * ms);
    const auto samples = mock::realtime_reads;
    quiet(kernel, g, 20500 * ms);
    expect(mock::realtime_reads == samples);
    mock::epoch = {999, 0};
    mock::now = 20001 * ms;
    sched::idle_window.clock_changed();
    native::private_timer_service_due(kernel, mock::now, {});
    expect(kernel.scheduler().earliest_deadline() == 21501 * ms);
    expect(!pending(kernel, g, 43));
    mock::epoch = {1000, 600000000};
    mock::now = 20002 * ms;
    sched::idle_window.clock_changed();
    native::private_timer_service_due(kernel, mock::now, {});
    expect(kernel.scheduler().earliest_deadline() == ~u64{0});
    expect(pending(kernel, g, 43) && take(kernel, g).timer == 0);
    // A relative CLOCK_REALTIME timer runs on the monotonic clock.
    itimerspec(spec, 0, 100 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    mock::epoch = {5000, 0};
    service(kernel, 20003 * ms);
    expect(!pending(kernel, g, 43));
    service(kernel, 20102 * ms);
    expect(pending(kernel, g, 43));
    // Without a wall clock a realtime-based timer waits; arming one reports the failure.
    take(kernel, g);
    itimerspec(spec, 0, 6000 * 1000 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 1, spec, 0}) == 0);
    mock::realtime_fail = true;
    service(kernel, 20200 * ms);
    expect(kernel.scheduler().earliest_deadline() == ~u64{0});
    expect(!pending(kernel, g, 43));
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 1, spec, 0}) < 0);
    mock::realtime_fail = false;
    mock::epoch = {5999, 990000000};
    sched::idle_window.clock_changed();
    native::private_timer_service_due(kernel, mock::now, {});
    mock::now = 20210 * ms - 1;
    quiet(kernel, g, 20210 * ms);
    mock::epoch = {6000, 0};
    service_due(kernel, 20210 * ms);
    expect(pending(kernel, g, 43) && take(kernel, g).timer == 0);
    retire(kernel, g);
}

void departed_target(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 29000 * ms;
    sigevent(0, 9, 4, static_cast<u32>(g.peer));
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
    itimerspec(spec, 0, ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    auto& target = thread(kernel, g.pid, g.peer);
    CHECK(native::retire_native_thread(target));
    target.native_active = false;
    CHECK(kernel.scheduler().exit_thread(g.pid, g.peer));
    service(kernel, 29001 * ms);
    expect(!kernel.scheduler().exit_pending(g.pid));
    expect(native::find_posix(native::find_timers(g.pid), 0)->stalled);
    retire(kernel, g);
}

void ignored_dequeue(Kernel& kernel, bool init)
{
    const auto g = create(kernel, init);
    auto& process = *kernel.scheduler().find(g.pid);
    auto& t = thread(kernel, g.pid, g.peer);
    for (auto& member : process.thread_records())
    {
        member.native_signal_mask.set(40);
    }
    action(kernel, g, 40, init ? 0 : 1);
    mock::now = 31000 * ms;
    sigevent(0, 40, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
    itimerspec(spec, ms, ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    service(kernel, 31001 * ms);
    expect(pending(kernel, g, 40));
    const auto dequeued = native::private_timer_counters().dequeued;
    mock::now = 31006 * ms;
    if (init)
    {
        t.native_signal_mask = {};
        expect(native::private_signal_deliver(kernel, process, t) && t.native_frame.pc == site);
    }
    else
    {
        CHECK(kernel.scheduler().activate_thread(g.pid, t.tid));
        put(scratch, 0);
        t.native_frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(Op::rt_sigsuspend);
        t.native_frame.registers[9] = scratch;
        t.native_frame.registers[10] = 8;
        t.syscall_pending = true;
        bool complete = true;
        i64 result{};
        expect(native::private_signal_call(kernel, process, t, complete, result) && !complete);
        expect(!native::private_signal_wait_complete(kernel, process, t, mock::now));
        expect(t.syscall_pending && t.wait_registration.active() && t.native_signal_mask == sched::SignalMask{});
        kernel.scheduler().put_prev(0);
    }
    expect(!pending(kernel, g, 40));
    expect(native::private_timer_counters().dequeued == dequeued + 1);
    expect(kernel.scheduler().earliest_deadline() == 31007 * ms);
    expect(call(kernel, g, g.pid, Op::timer_getoverrun, {0}) == 5);
    if (init)
    {
        native::release_process(kernel, g.pid);
    }
    else
    {
        retire(kernel, g);
    }
}

void lifecycle(Kernel& kernel)
{
    const auto g = create(kernel);
    mock::now = 30000 * ms;
    action(kernel, g, 44);
    itimerval(scratch, 0, 5000000);
    expect(call(kernel, g, g.pid, Op::setitimer, {0, scratch, 0}) == 0);
    sigevent(0, 44, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {1, event, id_out}) == 0);
    itimerspec(spec, 0, 1 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {0, 0, spec, 0}) == 0);
    service(kernel, 30001 * ms);
    expect(pending(kernel, g, 44));
    // exec deletes POSIX timers and their records; ITIMER_REAL survives.
    auto& process = *kernel.scheduler().find(g.pid);
    auto& leader = process.leader();
    native::private_signal_exec(
        kernel,
        process,
        native::private_signal_queue(leader),
        *native::private_signal_altstack(leader)
    );
    expect(native::runtime_status().ok() && !pending(kernel, g, 44));
    expect(call(kernel, g, g.pid, Op::timer_gettime, {0, old_spec}) == -22);
    expect(call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 80) == 4);
    // The id sequence continues after exec.
    expect(call(kernel, g, g.pid, Op::timer_create, {1, 0, id_out}) == 0 && get(id_out, 4) == 1);
    // Process retirement clears every timer.
    native::private_signal_retire(g.pid);
    expect(
        call(kernel, g, g.pid, Op::getitimer, {0, scratch + 64}) == 0 && get(scratch + 80) == 0
        && get(scratch + 88) == 0
    );
    expect(call(kernel, g, g.pid, Op::timer_gettime, {1, old_spec}) == -22);
    // Native processes do not take the Linux timer calls.
    process.resources().personality = sched::UserPersonality::native;
    i64 result = 0;
    expect(!native::private_timer_call(kernel, process, leader, result));
    process.resources().personality = sched::UserPersonality::linux;
    retire(kernel, g);
}

using Entry = sched::SchedulerState::UserEntry;
constexpr auto profile = lu::Profile::x86_64;
using Codec = lu::Codec<profile>;

u32 named_clock(u64 id, u32 which)
{
    return (~static_cast<u32>(id) << 3) | which;
}

void advertise(smp::CpuId cpu)
{
    smp::cpu_record(cpu).ipi_pending.store(0);
    smp::return_work[cpu].begin();
    expect(smp::return_work[cpu].try_user(cpu));
}

void kicked(smp::CpuId cpu, u32 reason = smp::ipi_kick)
{
    expect(smp::return_work[cpu].pending());
    if (cpu != smp::current_cpu())
    {
        expect((smp::cpu_record(cpu).ipi_pending.exchange(0) & reason) == reason);
    }
    expect(!smp::return_work[cpu].try_user(cpu));
}

void run_group(Kernel& kernel, Group g)
{
    auto& s = kernel.scheduler();
    smp::CpuId cpu = 0;
    for (auto& task : s.find(g.pid)->live_threads())
    {
        const smp::ScopedHostedCpu here{cpu};
        CHECK(s.activate_thread(g.pid, task.tid, cpu));
        s.account_user_mode(Entry::begin);
        advertise(cpu++);
    }
}

void end_group(Kernel& kernel, smp::CpuId count)
{
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        const smp::ScopedHostedCpu here{cpu};
        smp::return_work[cpu].leave_user();
        kernel.scheduler().account_user_mode(Entry::trapped);
        kernel.scheduler().put_prev(cpu);
    }
}

// Run the Linux adapter over the model's target-endian memory.
i64 linux_call(Kernel& kernel, Group g, u32 number, std::array<u64, 4> args, bool& done)
{
    auto& frame = thread(kernel, g.pid, g.pid).native_frame;
    frame.registers[14] = number;
    frame.registers[9] = args[0];
    frame.registers[10] = args[1];
    frame.registers[11] = args[2];
    frame.registers[5] = args[3];
    return user::linux_bootstrap::dispatch<profile>(
        kernel,
        g.pid,
        frame,
        done,
        [&](hw::Syscall request, bool& complete) { return native::dispatch(kernel, g.pid, request, complete); }
    );
}

void cpu_budgets(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto g = create(kernel, false, count);
    auto& process = *s.find(g.pid);
    for (u32 signal : {24, 26, 27, 40, 41})
    {
        action(kernel, g, signal);
    }
    // A fresh group consumes at most count ns per wall ns. The first
    // entry must have a finite budget even with no wall keys or peers.
    put(spec, 1);
    put(spec + 8, 3);
    bool done = true;
    expect(linux_call(kernel, g, *Codec::syscall_number(Op::prlimit64), {0, 0, spec}, done) == 0);
    itimerval(spec, 0, 500000);
    expect(call(kernel, g, g.pid, Op::setitimer, {1, spec}) == 0);
    itimerval(spec, 0, 750000);
    expect(call(kernel, g, g.pid, Op::setitimer, {2, spec}) == 0);
    sigevent(13, 40, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {2, event, id_out}) == 0);
    itimerspec(spec, 250 * ms, 250 * ms);
    expect(call(kernel, g, g.pid, Op::timer_settime, {get(id_out, 4), 0, spec}) == 0);
    sigevent(14, 41, 0);
    expect(call(kernel, g, g.pid, Op::timer_create, {3, event, id_out}) == 0);
    itimerspec(spec, 0, 125 * ms / count);
    expect(call(kernel, g, g.peer ? g.peer : g.pid, Op::timer_settime, {get(id_out, 4), 1, spec}) == 0);
    expect(s.earliest_deadline() == ~u64{0});
    const auto start = mock::now;
    run_group(kernel, g);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        const smp::ScopedHostedCpu here{cpu};
        expect(native::private_timer_cpu_deadline(kernel) == start + (cpu ? 250 : 125) * ms / count);
    }
    // Model the earliest one-shot. No timer may report an early expiry.
    mock::now = native::private_timer_cpu_deadline(kernel) - 1;
    native::private_timer_service_due(kernel, mock::now, {});
    expect(!pending(kernel, g, 41));
    ++mock::now;
    native::private_timer_service_due(kernel, mock::now, {});
    expect(take(kernel, g).signal == 41);
    mock::now = native::private_timer_cpu_deadline(kernel);
    expect(mock::now == start + 250 * ms / count);
    native::private_timer_service_due(kernel, mock::now, {});
    expect(pending(kernel, g, 40) && !pending(kernel, g, 26));
    mock::now = native::private_timer_cpu_deadline(kernel);
    expect(mock::now == start + 500 * ms / count);
    native::private_timer_service_due(kernel, mock::now, {});
    expect(take(kernel, g).signal == 26 && !pending(kernel, g, 27));
    mock::now = native::private_timer_cpu_deadline(kernel);
    expect(mock::now == start + 750 * ms / count);
    native::private_timer_service_due(kernel, mock::now, {});
    expect(take(kernel, g).signal == 27);
    auto occurrence = take(kernel, g);
    native::private_timer_preview(g.pid, occurrence);
    expect(occurrence.signal == 40 && occurrence.value == 13 && occurrence.overrun == 2);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        advertise(cpu);
    }
    native::private_timer_dequeued(g.pid, occurrence, true);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        kicked(cpu);
    }
    expect(call(kernel, g, g.pid, Op::timer_gettime, {0, old_spec}) == 0 && spec_value(old_spec) == 250 * ms);
    expect(call(kernel, g, g.pid, Op::timer_delete, {0}) == 0);
    for (u64 seconds : {1, 2, 3})
    {
        mock::now = native::private_timer_cpu_deadline(kernel);
        expect(mock::now == start + seconds * 1000 * ms / count);
        native::private_timer_service_due(kernel, mock::now, {});
        if (seconds != 3)
        {
            const auto info = take(kernel, g);
            expect(info.signal == 24 && info.code == 128 && native::SignalInfoCodec<profile>::frame_valid(info));
            expect(!s.pending_exit(g.pid));
        }
    }
    expect(s.pending_exit(g.pid) && s.pending_exit(g.pid)->signal == 9);
    end_group(kernel, count);
    expect(s.process_cpu_ns(process) == 3000 * ms);
    retire(kernel, g);
}

// Lower the limit from CPU 0 after a target has already used a second.
// On UP the target has parked. On SMP it is still in an unbounded entry.
void lower_limit(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto reader = create(kernel, false, 1);
    const auto worker = create(kernel, false, 1);
    thread(kernel, worker.pid, worker.pid).native_signal_mask.set(24);
    const smp::CpuId last = count - 1;
    {
        const smp::ScopedHostedCpu here{last};
        CHECK(s.activate_thread(worker.pid, worker.pid, last));
        s.account_user_mode(Entry::begin);
        advertise(last);
        mock::now += 1200 * ms;
        if (!last)
        {
            end_group(kernel, 1);
            CHECK(s.block_process(worker.pid));
        }
    }
    bool done = true;
    for (u64 hard : {2, 1})
    {
        if (last)
        {
            advertise(last);
        }
        put(spec, 1);
        put(spec + 8, hard);
        expect(linux_call(kernel, reader, *Codec::syscall_number(Op::prlimit64), {worker.pid, 0, spec}, done) == 0);
        if (last)
        {
            kicked(last);
        }
        expect(native::private_timer_review_pending(false));
        CHECK(native::service_deadlines(kernel));
        expect(pending(kernel, worker, 24));
        expect(s.pending_exit(worker.pid).has_value() == (hard == 1));
    }
    expect(s.pending_exit(worker.pid)->signal == 9);
    if (last)
    {
        const smp::ScopedHostedCpu here{last};
        s.account_user_mode(Entry::trapped);
        s.put_prev(last);
    }
    retire(kernel, worker);
    retire(kernel, reader);
}

void live_readers(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto g = create(kernel, false, count);
    const auto source = kernel_proc_source(kernel);
    const auto before = source.system(source.context);
    run_group(kernel, g);
    arch::x86::Shot shot{};
    shot.earlier(native::private_timer_cpu_deadline(kernel));
    expect(shot.delay(mock::now) == arch::x86::Shot::never);
    mock::now += 6000 * ms;
    bool done = true;
    expect(linux_call(kernel, g, *Codec::syscall_number(Op::sysinfo), {scratch}, done) == 0);
    const auto system = source.system(source.context);
    for (usize i = 0; i < system.load.size(); ++i)
    {
        expect(get(scratch + (i + 1) * 8) == (u64{system.load[i]} << 16) / 100);
    }
    expect(system.running == count && system.online_cpus == (1u << count) - 1);
    expect(system.load[0] && source.system(source.context).load == system.load);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        expect(system.times[cpu].user == before.times[cpu].user + 6000 * ms);
    }
    fs::ProcProcess stats{};
    expect(source.process(source.context, g.pid, stats));
    expect(stats.cpu_ns == count * 6000 * ms && !stats.system_ns);
    expect(source.task(source.context, g.pid, 0, stats) && stats.cpu_ns == 6000 * ms);
    using Usage = lu::UsageCodec<profile>;
    expect(linux_call(kernel, g, Usage::getrusage, {0, scratch}, done) == 0);
    expect(get(scratch) == count * 6u && !get(scratch + 16));
    expect(linux_call(kernel, g, Usage::times, {scratch}, done) >= 0 && get(scratch) == count * 600u);
    end_group(kernel, count);
    expect(s.cpu_usage(*s.find(g.pid), 0).user == count * 6000 * ms);
    retire(kernel, g);
}

void foreign_clock(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto reader = create(kernel, false, 1);
    const auto worker = create(kernel, false, 1);
    const smp::CpuId last = count - 1;
    const auto clock = named_clock(worker.pid, 1);
    CHECK(s.block_process(worker.pid));
    CHECK(s.activate_thread(reader.pid, reader.pid));
    action(kernel, reader, 42);
    sigevent(123, 42, 0);
    expect(call(kernel, reader, reader.pid, Op::timer_create, {clock, event, id_out}) == 0);
    itimerspec(spec, 0, 10 * ms);
    expect(call(kernel, reader, reader.pid, Op::timer_settime, {0, 0, spec}) == 0);
    auto& sleeper = thread(kernel, reader.pid, reader.pid);
    sleeper.syscall_pending = true;
    bool done = true;
    expect(
        linux_call(kernel, reader, *Codec::syscall_number(Op::clock_nanosleep), {clock, 0, spec + 16}, done) == 0
        && !done
    );
    const auto ticket = sleeper.wait_registration.ticket();
    s.put_prev(0);
    // Time on the wall never satisfies a CPU sleep or a foreign timer.
    mock::now += 1000 * ms;
    for (bool active : {false, true})
    {
        CHECK(native::service_deadlines(kernel));
        if (active && !last)
        {
            s.account_user_mode(Entry::trapped);
            s.put_prev(0);
        }
        const auto pick = s.pick(0);
        CHECK(pick && pick->ref.pid == reader.pid && pick->probed);
        {
            const native::SignalHold hold;
            expect(
                native::resume_interrupted_wait(kernel, pick->ref, mock::now, true) != native::InterruptedWait::failed
            );
        }
        expect(pending(kernel, reader, 42) == active && s.wait_pending(ticket) != active);
        if (!active)
        {
            s.put_prev(0);
            CHECK(s.set_runnable(worker.pid));
            {
                const smp::ScopedHostedCpu here{last};
                CHECK(s.activate_thread(worker.pid, worker.pid, last));
                s.account_user_mode(Entry::begin);
            }
            expect(s.earliest_deadline() == mock::now + 10 * ms);
            mock::now = s.earliest_deadline();
        }
    }
    expect(sleeper.wait_registration.completion() == sched::WaitCompletion::timeout);
    sleeper.native_deadline.cancel();
    sleeper.syscall_pending = false;
    expect(take(kernel, reader).value == 123);
    done = true;
    for (u32 kind : {0, 1, 2})
    {
        expect(
            linux_call(
                kernel,
                reader,
                *Codec::syscall_number(Op::clock_gettime),
                {named_clock(worker.pid, kind), scratch},
                done
            )
            == 0
        );
        expect(get(scratch) == 0 && get(scratch + 8) == 10 * ms);
    }
    if (last)
    {
        const smp::ScopedHostedCpu here{last};
        s.account_user_mode(Entry::trapped);
        s.put_prev(last);
    }
    s.put_prev(0);
    retire(kernel, worker);
    expect(!user::linux_bootstrap::cpu_time(s, reader.pid, clock));
    retire(kernel, reader);
}

void arrival(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto first = create(kernel, false, 1);
    const auto second = create(kernel, false, 1);
    const smp::CpuId cpu = count - 1;
    CHECK(s.block_process(second.pid));
    CHECK(s.set_cpu_affinity(first.pid, 1u << cpu) && s.set_cpu_affinity(second.pid, 1u << cpu));
    {
        const smp::ScopedHostedCpu here{cpu};
        CHECK(s.activate_thread(first.pid, first.pid, cpu));
        s.account_user_mode(Entry::begin);
        advertise(cpu);
        expect(native::private_timer_cpu_deadline(kernel) == ~u64{0});
    }
    mock::now += 60000 * ms;
    CHECK(s.set_runnable(second.pid));
    kicked(cpu, smp::ipi_reschedule);
    {
        const smp::ScopedHostedCpu here{cpu};
        mock::now += ms;
        s.account_user_mode(Entry::trapped);
        s.put_prev(cpu);
        const auto& old = thread(kernel, first.pid, first.pid);
        expect(old.cpu_ns == 60001 * ms && old.fair_lag_ns == static_cast<i64>(ms));
        const auto next = s.pick(cpu);
        CHECK(next && next->ref.pid == second.pid);
        mock::now += 10 * ms;
        s.put_prev(cpu);
        const auto again = s.pick(cpu);
        expect(again && again->ref.pid == first.pid);
        s.put_prev(cpu);
    }
    retire(kernel, first);
    retire(kernel, second);
}

void signal_suspend(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    const auto g = create(kernel, false, 1);
    auto& p = *s.find(g.pid);
    auto& t = p.leader();
    CHECK(s.set_cpu_affinity(g.pid, 1) && s.activate_thread(g.pid, g.pid));
    action(kernel, g, 10);
    put(scratch, 0);
    t.native_frame.registers[14] = *Codec::syscall_number(Op::rt_sigsuspend);
    t.native_frame.registers[9] = scratch;
    t.native_frame.registers[10] = 8;
    t.syscall_pending = true;
    bool complete = true;
    i64 result{};
    expect(native::private_signal_call(kernel, p, t, complete, result) && !complete);
    s.put_prev(0);
    expect(s.earliest_deadline() == ~u64{0} && !native::private_signal_wait_ready(kernel, p, t, mock::now));
    advertise(0);
    {
        const smp::ScopedHostedCpu here{static_cast<smp::CpuId>(count - 1)};
        expect(native::private_generate_signal(kernel, p, {{10}}) == native::JobSignalOutcome::accepted);
        kicked(0, smp::ipi_reschedule);
    }
    const auto picked = s.pick(0);
    CHECK(picked && picked->ref.pid == g.pid && picked->probed);
    expect(native::private_signal_wait_complete(kernel, p, t, mock::now));
    expect(!t.syscall_pending && t.native_frame.registers[14] == static_cast<u64>(-4));
    s.put_prev(0);
    retire(kernel, g);
}

void transitions(Kernel& kernel, smp::CpuId count)
{
    auto& s = kernel.scheduler();
    using Kind = sched::GroupTransition;
    // Use none for the separate vfork freeze path.
    for (auto kind : {Kind::exec, Kind::exit, Kind::none})
    {
        const auto g = create(kernel, false, count);
        run_group(kernel, g);
        s.account_user_mode(Entry::trapped);
        smp::return_work[0].leave_user();
        if (count > 1)
        {
            // At the first sample in the wait, let the signalled CPUs return.
            mock::clock_hook = []
            {
                auto& scheduler = native::runtime_kernel->scheduler();
                for (smp::CpuId cpu = 1; cpu < scheduler.cpu_count(); ++cpu)
                {
                    kicked(cpu);
                    const smp::ScopedHostedCpu here{cpu};
                    scheduler.account_user_mode(Entry::trapped);
                    scheduler.put_prev(cpu);
                }
            };
        }
        if (kind == Kind::none)
        {
            expect(native::freeze_vfork(s, g.pid, g.pid, true) == sched::SchedulerState::ClaimOutcome::claimed);
        }
        else
        {
            expect(native::quiesce_group(kernel, g.pid, g.pid, kind) == sched::QuiesceResult::quiesced);
        }
        expect(!mock::clock_hook && s.frozen(g.pid) && s.group_quiesced(g.pid, g.pid));
        if (kind != Kind::exit)
        {
            s.unfreeze(g.pid, g.pid);
            expect(!s.frozen(g.pid));
        }
        s.put_prev(0);
        retire(kernel, g);
    }
    const auto g = create(kernel, false, count);
    run_group(kernel, g);
    auto& p = *s.find(g.pid);
    expect(native::private_generate_signal(kernel, p, {{19}}) == native::JobSignalOutcome::accepted);
    expect(p.job_control().stopped);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        kicked(cpu);
    }
    end_group(kernel, count);
    expect(!s.pick(0));
    CHECK(s.continue_process(g.pid));
    run_group(kernel, g);
    expect(native::private_generate_signal(kernel, p, {{9}}) == native::JobSignalOutcome::accepted);
    expect(s.pending_exit(g.pid) && s.pending_exit(g.pid)->signal == 9);
    for (smp::CpuId cpu = 0; cpu < count; ++cpu)
    {
        kicked(cpu);
    }
    end_group(kernel, count);
    retire(kernel, g);
}

// The model stops at IPI publication. Only a simulated receiver closes
// its own user/idle window or retires its RCU membership.
void quiet_cpus(Kernel& kernel, smp::CpuId count)
{
    for (smp::CpuId cpu = 1; cpu < count; ++cpu)
    {
        native::runtime_step_active[cpu].store(true);
        smp::return_work[cpu].begin();
        smp::cpu_record(cpu).ipi_pending.store(0);
    }
    // The kick arrives before try_user. Its post must survive IPI service.
    const auto sender = smp::detail::ipi_sender;
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
    {
        kicked(cpu);
        native::runtime_step_active[cpu].store(false);
    };
    CHECK(native::wait_other_steps(kernel));
    expect(native::steps_closed.load());
    native::steps_drained_by = sched::no_cpu;
    native::steps_closed.store(false);
    smp::detail::ipi_sender = sender;

    for (smp::CpuId cpu = 1; cpu < count; ++cpu)
    {
        const smp::ScopedHostedCpu here{cpu};
        CHECK(smp::rcu_join());
    }
    for (auto mode : {smp::RcuMode::user, smp::RcuMode::idle})
    {
        for (smp::CpuId cpu = 1; cpu < count; ++cpu)
        {
            const smp::ScopedHostedCpu here{cpu};
            CHECK(smp::rcu_enter(mode));
        }
        static bool ran;
        ran = false;
        sched::RcuHead head{};
        advertise(0);
        {
            const smp::ScopedHostedCpu here{static_cast<smp::CpuId>(count - 1)};
            smp::call_rcu(head, [](auto*) { ran = true; });
            kicked(0);
        }
        expect(sched::kernel_tasks_pending());
        for (usize pass = 0; pass < 2; ++pass)
        {
            static_cast<void>(sched::run_kernel_tasks());
        }
        expect(ran);
        for (smp::CpuId cpu = 1; cpu < count; ++cpu)
        {
            const smp::ScopedHostedCpu here{cpu};
            smp::rcu_resume();
        }
    }
    auto& scheduler = kernel.scheduler();
    expect(!scheduler.offline_cpu(0));
    for (smp::CpuId cpu = 1; cpu < count; ++cpu)
    {
        advertise(0);
        {
            const smp::ScopedHostedCpu here{cpu};
            const auto request = smp::hotplug::submit(0, {.cpu = cpu, .pid = 99, .tid = 99, .count = 1});
            expect(request.armed && smp::hotplug::pending() == 1);
            kicked(0);
            smp::hotplug::abandon(0, 99, 99);
            advertise(cpu);
            smp::begin_user(0x1000, cpu);
        }
        CHECK(scheduler.offline_cpu(cpu));
        expect(smp::detail::request_park(cpu) & 1);
        kicked(cpu, smp::ipi_kick | smp::ipi_reschedule);
        expect(smp::rcu_participating(cpu));
        {
            const smp::ScopedHostedCpu here{cpu};
            smp::end_user(cpu);
            CHECK(smp::rcu_depart());
        }
        expect(!smp::rcu_participating(cpu));
        smp::cpu_record(cpu).state.store(static_cast<u8>(smp::CpuState::offline));
    }
}

void output_before_entry(Kernel& kernel)
{
    const auto g = create(kernel, false, 1);
    static bool reached;
    reached = false;
    mock::owned_hook = [](auto&, auto&, const auto&)
    {
        reached = true;
        expect(!native::emit_stages[0].size);
    };
    native::shared_capture.set_entry(native::enter_unlocked);
    native::emit("partial");
    expect(native::emit_stages[0].size != 0);
    static_cast<void>(native::step(kernel));
    expect(reached);
    native::shared_capture.set_entry(nullptr);
    mock::owned_hook = nullptr;
    retire(kernel, g);
    smp::return_work[0].begin();
    const auto line = kernel.record_oom({.pid = 123, .pages = 42});
    expect(smp::return_work[0].pending());
    const auto length = line.size();
    kernel.flush_oom_log();
    const auto file = kernel.vfs().read_file("/tmp/kernel.log");
    expect(file && file.value().size > length);
    const auto* bytes = reinterpret_cast<const char*>(file.value().data.data());
    expect(std::string_view{bytes, file.value().size}.find("killed pid=123 pages=42") != std::string_view::npos);
}

void tickless(Kernel& kernel)
{
    static_assert(smp::concurrent_locks);
    auto& s = kernel.scheduler();
    s.set_accounting_clock([]() noexcept -> u64 { return mock::now; });
    smp::detail::ipi_sender = [](smp::CpuId, u64) noexcept {};
    for (smp::CpuId count : {1, 2, 4})
    {
        mock::now += 100000 * ms;
        const auto mask = (1u << count) - 1;
        CHECK(s.configure_cpus(count) && s.set_online_cpus(mask));
        smp::detail::online.store(mask);
        smp::detail::started.store(mask);
        for (smp::CpuId cpu = 0; cpu < count; ++cpu)
        {
            smp::cpu_record(cpu).state.store(static_cast<u8>(smp::CpuState::online));
        }
        cpu_budgets(kernel, count);
        lower_limit(kernel, count);
        live_readers(kernel, count);
        foreign_clock(kernel, count);
        arrival(kernel, count);
        transitions(kernel, count);
        signal_suspend(kernel, count);
        output_before_entry(kernel);
        quiet_cpus(kernel, count);
        std::printf("CPU_CLOCKS_PASS scope=model cpus=%u\n", count);
    }
    smp::detail::ipi_sender = nullptr;
    smp::detail::online.store(1);
    smp::detail::started.store(1);
    CHECK(s.configure_cpus(1) && s.set_online_cpus(1));
    s.set_accounting_clock(nullptr);
}
} // namespace

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    idle_timers(kernel);
    itimer_real(kernel);
    cpu_timers(kernel);
    posix_timers(kernel);
    timer_id_wrap(kernel);
    secondary_dequeue(kernel);
    secondary_retry(kernel);
    stop_before_interrupt(kernel, false);
    stop_before_interrupt(kernel, true);
    interrupted_sleep(kernel);
    cancel_shared_alarm(kernel);
    job_timer_dequeue(kernel, true);
    job_timer_dequeue(kernel, false);
    realtime_timers(kernel);
    departed_target(kernel);
    lifecycle(kernel);
    ignored_dequeue(kernel, false);
    tickless(kernel);
    ignored_dequeue(kernel, true); // Leaves init resident.
    const auto counters = native::private_timer_counters();
    expect(counters.armed && counters.expired && counters.signalled && counters.dequeued && counters.retried);
    expect(native::entry_stacks.accounting().leased_slots == 0);
    std::printf("LINUX_TIMERS_PASS checks=%zu hosted=1 native=0\n", checks);
}
