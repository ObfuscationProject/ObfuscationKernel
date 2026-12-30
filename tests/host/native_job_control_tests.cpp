// Actual runtime signal generation, stop/continue, waits and orphans with
// hosted trap/mapping backends. Hosted evidence only; no guest execution.
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_PIPE_WRITE_SIGNAL_MODEL 1
#include "native_child_exit_runtime_fixture.hpp"
#include "native_pending_exit.hpp"
#include "ok/fs/procfs.hpp"

#include <algorithm>

#ifdef OK_NATIVE_COW_FORK
namespace ok::arch::execution
{
// The fixture uses the runtime's own mapping records as its translations.
Status remap(const AddressSpace& space, const PageMapping& mapping)
{
    return space.root && mapping.physical_address ? Status{} : Status::fault();
}

Status protect(const AddressSpace& space, MappingView mappings)
{
    return space.root && mappings.valid() ? Status{} : Status::fault();
}
} // namespace ok::arch::execution
#endif

namespace
{
using N = syscall::Number;
using Codec = native::SignalActionCodec<lu::Profile::x86_64>;
constexpr uptr status_at = hw::user_begin + 384, act_at = hw::user_begin + 448, old_at = hw::user_begin + 480;
constexpr uptr event_at = hw::user_begin + 576, spec_at = hw::user_begin + 640, id_at = hw::user_begin + 672;
constexpr u64 marker = 0x51ab1e;
usize native_calls{}, linux_calls{}, profiles{};

u64 negative(u64 group)
{
    return static_cast<u64>(-static_cast<i64>(group));
}

i64 native_call(Kernel& kernel, u64 pid, N number, std::array<uptr, 6> arguments)
{
    activate(kernel, pid, pid);
    bool complete = true;
    const auto result = native::dispatch(kernel, pid, {static_cast<uptr>(number), arguments}, complete);
    expect(complete);
    ++native_calls;
    return result;
}

i64 native_kill(Kernel& kernel, u64 sender, u64 selector, u64 signal)
{
    return native_call(kernel, sender, N::kill, {selector, signal});
}

i64 linux_call(
    Kernel& kernel,
    u64 pid,
    lu::Operation operation,
    std::array<u64, 4> a,
    std::source_location at = std::source_location::current()
)
{
    activate(kernel, pid, pid);
    auto frame = kernel.scheduler().find_thread(pid, pid)->native_frame;
    frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(operation);
    frame.registers[9] = a[0];
    frame.registers[10] = a[1];
    frame.registers[11] = a[2];
    frame.registers[5] = a[3];
    bool complete = true;
    i64 result = -999;
    if (operation == lu::Operation::wait4)
    {
        result = user::linux_bootstrap::dispatch<lu::Profile::x86_64>(
            kernel,
            pid,
            frame,
            complete,
            [&](hw::Syscall request, bool& done) { return native::dispatch(kernel, pid, request, done); }
        );
    }
    else
    {
        auto& thread = *kernel.scheduler().find_thread(pid, pid);
        const auto saved = thread.native_frame;
        thread.native_frame = frame;
        expect(native::private_signal_call(kernel, *kernel.scheduler().find(pid), thread, complete, result), at);
        thread.native_frame = saved;
    }
    expect(complete, at);
    ++linux_calls;
    return result;
}

i64 linux_kill(
    Kernel& kernel,
    u64 sender,
    u64 selector,
    u64 signal,
    std::source_location at = std::source_location::current()
)
{
    return linux_call(kernel, sender, lu::Operation::kill, {selector, signal}, at);
}

u32 status_word()
{
    u32 value = 0;
    for (usize i = 0; i < 4; ++i)
    {
        value |= std::to_integer<u32>(mock::memory[status_at - hw::user_begin + i]) << (8 * i);
    }
    return value;
}

void put64(uptr address, u64 value)
{
    for (usize i = 0; i < 8; ++i)
    {
        mock::memory[address - hw::user_begin + i] = static_cast<std::byte>(value >> (8 * i));
    }
}

// A one-shot POSIX timer of `pid` (x86_64 sigevent): `signal`, process-directed
// or to `tid`, armed TIMER_ABSTIME at 1 ns so the next service expires it.
u32 arm_timer(Kernel& kernel, u64 pid, u32 signal, u32 tid = 0)
{
    for (usize i = 0; i < 64; ++i)
    {
        mock::memory[event_at - hw::user_begin + i] = std::byte{};
    }
    put64(event_at, 0x77);
    put64(event_at + 8, signal | (u64{tid ? 4U : 0U} << 32));
    put64(event_at + 16, tid);
    expect(linux_call(kernel, pid, lu::Operation::timer_create, {1, event_at, id_at}) == 0);
    const auto id = static_cast<u32>(mock::memory[id_at - hw::user_begin]);
    put64(spec_at, 0);
    put64(spec_at + 8, 0);
    put64(spec_at + 16, 0);
    put64(spec_at + 24, 1);
    expect(linux_call(kernel, pid, lu::Operation::timer_settime, {id, 1, spec_at, 0}) == 0);
    return id;
}

void timer_service(Kernel& kernel)
{
    static_cast<void>(native::private_timer_service(kernel, 1000000));
    expect(native::runtime_status().ok());
}

u64 get64(uptr address)
{
    u64 value = 0;
    for (usize i = 0; i < 8; ++i)
    {
        value |= std::to_integer<u64>(mock::memory[address - hw::user_begin + i]) << (8 * i);
    }
    return value;
}

void grouped(Kernel& kernel, u64 parent, u64 child)
{
    CHECK(kernel.scheduler().set_process_group(parent, static_cast<i32>(child), static_cast<i32>(child)));
}

void handle(Kernel& kernel, u64 pid, u32 signal, u64 disposition = handler, u64 flags = 0)
{
    auto* entry = native::private_signal_table(kernel, pid)->find(signal);
    CHECK(entry);
    *entry = {};
    entry->handler = disposition;
    entry->flags = flags;
    if (disposition > 1)
    {
        entry->flags |= 0x04000004;
        entry->restorer = handler + 4;
    }
}

const sched::JobControlState& job(Kernel& kernel, u64 pid)
{
    return kernel.scheduler().find(pid)->job_control();
}

native::PrivateProcessQueue& shared(u64 pid)
{
    return native::private_signal_find(pid)->shared;
}

// The parent's pending SIGCHLD with its CLD code and status, consumed.
void expect_child_signal(u64 parent, u64 child, i32 code, i32 status)
{
    native::PrivateProcessQueue::Delivery ticket;
    expect(
        shared(parent).peek({}, ticket) && ticket.info.signal == sigchld && ticket.info.code == code
        && ticket.info.sender_pid == child && ticket.info.child_status == status
    );
    expect(shared(parent).consume(ticket));
}

void drain(u64 pid)
{
    native::PrivateProcessQueue::Delivery ticket;
    while (shared(pid).peek({}, ticket))
    {
        CHECK(shared(pid).consume(ticket));
    }
}

// Park in a wait that no signal interrupts and no continue completes (a VFS
// operation; a continue completes terminal waits so they re-run their job
// check, and a Linux terminal read entered through a syscall is interruptible).
sched::WaitTicket park(Kernel& kernel, u64 pid)
{
    activate(kernel, pid, pid);
    auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::vfs_operation, 0);
    CHECK(ticket);
    kernel.scheduler().find_thread(pid, pid)->syscall_pending = true;
    kernel.scheduler().settle_park(0, sched::WaitClass::none, false);
    return ticket.value();
}

void unpark(Kernel& kernel, u64 pid, sched::WaitTicket ticket)
{
    CHECK(kernel.scheduler().complete_wait(ticket, sched::WaitCompletion::ready));
    auto* thread = kernel.scheduler().find_thread(pid, pid);
    thread->syscall_pending = false;
    if (thread->state == sched::ProcessState::blocked)
    {
        thread->state = sched::ProcessState::runnable;
    }
}

template <lu::Profile P>
void numbering()
{
    using C = native::SignalActionCodec<P>;
    constexpr const auto& linux = user::job::linux_numbering<P>;
    static_assert(C::stop_signal == linux.stop && C::continue_signal == linux.cont && C::tstp_signal == linux.tstp);
    for (u32 signal :
         {u32{OK_SIGHUP},
          u32{OK_SIGINT},
          u32{OK_SIGCHLD},
          u32{OK_SIGCONT},
          u32{OK_SIGSTOP},
          u32{OK_SIGTSTP},
          u32{OK_SIGTTIN},
          u32{OK_SIGTTOU},
          u32{OK_SIGWINCH}})
    {
        const auto translated = user::job::translate(user::job::native, linux, signal);
        expect(translated && user::job::translate(linux, user::job::native, translated) == signal);
        expect(user::job::default_action(linux, translated) == user::job::default_action(user::job::native, signal));
    }
    expect(user::job::translate(user::job::native, linux, OK_SIGSTOP) == C::stop_signal);
    // MIPS EMT and generic STKFLT have no counterpart: kill gives EINVAL.
    if constexpr (P == lu::Profile::mips || P == lu::Profile::mips64)
    {
        expect(
            !user::job::translate(linux, user::job::native, 7) && !user::job::translate(user::job::native, linux, 16)
        );
    }
    ++profiles;
}

// Linux kill/tkill/group stop and continue, the mutual discards, waits on
// selectors 0 and -pgid, the stopped thread never entered, KILL while stopped.
void linux_stop_continue(Kernel& kernel)
{
    const auto parent = create(kernel);
    action(kernel, parent, handler);
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    kernel.scheduler().find_thread(child, child)->native_frame.registers[0] = marker;
    // TSTP stops at generation and the parent gets CLD_STOPPED.
    expect(linux_kill(kernel, parent, child, 20) == 0);
    expect(job(kernel, child).stopped && job(kernel, child).stop_signal == 20 && job(kernel, child).stop_report);
    expect(kernel.scheduler().stopped_processes() == 1 && !shared(child).pending_mask().contains(20));
    expect_child_signal(parent, child, 5, 20);
    // The stopped thread is never entered while the others run.
    native::started = true;
    usize entered = 0;
    for (unsigned i = 0; i < 6; ++i)
    {
        mock::last_frame = {};
        const auto entries = mock::entries;
        static_cast<void>(native::step(kernel));
        expect(native::runtime_status().ok());
        entered += mock::entries != entries;
        expect(mock::last_frame.registers[0] != marker);
    }
    expect(entered > 0);
    // Selector 0 is the parent's own group: the child left it.
    expect(linux_call(kernel, parent, lu::Operation::wait4, {0, status_at, 3, 0}) == -10);
    expect(
        linux_call(kernel, parent, lu::Operation::wait4, {negative(child), status_at, 3, 0}) == static_cast<i64>(child)
    );
    expect(status_word() == ((20U << 8) | 0x7f) && !job(kernel, child).stop_report && job(kernel, child).stopped);
    expect(linux_call(kernel, parent, lu::Operation::wait4, {negative(child), status_at, 3, 0}) == 0);
    // A blocked CONT continues anyway and stays queued; a stop then discards it.
    auto& thread = *kernel.scheduler().find_thread(child, child);
    thread.native_signal_mask.set(18);
    expect(linux_kill(kernel, parent, negative(child), 18) == 0);
    expect(!job(kernel, child).stopped && shared(child).pending_mask().contains(18));
    expect_child_signal(parent, child, 6, 18);
    expect(
        linux_call(kernel, parent, lu::Operation::wait4, {negative(child), status_at, 9, 0}) == static_cast<i64>(child)
    );
    expect(status_word() == 0xffffU && !job(kernel, child).continue_report);
    expect(linux_call(kernel, parent, lu::Operation::tkill, {child, 19}) == 0);
    expect(job(kernel, child).stopped && !shared(child).pending_mask().contains(18));
    expect_child_signal(parent, child, 5, 19);
    // A blocked TSTP stays pending while stopped; CONT discards it.
    thread.native_signal_mask = {};
    thread.native_signal_mask.set(20);
    expect(linux_kill(kernel, parent, child, 20) == 0 && shared(child).pending_mask().contains(20));
    expect(linux_kill(kernel, parent, child, 18) == 0 && !shared(child).pending_mask().contains(20));
    expect(!job(kernel, child).stopped);
    expect_child_signal(parent, child, 6, 18);
    // Ignored CONT still continues: stop through the group, continue with SIG_IGN.
    thread.native_signal_mask = {};
    expect(linux_kill(kernel, parent, negative(child), 19) == 0 && job(kernel, child).stopped);
    expect_child_signal(parent, child, 5, 19);
    handle(kernel, child, 18, 1);
    expect(linux_kill(kernel, parent, child, 18) == 0 && !job(kernel, child).stopped);
    expect_child_signal(parent, child, 6, 18);
    // The continued thread is entered again.
    bool resumed = false;
    for (unsigned i = 0; i < 6 && !resumed; ++i)
    {
        mock::last_frame = {};
        static_cast<void>(native::step(kernel));
        resumed = mock::last_frame.registers[0] == marker;
    }
    expect(resumed && native::runtime_status().ok());
    // A caught signal waits in the queue of a stopped process; KILL still acts.
    handle(kernel, child, 10);
    expect(linux_kill(kernel, parent, child, 19) == 0 && job(kernel, child).stopped);
    expect(linux_kill(kernel, parent, child, 10) == 0 && shared(child).pending_mask().contains(10));
    // A terminating default sent to a stopped process stays pending until the
    // continue (Linux wants_signal); the process stays stopped.
    expect(linux_kill(kernel, parent, child, 15) == 0 && !native::private_signal_find(child)->deferred_fatal);
    expect(shared(child).pending_mask().contains(15) && job(kernel, child).stopped);
    native::deliver_pending_exits(kernel);
    expect(job(kernel, child).stopped && kernel.scheduler().find(child)->state() != sched::ProcessState::zombie);
    expect(
        linux_call(kernel, parent, lu::Operation::wait4, {negative(child), status_at, 3, 0}) == static_cast<i64>(child)
    );
    expect(status_word() == ((19U << 8) | 0x7f));
    expect(linux_kill(kernel, parent, child, 9) == 0 && native::private_signal_find(child)->group_kill);
    native::deliver_pending_exits(kernel);
    expect(kernel.scheduler().find(child)->state() == sched::ProcessState::zombie);
    expect(kernel.scheduler().find(child)->wait_status() == 9 && kernel.scheduler().stopped_processes() == 0);
    expect(
        linux_call(kernel, parent, lu::Operation::wait4, {negative(child), status_at, 1, 0}) == static_cast<i64>(child)
    );
    expect(status_word() == 9 && !kernel.scheduler().find(child));
    drain(parent);
    release(kernel, parent);
}

// A terminating default held by a stopped process acts once it is continued.
void stopped_fatal(Kernel& kernel)
{
    const auto parent = create(kernel);
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    expect(linux_kill(kernel, parent, child, 19) == 0 && linux_kill(kernel, parent, child, 1) == 0);
    expect(job(kernel, child).stopped && shared(child).pending_mask().contains(1));
    expect(linux_kill(kernel, parent, child, 18) == 0 && !job(kernel, child).stopped);
    auto& process = *kernel.scheduler().find(child);
    expect(!native::private_signal_deliver(kernel, process, *kernel.scheduler().find_thread(child, child)));
    expect(process.state() == sched::ProcessState::zombie && process.wait_status() == 1);
    drain(parent);
    release(kernel, child);
    release(kernel, parent);
}

// SA_NOCLDSTOP, SIG_DFL and blocked SIGCHLD; a native parent waits without a signal.
void notifications(Kernel& kernel)
{
    const auto parent = create(kernel);
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    action(kernel, parent, handler, Codec::no_child_stop);
    expect(linux_kill(kernel, parent, child, 19) == 0 && job(kernel, child).stopped);
    expect(linux_kill(kernel, parent, child, 18) == 0 && !job(kernel, child).stopped);
    expect(!shared(parent).pending_mask().contains(sigchld));
    action(kernel, parent, 0);
    expect(linux_kill(kernel, parent, child, 19) == 0 && !shared(parent).pending_mask().contains(sigchld));
    kernel.scheduler().find_thread(parent, parent)->native_signal_mask.set(sigchld);
    expect(linux_kill(kernel, parent, child, 18) == 0);
    expect_child_signal(parent, child, 6, 18);
    kernel.scheduler().find_thread(parent, parent)->native_signal_mask = {};
    // A native parent gets no signal; native wait4 reports with OK_W* options.
    kernel.scheduler().find(parent)->resources().personality = sched::UserPersonality::native;
    expect(native_kill(kernel, parent, child, OK_SIGTSTP) == 0 && job(kernel, child).stopped);
    expect(!shared(parent).pending_mask().contains(sigchld));
    expect(native_call(kernel, parent, N::wait4, {child, status_at, 0x10, 0}) == -22);
    expect(native_call(kernel, parent, N::wait4, {0x80000000U, status_at, OK_WNOHANG, 0}) == -3);
    expect(native_call(kernel, parent, N::wait4, {child, status_at, OK_WNOHANG, 0}) == 0);
    expect(
        native_call(kernel, parent, N::wait4, {child, status_at, OK_WNOHANG | OK_WUNTRACED, 0})
        == static_cast<i64>(child)
    );
    expect(status_word() == ((20U << 8) | 0x7f));
    expect(native_kill(kernel, parent, child, OK_SIGCONT) == 0 && !job(kernel, child).stopped);
    expect(
        native_call(kernel, parent, N::wait4, {negative(child), status_at, OK_WNOHANG | OK_WCONTINUED, 0})
            == static_cast<i64>(child)
        && status_word() == 0xffffU
    );
    kernel.scheduler().find(parent)->resources().personality = sched::UserPersonality::linux;
    release(kernel, child);
    release(kernel, parent);
}

// Native recipients: every signal through kill and group kill, SIG_IGN through
// native rt_sigaction (inherited across fork), and its exact error order.
void native_dispositions(Kernel& kernel)
{
    const auto parent = create(kernel);
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    for (auto pid : {parent, child})
    {
        kernel.scheduler().find(pid)->resources().personality = sched::UserPersonality::native;
    }
    const auto sigaction = [&](u64 pid, u64 signal, uptr act, uptr old, u64 size = 8)
    { return native_call(kernel, pid, N::rt_sigaction, {signal, act, old, size}); };
    const auto set_act = [&](u64 handler_value, u64 flags = 0, u64 mask = 0)
    {
        put64(act_at, handler_value);
        put64(act_at + 8, flags);
        put64(act_at + 16, mask);
    };
    set_act(OK_SIG_IGN);
    expect(sigaction(child, OK_SIGTSTP, 1, 0, 4) == -22);    // sigsetsize first
    expect(sigaction(child, 0, hw::user_end - 8, 0) == -14); // then the act copy
    expect(sigaction(child, 0, act_at, 0) == -22 && sigaction(child, 65, act_at, 0) == -22);
    expect(sigaction(child, OK_SIGKILL, act_at, 0) == -22 && sigaction(child, OK_SIGSTOP, act_at, 0) == -22);
    expect(sigaction(child, OK_SIGKILL, 0, old_at) == 0 && get64(old_at) == OK_SIG_DFL);
    set_act(2);
    expect(sigaction(child, OK_SIGTSTP, act_at, 0) == -22);
    set_act(OK_SIG_IGN, 1);
    expect(sigaction(child, OK_SIGTSTP, act_at, 0) == -22);
    set_act(OK_SIG_IGN, 0, 1);
    expect(sigaction(child, OK_SIGTSTP, act_at, 0) == -22);
    set_act(OK_SIG_IGN);
    expect(sigaction(child, OK_SIGCHLD, act_at, 0) == -22);
    set_act(OK_SIG_DFL);
    expect(sigaction(child, OK_SIGCHLD, act_at, 0) == 0);
    // Commit happens before the oact fault.
    set_act(OK_SIG_IGN);
    mock::write_forbidden = old_at;
    expect(sigaction(child, OK_SIGTSTP, act_at, old_at) == -14);
    mock::write_forbidden = 0;
    expect(native::private_signal_table(kernel, child)->find(OK_SIGTSTP)->handler == OK_SIG_IGN);
    put64(old_at + 8, 7);
    expect(sigaction(child, OK_SIGTSTP, 0, old_at) == 0 && get64(old_at) == OK_SIG_IGN && get64(old_at + 8) == 0);
    // An ignored stop does nothing; the uncatchable stop and others act.
    expect(native_kill(kernel, parent, child, OK_SIGTSTP) == 0 && !job(kernel, child).stopped);
    expect(native_kill(kernel, parent, negative(child), OK_SIGSTOP) == 0 && job(kernel, child).stopped);
    expect(
        native_call(kernel, parent, N::wait4, {child, status_at, OK_WNOHANG | OK_WUNTRACED, 0})
            == static_cast<i64>(child)
        && status_word() == ((19U << 8) | 0x7f)
    );
    expect(native_kill(kernel, parent, negative(child), OK_SIGCONT) == 0 && !job(kernel, child).stopped);
    // SIG_IGN is inherited across fork.
    activate(kernel, child, child);
    const auto grandchild = fork(kernel, child);
    expect(native::private_signal_table(kernel, grandchild)->find(OK_SIGTSTP)->handler == OK_SIG_IGN);
    release(kernel, grandchild);
    // A native process has no SIGCHLD disposition: a default-ignored signal does nothing.
    expect(native_kill(kernel, parent, child, OK_SIGWINCH) == 0 && !native::private_signal_find(child)->deferred_fatal);
    // A terminating default is decided at generation; the first fatal wins. A
    // stopped process applies it only after SIGCONT.
    expect(native_kill(kernel, parent, child, OK_SIGSTOP) == 0 && job(kernel, child).stopped);
    expect(native_kill(kernel, parent, child, OK_SIGINT) == 0 && native_kill(kernel, parent, child, OK_SIGHUP) == 0);
    expect(native::private_signal_find(child)->deferred_fatal == OK_SIGINT);
    native::deliver_pending_exits(kernel);
    expect(job(kernel, child).stopped && kernel.scheduler().find(child)->state() != sched::ProcessState::zombie);
    expect(native_kill(kernel, parent, child, OK_SIGCONT) == 0 && !job(kernel, child).stopped);
    // A process condemned by a fatal signal no longer stops.
    expect(native_kill(kernel, parent, child, OK_SIGSTOP) == 0 && !job(kernel, child).stopped);
    native::deliver_pending_exits(kernel);
    expect(kernel.scheduler().find(child)->wait_status() == OK_SIGINT);
    expect(
        native_call(kernel, parent, N::wait4, {child, status_at, 0, 0}) == static_cast<i64>(child)
        && status_word() == OK_SIGINT
    );
    // tgkill of a native thread stays refused.
    kernel.scheduler().find(parent)->resources().personality = sched::UserPersonality::linux;
    const auto other = create(kernel);
    kernel.scheduler().find(other)->resources().personality = sched::UserPersonality::native;
    expect(linux_call(kernel, parent, lu::Operation::tkill, {other, 19}) == -95 && !job(kernel, other).stopped);
    // A Linux sender reaches a native recipient through the same core.
    expect(linux_kill(kernel, parent, other, 19) == 0 && job(kernel, other).stopped);
    expect(linux_kill(kernel, parent, other, 18) == 0 && !job(kernel, other).stopped);
    release(kernel, other);
    release(kernel, parent);
}

// Init (SIGNAL_UNKILLABLE) in Linux sig_ignored order: unblocked SIG_DFL
// terminating and stopping signals are dropped at generation from every
// sender, blocked ones are queued and dropped when dequeued.
void init_protection(Kernel& kernel, u64 init)
{
    const auto parent = create(kernel);
    expect(linux_kill(kernel, parent, init, 15) == 0 && linux_kill(kernel, parent, init, 19) == 0);
    expect(linux_kill(kernel, parent, init, 9) == 0 && linux_kill(kernel, parent, init, 20) == 0);
    const auto* state = native::private_signal_find(init);
    expect(!job(kernel, init).stopped && !state->group_kill && !state->deferred_fatal);
    expect(!state->shared.pending_mask().contains(15) && !state->shared.pending_mask().contains(20));
    expect(native_kill(kernel, parent, init, OK_SIGCONT) == -1);
    auto& process = *kernel.scheduler().find(init);
    auto& thread = *kernel.scheduler().find_thread(init, init);
    auto* queue = native::private_signal_queue(thread);
    // Blocked: queued (rt_sigpending sees it), then dropped by delivery.
    thread.native_signal_mask.set(15);
    expect(linux_kill(kernel, parent, init, 15) == 0 && state->shared.pending_mask().contains(15));
    thread.native_signal_mask = {};
    expect(native::private_signal_deliver(kernel, process, thread) && !state->shared.pending_mask().contains(15));
    // Queued while caught, delivered after a reset to SIG_DFL: dropped.
    handle(kernel, init, 10);
    expect(linux_kill(kernel, parent, init, 10) == 0 && state->shared.pending_mask().contains(10));
    handle(kernel, init, 10, 0);
    expect(native::private_signal_deliver(kernel, process, thread) && !state->shared.pending_mask().contains(10));
    // SIGSTOP is ignored but still discards a pending SIGCONT first.
    handle(kernel, init, 18);
    thread.native_signal_mask.set(18);
    expect(linux_kill(kernel, parent, init, 18) == 0 && state->shared.pending_mask().contains(18));
    expect(linux_kill(kernel, parent, init, 19) == 0 && !state->shared.pending_mask().contains(18));
    thread.native_signal_mask = {};
    handle(kernel, init, 18, 0);
    // A wait is never completed by a signal init drops (Linux restarts the
    // call); a caught signal still ends it, and once unblocked the other is
    // dropped by delivery.
    thread.native_signal_mask.set(15);
    expect(linux_kill(kernel, parent, init, 15) == 0 && state->shared.pending_mask().contains(15));
    put64(act_at, 0);
    activate(kernel, init, init);
    const auto saved = thread.native_frame;
    thread.native_frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(lu::Operation::rt_sigsuspend);
    thread.native_frame.registers[9] = act_at;
    thread.native_frame.registers[10] = 8;
    bool complete = true;
    i64 result = -999;
    thread.syscall_pending = true;
    expect(native::private_signal_call(kernel, process, thread, complete, result) && !complete && result == 0);
    const auto suspend_wait = kernel.scheduler().wait_snapshot(process, thread);
    expect(native::private_signal_admit_blocked(kernel, process, thread, suspend_wait));
    auto wrong = suspend_wait;
    ++wrong.ticket.generation;
    expect(!native::private_signal_admit_blocked(kernel, process, thread, wrong));
    expect(!native::private_signal_wait_ready(kernel, process, thread, 0));
    handle(kernel, init, 10);
    expect(linux_kill(kernel, parent, init, 10) == 0 && native::private_signal_wait_ready(kernel, process, thread, 0));
    static_cast<void>(native::private_signal_wait_complete(kernel, process, thread, 0));
    expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    thread.native_frame = saved;
    thread.native_signal_mask = {};
    handle(kernel, init, 10, 0);
    expect(state->shared.pending_mask().contains(15) && native::private_signal_deliver(kernel, process, thread));
    expect(!state->shared.pending_mask().contains(15) && process.state() != sched::ProcessState::zombie);
    // Thread-directed timers: SIGTERM and SIGKILL at SIG_DFL are dropped.
    for (u32 signal : {15U, 9U})
    {
        const auto id = arm_timer(kernel, init, signal, static_cast<u32>(init));
        timer_service(kernel);
        expect(!queue->pending_mask().contains(signal) && process.state() != sched::ProcessState::zombie);
        expect(linux_call(kernel, init, lu::Operation::timer_delete, {id}) == 0);
    }
    // SIGPIPE at SIG_DFL: init only sees EPIPE.
    activate(kernel, init, init);
    thread.syscall_pending = true;
    native::queue_pipe_sigpipe(kernel, process, init);
    thread.syscall_pending = false;
    expect(native::runtime_status().ok() && !queue->pending_mask().contains(13));
    expect(native::private_signal_deliver(kernel, process, thread) && process.state() != sched::ProcessState::zombie);
    // A TERM the leader blocks while another thread, parked, does not: queued,
    // never the complete_signal fatal shortcut, and dropped once dequeued.
    const auto helper = peer(kernel, init);
    activate(kernel, init, helper);
    auto wait = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::console_read, 0);
    CHECK(wait);
    auto& parked = *kernel.scheduler().find_thread(init, helper);
    parked.syscall_pending = true;
    thread.native_signal_mask.set(15);
    expect(
        linux_kill(kernel, parent, init, 15) == 0 && !state->deferred_fatal && state->shared.pending_mask().contains(15)
    );
    thread.native_signal_mask = {};
    expect(native::private_signal_deliver(kernel, process, thread) && !state->shared.pending_mask().contains(15));
    CHECK(kernel.scheduler().complete_wait(wait.value(), sched::WaitCompletion::ready));
    parked.syscall_pending = false;
    if (parked.state == sched::ProcessState::blocked)
    {
        parked.state = sched::ProcessState::runnable;
    }
    release(kernel, parent);
}

// Same-session SIGCONT and the orphaned-group TSTP drop.
void protections(Kernel& kernel)
{
    const auto parent = create(kernel);
    // SIGCONT crosses credentials inside the session only.
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    auto credentials = kernel.scheduler().find(child)->credentials();
    credentials.uid = credentials.euid = credentials.suid = 4321;
    CHECK(kernel.scheduler().set_credentials(child, credentials));
    expect(linux_kill(kernel, parent, child, 19) == 0 && job(kernel, child).stopped);
    credentials.uid = credentials.euid = credentials.suid = 1234;
    CHECK(kernel.scheduler().set_credentials(parent, credentials));
    expect(linux_kill(kernel, parent, child, 15) == -1 && linux_kill(kernel, parent, child, 18) == 0);
    expect(!job(kernel, child).stopped);
    // The same exception for native kill and tkill (send_directed_signal).
    const auto restop = [&]
    {
        auto root = credentials;
        root.uid = root.euid = root.suid = 0;
        CHECK(kernel.scheduler().set_credentials(parent, root));
        expect(linux_kill(kernel, parent, child, 19) == 0 && job(kernel, child).stopped);
        CHECK(kernel.scheduler().set_credentials(parent, credentials));
    };
    restop();
    expect(native_kill(kernel, parent, child, OK_SIGCONT) == 0 && !job(kernel, child).stopped);
    restop();
    expect(linux_call(kernel, parent, lu::Operation::tkill, {child, 18}) == 0 && !job(kernel, child).stopped);
    expect(linux_call(kernel, parent, lu::Operation::tkill, {child, 10}) == -1);
    drain(parent);
    expect(native_kill(kernel, parent, child, OK_SIGHUP) == -1);
    expect(linux_kill(kernel, parent, child, 19) == -1);
    const auto stranger = create(kernel);
    CHECK(kernel.scheduler().set_credentials(stranger, credentials));
    expect(linux_kill(kernel, stranger, child, 18) == -1 && native_kill(kernel, stranger, child, OK_SIGCONT) == -1);
    credentials.uid = credentials.euid = credentials.suid = 0;
    CHECK(kernel.scheduler().set_credentials(parent, credentials));
    // A process with no parent is an orphaned group: TSTP is dropped, STOP is not.
    expect(kernel.scheduler().process_group_orphaned(stranger) && native::private_group_orphaned(kernel, stranger));
    expect(!native::private_group_orphaned(kernel, child));
    expect(linux_kill(kernel, parent, stranger, 20) == 0 && !job(kernel, stranger).stopped);
    expect(native_kill(kernel, parent, stranger, OK_SIGTTIN) == 0 && !job(kernel, stranger).stopped);
    expect(!shared(stranger).pending_mask().contains(20));
    // Blocked, it stays pending (Linux drops it only at dequeue), then is dropped.
    auto& lone = *kernel.scheduler().find_thread(stranger, stranger);
    lone.native_signal_mask.set(20);
    expect(linux_kill(kernel, parent, stranger, 20) == 0 && shared(stranger).pending_mask().contains(20));
    lone.native_signal_mask = {};
    expect(native::private_signal_deliver(kernel, *kernel.scheduler().find(stranger), lone));
    expect(!job(kernel, stranger).stopped && !shared(stranger).pending_mask().contains(20));
    expect(linux_kill(kernel, parent, stranger, 19) == 0 && job(kernel, stranger).stopped);
    expect(linux_kill(kernel, parent, stranger, 18) == 0 && !job(kernel, stranger).stopped);
    // The TTY layer's ignored-or-blocked question takes native numbers.
    auto& thread = *kernel.scheduler().find_thread(child, child);
    expect(!native::private_signal_ignored_or_blocked(kernel, *kernel.scheduler().find(child), thread, OK_SIGTTOU));
    thread.native_signal_mask.set(22);
    expect(native::private_signal_ignored_or_blocked(kernel, *kernel.scheduler().find(child), thread, OK_SIGTTOU));
    thread.native_signal_mask = {};
    handle(kernel, child, 21, 1);
    expect(native::private_signal_ignored_or_blocked(kernel, *kernel.scheduler().find(child), thread, OK_SIGTTIN));
    release(kernel, stranger);
    release(kernel, child);
    release(kernel, parent);
}

// Exit of the process that held a stopped group: SIGHUP then SIGCONT.
void orphan_pass(Kernel& kernel, bool caught)
{
    const auto leader = create(kernel);
    const auto member = fork(kernel, leader);
    grouped(kernel, leader, member);
    if (caught)
    {
        handle(kernel, member, 1);
    }
    expect(!kernel.scheduler().process_group_orphaned(member));
    expect(linux_kill(kernel, leader, member, 19) == 0 && job(kernel, member).stopped);
    raw_exit(kernel, leader, leader, 0, true);
    expect(kernel.scheduler().find(member)->parent_pid() == sched::user_init_pid);
    expect(!job(kernel, member).stopped && job(kernel, member).continue_report);
    // HUP reached the stopped member first, so it waits in the queue (caught
    // or not) and acts after the continue.
    expect(shared(member).pending_mask().contains(1) && !native::private_signal_find(member)->deferred_fatal);
    if (!caught)
    {
        auto& process = *kernel.scheduler().find(member);
        expect(!native::private_signal_deliver(kernel, process, *kernel.scheduler().find_thread(member, member)));
        expect(process.wait_status() == 1);
    }
    release(kernel, member);
    CHECK(kernel.scheduler().reap_process(leader));
}

// Linux kill_orphaned_pgrp for the exiting process's own group: P leaves its
// group G, whose other member is P's stopped child S. G is orphaned when P's
// parent Q sits in another group of the session; a sibling S keeps it held.
void own_group_orphan(Kernel& kernel, bool child_member)
{
    const auto q = create(kernel);
    const auto p = fork(kernel, q);
    const auto s = fork(kernel, child_member ? p : q);
    CHECK(kernel.scheduler().set_process_group(p, 0, 0));
    CHECK(kernel.scheduler().set_process_group(child_member ? p : q, static_cast<i32>(s), static_cast<i32>(p)));
    handle(kernel, s, 1);
    expect(!kernel.scheduler().process_group_orphaned(p));
    expect(linux_kill(kernel, p, s, 19) == 0 && job(kernel, s).stopped);
    raw_exit(kernel, p, p, 0, true);
    if (child_member)
    {
        expect(kernel.scheduler().find(s)->parent_pid() == sched::user_init_pid);
        expect(!job(kernel, s).stopped && job(kernel, s).continue_report && shared(s).pending_mask().contains(1));
    }
    else
    {
        expect(job(kernel, s).stopped && !shared(s).pending_mask().contains(1));
    }
    CHECK(kernel.scheduler().reap_process(p));
    drain(q);
    release(kernel, s);
    release(kernel, q);
}

void already_orphaned(Kernel& kernel, u64 init)
{
    auto& scheduler = kernel.scheduler();
    const auto parent = fork(kernel, init);
    CHECK(scheduler.set_process_group(parent, 0, 0));
    const auto child = fork(kernel, parent);
    handle(kernel, child, 1);
    expect(scheduler.process_group_orphaned(parent));
    expect(linux_kill(kernel, parent, child, 19) == 0 && job(kernel, child).stopped);
    raw_exit(kernel, parent, parent, 0, true);
    expect(scheduler.find(child)->parent_pid() == init);
    expect(
        job(kernel, child).stopped && !job(kernel, child).continue_report && !shared(child).pending_mask().contains(1)
    );
    CHECK(scheduler.reap_process(parent));
    release(kernel, child);
    drain(init);
}

// kill(0, SIGTSTP): an orphaned group ignores it, a held one stops whole,
// and the send asks once which of the two it is.
void group_stop(Kernel& kernel, u64 init)
{
    auto& scheduler = kernel.scheduler();
    const auto shell = fork(kernel, init);
    CHECK(scheduler.set_process_group(shell, 0, 0));
    std::array<u64, 6> chain{};
    for (usize i = 0; i < chain.size(); ++i)
    {
        chain[i] = fork(kernel, i ? chain[i - 1] : shell);
    }
    expect(scheduler.process_group_orphaned(shell));
    expect(linux_kill(kernel, chain[2], 0, 20) == 0);
    for (auto pid : chain)
    {
        expect(!job(kernel, pid).stopped);
    }
    {
        const native::SignalHold signals;
        native::GroupStopScope outer;
        expect(outer.orphaned(kernel, shell));
        grouped(kernel, shell, chain[0]);
        expect(!scheduler.process_group_orphaned(chain[0]) && outer.orphaned(kernel, shell));
        native::GroupStopScope inner;
        expect(!inner.orphaned(kernel, chain[0]));
    }
    for (usize i = 1; i < chain.size(); ++i)
    {
        CHECK(scheduler.set_process_group(chain[i - 1], static_cast<i32>(chain[i]), static_cast<i32>(chain[0])));
    }
    expect(linux_kill(kernel, chain[2], 0, 20) == 0);
    for (auto pid : chain)
    {
        expect(job(kernel, pid).stopped);
    }
    expect(!job(kernel, shell).stopped);
    for (usize i = chain.size(); i--;)
    {
        release(kernel, chain[i]);
    }
    release(kernel, shell);
}

void many_orphan_groups(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto parent = create(kernel);
    std::array<u64, 48> members{};
    for (usize i = 0; i < members.size(); ++i)
    {
        const auto pid = members[i] = fork(kernel, parent);
        grouped(kernel, parent, pid);
        if (i % 3 == 0)
        {
            handle(kernel, pid, 1);
            CHECK(scheduler.stop_process(pid, 19));
        }
    }
    raw_exit(kernel, parent, parent, 0, true);
    for (usize i = 0; i < members.size(); ++i)
    {
        const auto pid = members[i];
        expect(!job(kernel, pid).stopped && job(kernel, pid).continue_report == (i % 3 == 0));
        expect(shared(pid).pending_mask().contains(1) == (i % 3 == 0));
    }
    CHECK(scheduler.stop_process(members.back(), 19));
    native::OrphanGroups groups{scheduler};
    expect(groups.take(members.back(), 0).size() == 1);
    expect(groups.take(members.back(), 0).empty());
    expect(groups.take(members.front(), 0).empty());
    CHECK(scheduler.stop_process(members.front(), 19));
    expect(groups.take(members.front(), 0).empty());
    for (auto pid : members)
    {
        release(kernel, pid);
    }
    CHECK(scheduler.reap_process(parent));
}

// A reader that bypasses task returns without ever contending.
template <class Read>
void under_task(Kernel& kernel, u64 pid, Read&& read)
{
    auto pin = kernel.scheduler().pin(pid);
    CHECK(pin);
    const auto count = [] { return smp::lock_stat_total(smp::LockStat::task, true); };
    const auto before = count();
    std::atomic<bool> held{}, done{};
    std::thread writer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            const sched::TaskGuard guard{*pin.slot()};
            held.store(true);
            while (!done.load() && count() == before)
            {
                std::this_thread::yield();
            }
        }
    );
    while (!held.load())
    {
        std::this_thread::yield();
    }
    read();
    done.store(true);
    writer.join();
    expect(count() > before);
}

void proc_readers(Kernel& kernel)
{
    const auto pid = create(kernel);
    const auto source = kernel_proc_source(kernel);
    fs::ProcProcess snapshot;
    const auto before = smp::lock_stat_total(smp::LockStat::mm, false);
    kernel.scheduler().find(pid)->set_command("/bin/reader", std::string_view("reader\0arg\0", 11));
    expect(smp::lock_stat_total(smp::LockStat::mm, false) > before);
    const auto published = smp::lock_stat_total(smp::LockStat::mm, false);
    expect(source.process(source.context, pid, snapshot));
    expect(
        snapshot.name.view() == "reader" && snapshot.command_line_size == 11
        && !std::memcmp(snapshot.command_line.data(), "reader\0arg\0", 11)
    );
    expect(snapshot.state == 'R' && snapshot.threads == 1 && snapshot.resident_pages == 1);
    expect(smp::lock_stat_total(smp::LockStat::mm, false) > published);
    under_task(kernel, pid, [&] { expect(source.system(source.context).running > 0); });
    // An offline CPU no longer has a cpuN line, but its switches still count.
    auto& scheduler = kernel.scheduler();
    const auto cpus = scheduler.cpu_count();
    const auto online = scheduler.online_cpus();
    CHECK(scheduler.configure_cpus(2) && scheduler.set_online_cpus(3));
    const auto switches = source.system(source.context).switches;
    {
        const smp::ScopedHostedCpu cpu{1};
        CHECK(scheduler.mark_on_cpu(pid, pid, 1));
        CHECK(scheduler.clear_on_cpu(pid, pid, 1));
    }
    CHECK(scheduler.offline_cpu(1));
    const auto offline = source.system(source.context);
    expect(!(offline.online_cpus & 2) && offline.switches == switches + 1);
    CHECK(scheduler.configure_cpus(cpus) && scheduler.set_online_cpus(online));
    // Publish between the reader reaching the table and acquiring it.
    activate(kernel, pid, pid);
    const auto child = scheduler.fork_process(pid, false);
    CHECK(child);
    fs::ProcSystem system;
    std::thread reader;
    {
        const sched::TaskTableLock::Guard guard{scheduler.task_table_lock()};
        const auto contended = [] { return smp::lock_stat_total(smp::LockStat::task_table, true); };
        const auto initial = contended();
        reader = std::thread(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                system = source.system(source.context);
            }
        );
        while (contended() == initial)
        {
            std::this_thread::yield();
        }
        CHECK(scheduler.publish_fork(pid, child.value()));
    }
    reader.join();
    expect(system.last_pid == child.value() && system.created_processes == scheduler.created_processes());
    release(kernel, child.value());
    CHECK(kernel.posix().activate(0));
    CHECK(kernel.scheduler().stop_process(pid, 19));
    expect(source.process(source.context, pid, snapshot) && snapshot.state == 'T');
    release(kernel, pid);
    expect(!source.process(source.context, pid, snapshot));
}

void unpublished_indexes(Kernel& kernel)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    const auto& thread = *kernel.scheduler().current_thread();
    const auto check = [&](auto& objects, auto& table, auto cancel)
    {
        const auto object = objects.create();
        CHECK(object);
        auto& wait = *objects.resolve(object.value()).value();
        wait.pid = pid;
        wait.tid = pid;
        auto& other = table[(thread.entry_stack.slot + 1) % table.size()];
        CHECK(!other.pid);
        // A slot in publication still has no PID. Its payload is opaque.
        other.object = object.value();
        cancel(object.value());
        expect(other.object == object.value());
        other = {};
    };
    // A pipe wait names its own slot. Another slot stays opaque even with its object.
    const auto check_pipe = [&](auto& objects, auto cancel)
    {
        const auto object = objects.create();
        CHECK(object);
        auto& wait = *objects.resolve(object.value()).value();
        wait.pid = pid;
        wait.tid = pid;
        wait.slot = thread.entry_stack.slot;
        wait.ticket = {.owner = pid, .thread = pid, .generation = 1};
        auto& other = native::pipe_slots[(thread.entry_stack.slot + 1) % native::pipe_slots.size()];
        CHECK(!other.pid);
        other.call.object = object.value();
        cancel(object.value());
        expect(other.call.object == object.value());
        other.call = {};
    };
    check_pipe(native::pipe_read_objects, [&](auto object) { native::cancel_pipe_read(kernel, object); });
    check_pipe(native::pipe_write_objects, [&](auto object) { native::cancel_pipe_write(kernel, object); });
    check(native::pty_wait_objects, native::pty_waits, [&](auto object) { native::cancel_pty_wait(kernel, object); });
    check(
        native::child_wait_objects,
        native::child_waits,
        [&](auto object) { native::cancel_child_wait(kernel, object); }
    );
    release(kernel, pid);
}

void task_locked_readers(Kernel& kernel)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& s = kernel.scheduler();
    auto& process = *s.find(pid);
    auto& thread = process.leader();
    under_task(kernel, pid, [&] { expect(s.find_thread_by_tid(pid) == &thread); });
    thread.syscall_pending = true;
    const auto udp = s.register_current_wait(sched::ThreadWaitReason::udp_receive, 1);
    CHECK(udp);
    native::UdpReceiveQueue queue{};
    CHECK(queue.enlist(s, udp.value()));
    s.cancel_current_wait(udp.value());
    const auto poll = s.register_current_wait(sched::ThreadWaitReason::poll, 0);
    CHECK(poll);
    under_task(
        kernel,
        pid,
        [&]
        {
            queue.notify(
                s,
                [](auto)
                {
                    CHECK(false);
                    return true;
                }
            );
        }
    );
    CHECK(queue.tickets == decltype(queue.tickets){} && s.wait_pending(poll.value()));
    CHECK(queue.enlist(s, poll.value()));
    under_task(
        kernel,
        pid,
        [&]
        {
            native::PosixTimer timer{};
            timer.thread = pid;
            expect(!native::target_gone(kernel, pid, timer));
        }
    );
    under_task(
        kernel,
        pid,
        [&] { expect(!native::private_sleep_signal_ready(kernel, process, thread, s.wait_snapshot(process, thread))); }
    );
    auto object = native::poll_objects.create();
    CHECK(object);
    auto& wait = *native::poll_objects.resolve(object.value()).value();
    wait.pid = pid;
    wait.tid = pid;
    wait.ticket = poll.value();
    wait.unwatched = true;
    auto* slot = native::lease_wait_slot(native::poll_waits, thread);
    CHECK(slot);
    *slot = {pid, pid, object.value()};
    under_task(kernel, pid, [&] { native::audit_probed_poll(kernel, {pid, pid}); });
    CHECK(s.wait_pending(poll.value()));
    native::cancel_poll(kernel, object.value());
    CHECK(s.resume_current(0));
    const auto replacement = s.register_current_wait(sched::ThreadWaitReason::udp_receive, 2);
    CHECK(replacement);
    under_task(kernel, pid, [&] { CHECK(queue.enlist(s, replacement.value())); });
    CHECK(queue.tickets.front() == replacement.value());
    s.cancel_current_wait(replacement.value());
    release(kernel, pid);
}

void udp_membership_gate()
{
    const auto holds = [] { return smp::lock_stat_total(smp::LockStat::net_stack, false); };
    const auto before = holds();
    expect(!native::linux_udp_receive_object(1, 1).pool);
    const auto lookup = holds();
    expect(lookup > before);
    CHECK(native::prepare_linux_udp_receives_for_exec(1));
    expect(holds() > lookup);
}

void provisional_default(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    for (unsigned mode = 0; mode < 6; ++mode)
    {
        const auto pid = create(kernel);
        auto& process = *scheduler.find(pid);
        const auto sibling = mode == 1 || mode == 2 || mode == 5 ? peer(kernel, pid) : 0;
        activate(kernel, pid, pid);
        auto& thread = process.leader();
        thread.syscall_pending = true;
        if (mode == 3)
        {
            thread.native_signal_mask.set(15);
        }
        const auto fd = native::desktop_eventfd(kernel, pid, 0, false, false, false);
        CHECK(fd >= 0);
        const auto id = process.fd_table().entry(fd)->description;
        CHECK(scheduler.eventfd_read(id, true).status().code() == StatusCode::would_block);
        const auto ticket = thread.wait_registration.ticket();
        std::thread sender(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                if (mode == 4)
                {
                    CHECK(scheduler.stop_process(pid, 19));
                }
                CHECK(
                    native::private_generate_signal(kernel, process, {{15}, pid, mode == 2})
                    == native::JobSignalOutcome::accepted
                );
            }
        );
        sender.join();
        expect(!scheduler.exit_pending(pid));
        {
            native::StepLock lock;
            native::settle_park(kernel, lock, 0);
        }
        expect(thread.wait_class == sched::WaitClass::none);
        expect(scheduler.exit_pending(pid) == (mode == 0 || mode == 2));
        native::private_jobctl_settle(kernel);
        expect(scheduler.exit_pending(pid) == (mode == 0 || mode == 2));
        if (mode == 3)
        {
            for (const auto slot : native::settle_slots.indices())
            {
                expect(slot != process.process_slot());
            }
        }
        if (mode == 1 || mode == 5)
        {
            if (mode == 1)
            {
                raw_exit(kernel, pid, sibling, 0);
            }
            else
            {
                scheduler.find_thread(pid, sibling)->native_signal_mask.set(15);
            }
            native::private_jobctl_settle(kernel);
            const auto exit = scheduler.pending_exit(pid);
            expect(exit && exit->signal == 15);
        }
        if (mode == 4)
        {
            static_cast<void>(native::private_generate_signal(kernel, process, {{18}}));
            expect(scheduler.exit_pending(pid));
        }
        native::forget_pending_exit(kernel, pid);
        unpark(kernel, pid, ticket);
        release(kernel, pid);
    }
}

void signal_during_arm(Kernel& kernel)
{
    const auto pid = create(kernel);
    handle(kernel, pid, 1);
    activate(kernel, pid, pid);
    auto& scheduler = kernel.scheduler();
    const auto ticket = scheduler.register_current_wait(sched::ThreadWaitReason::pipe_read, 0);
    CHECK(ticket);
    auto* thread = scheduler.current_thread();
    thread->syscall_pending = true;
    // The caller has not published a continuation yet.
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::sent);
    expect(thread->probe && shared(pid).pending_mask().contains(1));
    scheduler.settle_park(0, sched::WaitClass::interruptible, false);
    // READY between directed lookup and admission must still admit the signal.
    const auto admit = [&](const auto& process, const auto& target, i32 signal, const auto& wait)
    {
        CHECK(wait.ticket == ticket.value());
        unpark(kernel, pid, ticket.value());
        return native::private_jobctl_admit_blocked(kernel, process, target, signal, wait);
    };
    const auto deliver = [](auto&, auto&, auto) -> i64 { return 0; };
    expect(
        user::send_directed_signal<
            lu::Profile::x86_64>(scheduler, *scheduler.find(pid), false, {pid, pid, 1}, deliver, admit)
        == 0
    );
    expect(!thread->wait_registration.active());
    drain(pid);
    release(kernel, pid);
}

// A blocked prefix must not consume every retry pass.
void retry_budget(Kernel& kernel)
{
    struct Waiter
    {
        u64 pid;
        sched::WaitTicket ticket;
    };

    std::array<Waiter, 6> waits{};
    constexpr std::array<u32, 3> signals{OK_SIGHUP, OK_SIGINT, OK_SIGQUIT};
    for (auto& waiter : waits)
    {
        waiter.pid = create(kernel);
        waiter.ticket = park(kernel, waiter.pid);
        for (auto signal : signals)
        {
            handle(kernel, waiter.pid, signal);
            expect(native::send_kernel_process_signal(kernel, waiter.pid, signal) == native::KernelSignalSend::owed);
        }
    }
    std::sort(
        waits.begin(),
        waits.end(),
        [&](auto a, auto b) { return kernel.scheduler().slot_of(a.pid) < kernel.scheduler().slot_of(b.pid); }
    );
    auto resume = [&](usize first, usize end)
    {
        for (auto i = first; i < end; ++i)
        {
            unpark(kernel, waits[i].pid, waits[i].ticket);
        }
    };
    auto pass = [&]
    {
        expect(!native::private_jobctl_service(kernel));
        usize count{};
        for (const auto& waiter : waits)
        {
            for (auto signal : signals)
            {
                count += shared(waiter.pid).pending_mask().contains(signal);
            }
        }
        return count;
    };
    resume(3, 6);
    // Nine signals still blocked, nine ready. Split a slot across passes.
    expect(pass() == 0);
    expect(pass() == 7);
    expect(pass() == 9);
    resume(0, 3);
    expect(pass() == 17);
    expect(pass() == 18);
    for (const auto& waiter : waits)
    {
        drain(waiter.pid);
        release(kernel, waiter.pid);
    }
}

// Kernel senders: a caught signal no thread can take is owed and drained once
// a wait completes; SIG_IGN, CONT, pid-slot reuse and an exec into another
// personality drop it, a same-personality exec keeps it.
void owed(Kernel& kernel)
{
    const auto pid = create(kernel);
    handle(kernel, pid, 1);
    handle(kernel, pid, 20);
    handle(kernel, pid, 2);
    // The owner can win the race with the housekeeping cursor. A repeated
    // post while it was uninterruptible must not create a second occurrence.
    auto ticket = park(kernel, pid);
    auto& process = *kernel.scheduler().find(pid);
    for (unsigned i = 0; i < 2; ++i)
    {
        const smp::ScopedHostedCpu remote{1};
        expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    }
    expect(native::private_jobctl_owed(process.process_slot()) && !shared(pid).pending_mask().contains(1));
    native::private_jobctl_retry(kernel, process);
    expect(native::private_jobctl_owed(process.process_slot()) && !process.leader().probe);
    unpark(kernel, pid, ticket);
    native::private_jobctl_retry(kernel, process);
    expect(!native::private_jobctl_owed(process.process_slot()) && shared(pid).pending_mask().contains(1));
    drain(pid);
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // Several owed signals all drain in one pass.
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGINT) == native::KernelSignalSend::owed);
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel));
    expect(shared(pid).pending_mask().contains(1) && shared(pid).pending_mask().contains(2));
    drain(pid);
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // A signal still without a taker stays owed while the others drain.
    const auto helper = peer(kernel, pid);
    auto& other = *kernel.scheduler().find_thread(pid, helper);
    other.native_signal_mask.set(1);
    other.native_signal_mask.set(2);
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGINT) == native::KernelSignalSend::owed);
    other.native_signal_mask = {};
    other.native_signal_mask.set(2);
    expect(!native::private_jobctl_service(kernel));
    expect(shared(pid).pending_mask().contains(1) && !shared(pid).pending_mask().contains(2));
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel) && shared(pid).pending_mask().contains(2));
    drain(pid);
    // The helper blocks every signal used below from here on.
    other.native_signal_mask.set(1);
    other.native_signal_mask.set(20);
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    // A caught stop acted at generation, so it is queued rather than owed.
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGTSTP) == native::KernelSignalSend::sent);
    expect(!shared(pid).pending_mask().contains(1) && shared(pid).pending_mask().contains(20));
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // CONT discards the queued TSTP; SIGCONT itself is ignored by default.
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGCONT) == native::KernelSignalSend::ignored);
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel));
    native::PrivateProcessQueue::Delivery delivered;
    expect(shared(pid).peek({}, delivered) && delivered.info == sched::PendingSignalInfo{1, 128, 0, 0});
    expect(!shared(pid).pending_mask().contains(20));
    drain(pid);
    // SIG_IGN through rt_sigaction drops an owed signal.
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    sched::SignalAction ignored{};
    ignored.handler = 1;
    const auto bytes = Codec::encode(ignored);
    std::memcpy(mock::memory.data() + act_at - hw::user_begin, bytes.data(), bytes.size());
    unpark(kernel, pid, ticket);
    expect(linux_call(kernel, pid, lu::Operation::rt_sigaction, {1, act_at, 0, 8}) == 0);
    handle(kernel, pid, 1);
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // A new signal epoch (the pid slot reused) drops it as well.
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    ++native::private_signal_find(pid)->epoch;
    static_cast<void>(native::private_jobctl_service(kernel));
    --native::private_signal_find(pid)->epoch;
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // The exec hook: a same-personality exec keeps it (Linux shared pending)...
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    native::private_jobctl_exec(kernel, process, sched::UserPersonality::linux);
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel) && shared(pid).pending_mask().contains(1));
    drain(pid);
    // ...and an exec into the native personality drops it, and resets an
    // inherited SIGCHLD SIG_IGN that the native contract refuses.
    ticket = park(kernel, pid);
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    handle(kernel, pid, sigchld, 1);
    handle(kernel, pid, 2, 1);
    process.resources().personality = sched::UserPersonality::native;
    native::private_jobctl_exec(kernel, process, sched::UserPersonality::linux);
    unpark(kernel, pid, ticket);
    expect(native_call(kernel, pid, N::rt_sigaction, {OK_SIGCHLD, 0, old_at, 8}) == 0 && get64(old_at) == OK_SIG_DFL);
    expect(native_call(kernel, pid, N::rt_sigaction, {OK_SIGINT, 0, old_at, 8}) == 0 && get64(old_at) == OK_SIG_IGN);
    process.resources().personality = sched::UserPersonality::linux;
    handle(kernel, pid, 2, 0);
    expect(!native::private_jobctl_service(kernel) && !shared(pid).pending_mask().contains(1));
    // A user signal stays pending without disturbing the wait.
    ticket = park(kernel, pid);
    const auto sender = create(kernel);
    expect(linux_kill(kernel, sender, pid, 1) == 0 && shared(pid).pending_mask().contains(1));
    drain(pid);
    release(kernel, sender);
    // Group form: counts per member.
    const auto group = native::send_kernel_group_signal(kernel, pid, OK_SIGHUP);
    expect(group.matched == 1 && group.owed == 1 && !group.sent);
    expect(native::send_kernel_group_signal(kernel, pid, OK_SIGWINCH).ignored == 1);
    unpark(kernel, pid, ticket);
    expect(!native::private_jobctl_service(kernel) && shared(pid).pending_mask().contains(1));
    drain(pid);
    expect(native::send_kernel_process_signal(kernel, 0x7ffffff0, OK_SIGHUP) == native::KernelSignalSend::departed);
    release(kernel, pid);
}

// A caught CONT or stop has acted at generation (discards, continue), so a
// user sender gets 0 and the signal is queued, even when no thread can take
// it now. Other caught signals wait for normal completion.
void acted_not_refused(Kernel& kernel)
{
    const auto pid = create(kernel), sender = create(kernel);
    handle(kernel, pid, 1);
    handle(kernel, pid, 18);
    handle(kernel, pid, 20);
    const auto ticket = park(kernel, pid);
    expect(linux_kill(kernel, sender, pid, 19) == 0 && job(kernel, pid).stopped);
    expect(linux_kill(kernel, sender, pid, 18) == 0 && !job(kernel, pid).stopped && job(kernel, pid).continue_report);
    expect(shared(pid).pending_mask().contains(18));
    expect(linux_kill(kernel, sender, pid, 20) == 0 && shared(pid).pending_mask().contains(20));
    expect(!shared(pid).pending_mask().contains(18));
    expect(linux_call(kernel, sender, lu::Operation::tkill, {pid, 18}) == 0);
    expect(
        !shared(pid).pending_mask().contains(20)
        && native::private_signal_queue(*kernel.scheduler().find_thread(pid, pid))->pending_mask().contains(18)
    );
    expect(linux_kill(kernel, sender, negative(pid), 18) == 0 && shared(pid).pending_mask().contains(18));
    expect(linux_kill(kernel, sender, pid, 1) == 0 && shared(pid).pending_mask().contains(1));
    expect(linux_call(kernel, sender, lu::Operation::tgkill, {pid, pid, 1}) == 0);
    expect(native::private_signal_queue(*kernel.scheduler().find_thread(pid, pid))->pending_mask().contains(1));
    unpark(kernel, pid, ticket);
    release(kernel, sender);
    release(kernel, pid);
}

// A timer retry neither repeats its CONT side effects nor survives the
// opposite stop, which flushes the record Linux queued at expiry.
void timer_retry(Kernel& kernel)
{
    const auto pid = create(kernel), sender = create(kernel);
    handle(kernel, pid, 18);
    const auto id = arm_timer(kernel, pid, 18);
    const auto ticket = park(kernel, pid);
    expect(linux_kill(kernel, sender, pid, 19) == 0 && linux_kill(kernel, sender, pid, 18) == 0);
    expect(!job(kernel, pid).stopped && shared(pid).pending_mask().contains(18));
    // The expiry coalesces with the pending CONT and stays owed to its timer.
    timer_service(kernel);
    expect(native::private_timer_counters().retried > 0);
    expect(linux_kill(kernel, sender, pid, 19) == 0 && job(kernel, pid).stopped);
    expect(!shared(pid).pending_mask().contains(18));
    for (unsigned i = 0; i < 3; ++i)
    {
        timer_service(kernel);
    }
    expect(job(kernel, pid).stopped && !shared(pid).pending_mask().contains(18));
    expect(linux_kill(kernel, sender, pid, 18) == 0);
    unpark(kernel, pid, ticket);
    drain(pid);
    expect(linux_call(kernel, pid, lu::Operation::timer_delete, {id}) == 0);
    release(kernel, sender);
    release(kernel, pid);
}

// A fatal default the owed drain decides in a step sets the group's pending
// exit (spec 4.8): the group's next picked thread applies it before it is
// entered again.
void same_step_fatal(Kernel& kernel)
{
    const auto parent = create(kernel), pid = fork(kernel, parent);
    handle(kernel, pid, 1);
    const auto helper = peer(kernel, pid);
    kernel.scheduler().find_thread(pid, helper)->native_signal_mask.set(1);
    static_cast<void>(park(kernel, pid));
    expect(native::send_kernel_process_signal(kernel, pid, OK_SIGHUP) == native::KernelSignalSend::owed);
    handle(kernel, pid, 1, 0);
    native::started = true;
    static_cast<void>(native::step(kernel));
    expect(native::runtime_status().ok() && kernel.scheduler().exit_pending(pid));
    for (usize step = 0; step < 8 && kernel.scheduler().find(pid)->state() != sched::ProcessState::zombie; ++step)
    {
        static_cast<void>(native::step(kernel));
    }
    expect(native::runtime_status().ok());
    expect(kernel.scheduler().find(pid)->state() == sched::ProcessState::zombie);
    expect(kernel.scheduler().find(pid)->wait_status() == 1);
    release(kernel, pid);
    drain(parent);
    release(kernel, parent);
}

// A group stop wins the signal gate before the trapped fork gets the kernel lock.
void stopped_fork(
    Kernel& kernel,
    lu::Operation operation,
    u32 signal,
    u32 flags = 0,
    uptr stack = 0,
    bool queued = false
)
{
    const auto shell = create(kernel), pid = fork(kernel, shell);
    grouped(kernel, shell, pid);
    CHECK(kernel.posix().activate(0));
    auto& process = *kernel.scheduler().find(pid);
    auto& caller = process.leader();
    auto& registers = caller.native_frame.registers;
    registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(operation);
    registers[9] = flags;
    registers[10] = stack;
    caller.native_frame.pc = site + 2;
    mock::memory[site - hw::user_begin] = std::byte{0x0f};
    mock::memory[site - hw::user_begin + 1] = std::byte{0x05};
    static u64 group;
    static u32 stop;
    group = pid;
    stop = signal;
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&)
    {
        if (native::runtime_kernel->scheduler().current_pid() == group)
        {
            expect(native::send_kernel_group_signal(*native::runtime_kernel, group, stop).sent == 1);
        }
    };
    const auto spaces = mock::space_generation;
    mock::entry_trap = hw::Trap{hw::TrapKind::syscall, 256};
    for (unsigned i = 0; i < 12 && !job(kernel, pid).stopped; ++i)
    {
        CHECK(native::step(kernel));
    }
    mock::owned_hook = nullptr;
    mock::entry_trap = hw::Trap{hw::TrapKind::timer};
    expect(job(kernel, pid).stopped);
    expect(process.children().empty() && caller.syscall_pending && mock::space_generation == spaces);
    expect(user::linux_bootstrap::take_vfork_stack() == 0);
    const auto picks = caller.dispatch_count;
    for (unsigned i = 0; i < 12; ++i)
    {
        CHECK(native::step(kernel));
    }
    expect(caller.dispatch_count == picks && caller.syscall_pending && process.children().empty());
    if (queued)
    {
        handle(kernel, pid, 10);
        expect(linux_kill(kernel, shell, pid, 10) == 0);
        expect(linux_kill(kernel, shell, pid, 18) == 0);
        expect(linux_kill(kernel, shell, negative(pid), 19) == 0);
        expect(!job(kernel, pid).stopped && shared(pid).pending_mask().contains(19));
        CHECK(kernel.posix().activate(0));
        for (unsigned i = 0; i < 12 && !job(kernel, pid).stopped; ++i)
        {
            CHECK(native::step(kernel));
            expect(process.children().empty() && mock::space_generation == spaces);
        }
        expect(job(kernel, pid).stopped && !caller.syscall_pending && caller.native_frame.pc == handler);
        expect(!shared(pid).pending_mask().contains(10) && !shared(pid).pending_mask().contains(19));
    }
    expect(native::send_kernel_group_signal(kernel, pid, OK_SIGCONT).matched == 1);
    if (queued)
    {
        caller.native_frame.sp += 8;
        registers[14] = 15;
        bool complete = true;
        i64 result = -1;
        expect(native::private_signal_call(kernel, process, caller, complete, result) && !complete && !result);
        expect(
            caller.native_frame.pc == site
            && registers[14] == *lu::Codec<lu::Profile::x86_64>::syscall_number(operation)
        );
        expect(registers[9] == flags && registers[10] == stack);
        caller.native_frame.pc += 2;
        mock::entry_trap = {hw::TrapKind::syscall, 256};
    }
    for (unsigned i = 0; i < 12; ++i)
    {
        CHECK(native::step(kernel));
        if (!process.children().empty())
        {
            mock::entry_trap = {hw::TrapKind::timer};
        }
    }
    const bool borrowed = operation == lu::Operation::vfork || (flags & 0x4100) == 0x4100;
    expect(
        !caller.syscall_pending && process.children().size() == 1
        && mock::space_generation == spaces + (borrowed ? 0 : 1)
    );
    expect(kernel.scheduler().frozen(pid) == borrowed);
    const auto child = process.children()[0];
    const auto& created = *kernel.scheduler().find(child);
    expect(registers[14] == child && created.process_group_id() == pid && created.leader().dispatch_count > 0);
    expect(created.leader().native_frame.registers[14] == 0);
    expect(created.leader().native_frame.sp == (stack ? stack : caller.native_frame.sp));
    release(kernel, child);
    expect(!kernel.scheduler().frozen(pid));
    release(kernel, pid);
    drain(shell);
    release(kernel, shell);
}

// Linux copy_process refuses a fork while a signal is pending (spec 4.12). A
// SIGTERM to the group queued on a running parent (no thread was parked, so
// it is only queued) before that parent trapped fork condemns it at the
// fork's publication: the child is undone, the call stays pending and the
// parent exits with SIGTERM at its next pick. With SIGTERM caught the fork
// publishes its child.
void fork_with_pending_fatal(Kernel& kernel)
{
    const auto parent = create(kernel), pid = fork(kernel, parent);
    grouped(kernel, parent, pid);
    expect(linux_kill(kernel, parent, negative(pid), 15) == 0 && shared(pid).pending_mask().contains(15));
    expect(!kernel.scheduler().exit_pending(pid) && !native::private_signal_find(pid)->deferred_fatal);
    usize processes = 0;
    for (const auto& process : kernel.scheduler().processes())
    {
        processes += process.pid() != 0;
    }
    activate(kernel, pid, pid);
    mock::spaces_enabled = true;
    bool complete = true;
    expect(native::dispatch(kernel, pid, {OK_SYS_FORK, {}}, complete) == 0 && !complete);
    expect(native::runtime_status().ok() && kernel.scheduler().exit_pending(pid));
    usize after = 0;
    for (const auto& process : kernel.scheduler().processes())
    {
        after += process.pid() != 0;
        expect(process.parent_pid() != pid);
    }
    expect(after == processes);
    CHECK(kernel.posix().activate(0));
    expect(native::deliver_pending_exits(kernel) == 1);
    expect(kernel.scheduler().find(pid)->state() == sched::ProcessState::zombie);
    expect(kernel.scheduler().find(pid)->wait_status() == 15);
    release(kernel, pid);
    drain(parent);
    // Caught: no fatal decision, the child is published.
    const auto caught = fork(kernel, parent);
    grouped(kernel, parent, caught);
    handle(kernel, caught, 15);
    expect(linux_kill(kernel, parent, negative(caught), 15) == 0 && shared(caught).pending_mask().contains(15));
    const auto grandchild = fork(kernel, caught);
    expect(!kernel.scheduler().exit_pending(caught) && kernel.scheduler().find(grandchild)->parent_pid() == caught);
    release(kernel, grandchild);
    drain(caught);
    release(kernel, caught);
    drain(parent);
    release(kernel, parent);
}

void process_jobs(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto service = create(kernel);
    for (auto number : {N::job_create, N::job_fork, N::job_signal, N::job_query})
    {
        expect(native_call(kernel, service, number, {}) == -38);
    }
    scheduler.find(service)->resources().personality = sched::UserPersonality::native;
    auto& controller = *scheduler.find(service);
    controller.set_credentials(user::default_user_credentials());
    expect(native_call(kernel, service, N::job_create, {}) == -13);
    controller.set_credentials({.uid = 73, .euid = 42});
    expect(native_call(kernel, service, N::job_create, {2}) == -22);
    expect(native_call(kernel, service, N::job_fork, {1}) == -9);
    expect(native_call(kernel, service, N::job_signal, {1, 9}) == -9);
    const auto opened = native_call(kernel, service, N::job_create, {OK_JOB_KILL_ON_CLOSE});
    expect(opened >= 0);
    const auto fd = static_cast<uptr>(opened);
    auto query = [&]
    {
        expect(native_call(kernel, service, N::job_query, {fd, status_at, sizeof(ok_job_info)}) == 0);
        ok_job_info info{};
        std::memcpy(&info, mock::memory.data() + status_at - hw::user_begin, sizeof(info));
        return info;
    };
    expect(query().live == 0 && query().flags == OK_JOB_KILL_ON_CLOSE);
    expect(native_call(kernel, service, N::job_query, {fd, status_at, 7}) == -22);
    expect(native_call(kernel, service, N::job_query, {fd, 0, 8}) == -14);
    expect(native_call(kernel, service, N::job_signal, {fd, 0}) == -22);
    expect(native_call(kernel, service, N::job_signal, {fd, 32}) == -22);
    for (uptr unsupported : {2, 10, 12, 16, OK_SIGCONT, OK_SIGSTOP, 20, 21, 22, 31})
    {
        expect(native_call(kernel, service, N::job_signal, {fd, unsupported}) == -22);
    }
    expect(native_call(kernel, service, N::job_signal, {fd, (uptr{1} << 32) | OK_SIGKILL}) == -22);
    expect(native_call(kernel, service, N::job_fork, {fd, 1}) == -22);
    const auto before = scheduler.process_count();
    auto refused = [&]
    {
        const auto stacks = native::entry_stacks.accounting().leased_slots;
        const auto objects = native::page_pool.object_count();
        const auto users = native::page_pool.user_count();
        expect(native_call(kernel, service, N::job_fork, {fd}) < 0);
        expect(query().live == 0 && scheduler.process_count() == before && scheduler.find(service)->children().empty());
        expect(stacks == native::entry_stacks.accounting().leased_slots && objects == native::page_pool.object_count());
        expect(users == native::page_pool.user_count() && native::runtime_status().ok());
    };
    mock::spaces_enabled = true;
    std::array<memory::KernelEntryStackHandle, memory::KernelEntryStackPool::fixture_slots> leases{};
    usize n{};
    while (auto lease = native::entry_stacks.reserve({900000, n + 1}))
    {
        leases[n++] = lease.value();
    }
    expect(n > 0);
    refused();
    while (n)
    {
        CHECK(native::entry_stacks.release(leases[n - 1], {900000, n}));
        --n;
    }
    // Refuse each of the mapping-record and frame-token runs in turn.
    static std::array<native::NativePagePool::Lease, native::kernel_reserve_pages> held{};
    while (auto page = native::page_pool.allocate_kernel_page())
    {
        held[n++] = std::move(page.value());
    }
    expect(n > 1);
    refused();
    CHECK(native::page_pool.release_kernel_page(held[--n]));
    refused();
    while (n)
    {
        CHECK(native::page_pool.release_kernel_page(held[--n]));
    }
    if constexpr (!native::copy_on_write_fork)
    {
        static std::array<memory::PhysicalFrame, native::hosted_page_count> borrowed{};
        while (auto frame = native::page_pool.allocate_frame())
        {
            borrowed[n++] = frame.value();
        }
        expect(n > 0);
        refused();
        while (n)
        {
            CHECK(native::page_pool.release_reference(borrowed[--n]));
        }
    }
    mock::spaces_enabled = false;
    refused();
    mock::spaces_enabled = true;
    // Refuse the signal owner after building the child's address space.
    std::array<u64, sched::max_processes> epochs{};
    auto& owners = native::private_signal_actions;
    for (usize i = 0; i < owners.size(); ++i)
    {
        epochs[i] = owners[i].epoch;
        if (!owners[i].pid || !scheduler.visible_process(owners[i].pid))
        {
            owners[i].epoch = ~u64{};
        }
    }
    refused();
    for (usize i = 0; i < owners.size(); ++i)
    {
        owners[i].epoch = epochs[i];
    }
    const auto result = native_call(kernel, service, N::job_fork, {fd});
    expect(result > 0);
    const auto leader = static_cast<u64>(result);
    auto& first = *scheduler.find(leader);
    expect(!first.fd_table().contains(fd) && first.leader().native_frame.registers[0] == 0);
    expect(query().live == 1);
    expect(native_call(kernel, leader, N::job_create, {}) == -13);
    first.resources().personality = sched::UserPersonality::linux;
    first.set_credentials({.uid = 500, .euid = 500});
    auto send = [&](u32 signal) { return native_call(kernel, service, N::job_signal, {fd, signal}); };
    auto batch = [&]
    {
        const native::SignalHold signals;
        native::service_job_signals(kernel);
    };
    // The credential change denies a direct kill. The controller still owns the job.
    expect(native_kill(kernel, service, leader, OK_SIGTERM) == -1);
    handle(kernel, leader, OK_SIGTERM);
    handle(kernel, leader, OK_SIGHUP);
    for (u32 signal : {OK_SIGTERM, OK_SIGHUP})
    {
        sched::WaitTicket wait{};
        if (signal == OK_SIGHUP)
        {
            wait = park(kernel, leader);
        }
        expect(send(signal) == 0);
        controller.set_credentials({.uid = 74, .euid = 42});
        batch();
        if (signal == OK_SIGHUP)
        {
            expect(scheduler.find_thread(leader, leader)->wait_registration.active());
            unpark(kernel, leader, wait);
        }
        activate(kernel, leader, leader);
        auto& thread = first.leader();
        const auto pc = thread.native_frame.pc;
        expect(native::private_signal_deliver(kernel, first, thread) && thread.native_frame.pc == handler);
        auto& registers = thread.native_frame.registers;
        const auto info = registers[10];
        expect(registers[9] == signal && get64(info) == signal && get64(info + 8) == 0);
        expect(get64(info + 16) == (service | (u64{73} << 32)));
        thread.native_frame.sp += 8;
        registers[14] = 15;
        bool done = true;
        i64 result = -1;
        expect(native::private_signal_call(kernel, first, thread, done, result) && !done && !result);
        expect(thread.native_frame.pc == pc && !thread.native_signal_mask.contains(signal));
        controller.set_credentials({.uid = 73, .euid = 42});
    }
    CHECK(scheduler.create_session(leader));
    activate(kernel, leader, leader);
    auto frame = first.leader().native_frame;
    frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(lu::Operation::vfork);
    bool complete = true;
    const auto child = user::linux_bootstrap::dispatch<lu::Profile::x86_64>(
        kernel,
        leader,
        frame,
        complete,
        [&](hw::Syscall request, bool& done) { return native::dispatch(kernel, leader, request, done); }
    );
    expect(child > 0 && complete && query().live == 2);
    std::array<u64, sched::job_signal_budget + 3> members{leader, static_cast<u64>(child)};
    for (usize i = 2; i < members.size(); ++i)
    {
        members[i] = fork(kernel, members[i - 1]);
    }
    for (auto pid : members)
    {
        handle(kernel, pid, OK_SIGTERM);
        CHECK(scheduler.stop_process(pid, OK_SIGSTOP));
    }
    expect(query().live == members.size() && send(OK_SIGTERM) == 0);
    batch();
    usize queued{};
    for (auto pid : members)
    {
        queued += shared(pid).pending_mask().contains(OK_SIGTERM);
    }
    expect(queued == sched::job_signal_budget && (query().flags & OK_JOB_SENDING));
    expect(send(OK_SIGHUP) == -16);
    batch();
    expect(scheduler.stopped_processes() == members.size() && query().live == members.size());
    expect(send(OK_SIGHUP) == 0);
    expect(send(OK_SIGKILL) == 0 && send(OK_SIGKILL) == 0 && (query().flags & OK_JOB_SEALED));
    expect(send(OK_SIGTERM) == -13);
    expect(
        native_call(kernel, service, N::job_fork, {fd}) == -13 && scheduler.process_count() == before + members.size()
    );
    batch();
    expect(scheduler.job_work_pending());
    batch();
    expect(!scheduler.job_work_pending());
    CHECK(kernel.posix().activate(0));
    expect(native::deliver_pending_exits(kernel) == members.size());
    // A lender visited before its borrower takes the kill at its next pick.
    expect(!scheduler.frozen(leader));
    if (query().live)
    {
        expect(native::deliver_pending_exit(kernel, leader));
    }
    expect(query().live == 0);
    for (auto member : members)
    {
        expect(scheduler.find(member) && scheduler.find(member)->wait_status() == OK_SIGKILL);
        release(kernel, member);
    }
    // A stopped pre-setsid child cannot keep its controller alive. Run the
    // actual housekeeping and pending-exit path with the controller gone.
    const auto guard = native_call(kernel, service, N::job_create, {OK_JOB_KILL_ON_CLOSE});
    expect(guard >= 0);
    const auto launch = native_call(kernel, service, N::job_fork, {static_cast<uptr>(guard)});
    expect(launch > 0);
    const auto stopped = static_cast<u64>(launch);
    CHECK(scheduler.stop_process(stopped, OK_SIGSTOP));
    auto pin = scheduler.pin_descriptor(scheduler.find(service)->resources(), static_cast<i32>(guard), true);
    raw_exit(kernel, service, service, 1, true);
    expect(pin && scheduler.job_status(*pin.get()).sealed && scheduler.job_work_pending());
    CHECK(kernel.posix().activate(0));
    for (unsigned step = 0; step < 16 && scheduler.job_status(*pin.get()).live; ++step)
    {
        CHECK(native::step(kernel));
    }
    expect(!scheduler.job_status(*pin.get()).live && !scheduler.job_work_pending());
    CHECK(pin.reset());
    if (scheduler.find(stopped))
    {
        expect(scheduler.find(stopped)->wait_status() == OK_SIGKILL);
        release(kernel, stopped);
    }
    if (scheduler.find(service))
    {
        release(kernel, service);
    }
    expect(native::runtime_status().ok());
    std::puts("PASS native jobs: fork, Linux vfork, caught TERM/HUP, stopped kill, seal, query, rollback");
}

// Shutdown's terminate path completes a stopped process.
void shutdown_stopped(Kernel& kernel)
{
    const auto parent = create(kernel);
    const auto child = fork(kernel, parent);
    grouped(kernel, parent, child);
    expect(linux_kill(kernel, parent, child, 19) == 0 && kernel.scheduler().stopped_processes() == 1);
    CHECK(kernel.posix().activate(0));
    expect(native::terminate_native_process(kernel, child, 9).ok());
    expect(kernel.scheduler().find(child)->state() == sched::ProcessState::zombie);
    expect(kernel.scheduler().stopped_processes() == 0 && job(kernel, child) == sched::JobControlState{});
    drain(parent);
    release(kernel, child);
    release(kernel, parent);
}
} // namespace

int main()
{
    static_assert(!native::native_signal_diagnostics);
    numbering<lu::Profile::i386>();
    numbering<lu::Profile::x86_64>();
    numbering<lu::Profile::aarch64>();
    numbering<lu::Profile::arm32>();
    numbering<lu::Profile::rv64>();
    numbering<lu::Profile::rv32>();
    numbering<lu::Profile::loongarch64>();
    numbering<lu::Profile::mips>();
    numbering<lu::Profile::mips64>();
    numbering<lu::Profile::ppc>();
    static Kernel kernel;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    const auto init = create_init(kernel);
    linux_stop_continue(kernel);
    stopped_fatal(kernel);
    notifications(kernel);
    native_dispositions(kernel);
    init_protection(kernel, init);
    protections(kernel);
    orphan_pass(kernel, true);
    orphan_pass(kernel, false);
    own_group_orphan(kernel, true);
    own_group_orphan(kernel, false);
    already_orphaned(kernel, init);
    group_stop(kernel, init);
    many_orphan_groups(kernel);
    unpublished_indexes(kernel);
    task_locked_readers(kernel);
    proc_readers(kernel);
    provisional_default(kernel);
    udp_membership_gate();
    signal_during_arm(kernel);
    owed(kernel);
    retry_budget(kernel);
    acted_not_refused(kernel);
    timer_retry(kernel);
    same_step_fatal(kernel);
    stopped_fork(kernel, lu::Operation::fork, OK_SIGTSTP);
    stopped_fork(kernel, lu::Operation::clone, OK_SIGSTOP, sigchld);
    stopped_fork(kernel, lu::Operation::vfork, OK_SIGSTOP);
    stopped_fork(kernel, lu::Operation::clone, OK_SIGTSTP, 0x4100 | sigchld, hw::user_begin + 4096);
    stopped_fork(kernel, lu::Operation::clone, OK_SIGSTOP, 0x4100 | sigchld, hw::user_begin + 4096, true);
    fork_with_pending_fatal(kernel);
    process_jobs(kernel);
    shutdown_stopped(kernel);
    expect(native::runtime_status().ok() && kernel.scheduler().stopped_processes() == 0);
    expect(kernel.scheduler().find(init)->state() != sched::ProcessState::zombie);
    std::printf(
        "NATIVE_JOB_CONTROL_RUNTIME_PASS native_calls=%zu linux_calls=%zu profiles=%zu hosted=1 guest=0\n",
        native_calls,
        linux_calls,
        profiles
    );
}
