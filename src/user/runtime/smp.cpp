// Several CPUs serve native threads. Each CPU's step runs without the kernel
// lock and takes it only where its StepLock does (step_lock.hpp, entry.cpp).
// A group transition (exec, exit_group) freezes the other threads of its
// process and waits, with the kernel lock released, until each left its CPU
// through its own put_prev (spec 4.8).
#include "../../arch/entry_fp.hpp"
#include "../../interrupt/housekeeping.hpp"
#include "dispatch_policy.hpp"
#if defined(OK_KERNEL_FREESTANDING) && (defined(OK_ARCH_TARGET_I386) || defined(OK_ARCH_TARGET_X86_64))
#include "../../arch/x86_common/timer.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/hotplug.hpp"
#include "pc_service.hpp"
#define OK_PC_USER_TIMER 1
#endif
#include "ok/arch/execution_spaces.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/sched/group_quiesce.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/kernel_work.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
// A backend with fixed slot storage holds every process's space, every
// quarantined one and an exec candidate per CPU.
static_assert(arch::execution::fixed_space_slots == sched::max_processes + space_quarantine_slots + smp::max_cpus);

// The runtime's side of quiesce_group: the kernel lock (released while the
// claimer waits, taken again serving this CPU's device lines), this CPU's
// interrupts and the monotonic clock.
// The holds a group quiesce releases while it waits for other CPUs (rule
// W0): the kernel lock and the signal gate (WP7b), which a sibling may need
// to reach its put_prev. They are taken again in rank order.
struct RuntimeQuiesceHost
{
    bool kernel_lock_held() const
    {
        return smp::kernel_lock.owned_by_current_cpu() || signal_gate.owned_by_current_cpu();
    }

    void release_kernel_lock()
    {
        signal_held_ = signal_gate.owned_by_current_cpu();
        kernel_held_ = smp::kernel_lock.owned_by_current_cpu();
        if (signal_held_)
        {
            signal_gate.leave();
        }
        if (kernel_held_)
        {
            smp::bkl_unlock();
        }
    }

    void retake_kernel_lock()
    {
        if (kernel_held_)
        {
            interrupt::lock_kernel_serving_interrupts();
            smp::bkl_mark_work();
        }
        if (signal_held_)
        {
            if (!signal_gate.enter())
            {
                __builtin_trap();
            }
        }
    }

    bool kernel_held_{}, signal_held_{};

    void serve()
    {
        interrupt::serve_local_interrupts();
    }

    u64 now_ns() const
    {
        const auto now = arch::monotonic_nanoseconds();
        return now ? now.value() : 0;
    }
};

static_assert(sched::QuiesceHost<RuntimeQuiesceHost>);

// The shutdown coordinator owns the successful scan. Admission never reopens.
smp::CpuId steps_drained_by{sched::no_cpu};

void kick(u32 cpus)
{
    const auto self = smp::current_cpu();
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (cpu != self && (cpus & (1u << cpu)) != 0)
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
}
} // namespace

// Set once the runtime serves threads; secondary CPUs only then contend for
// the kernel lock, and never while bring-up still pings them.
constinit std::atomic<bool> secondary_admission{};
constinit std::array<std::atomic<bool>, smp::max_cpus> runtime_step_active{};
constinit std::atomic<bool> steps_closed{};

Status require_cpu_service_stack()
{
#ifdef OK_KERNEL_FREESTANDING
    const auto cpu = smp::current_cpu();
    if (cpu == 0)
    {
        return arch::require_service_stack();
    }
    const auto& record = smp::cpu_record(cpu);
    return arch::StackBounds{record.stack_lower, record.stack_top}.require(arch::read_instantaneous_stack_pointer(), 0);
#else
    return {};
#endif
}

bool any_step_active()
{
    // A remote guard published after the scan cannot pass admission.
    const auto self = smp::current_cpu();
    if (steps_drained_by == self)
    {
        return runtime_step_active[self].load(std::memory_order_acquire);
    }
    for (const auto& active : runtime_step_active)
    {
        if (active.load(std::memory_order_acquire))
        {
            return true;
        }
    }
    return false;
}

#if defined(OK_PC_USER_TIMER)
static void prepare_user_timer(Kernel& kernel, smp::CpuId cpu)
{
    using arch::x86::Shot;
    auto& scheduler = kernel.scheduler();
    auto& timer = arch::x86::timers[cpu];
    timer.managed = true;
    if (timer.retained.live && smp::return_work[cpu].try_user(cpu))
    {
        return;
    }
    Shot shot{};
    bool service = !scheduler.run_queue(cpu).empty() || interrupt::platform_irq_pending();
#if defined(OK_NATIVE_SIGNAL_RUNTIME)
    // Only a deferred review requires a service pass. An armed CPU
    // timer limits its own shot, leaving unrelated threads tickless.
    service |= private_timer_review_pending(false);
    shot.earlier(private_timer_cpu_deadline(kernel));
#endif
    if (!cpu)
    {
        shot.earlier(scheduler.earliest_deadline());
        shot.earlier(sched::kernel_timer_deadline());
        shot.earlier(kernel.network_deadline());
        service |= sched::kernel_tasks_pending() || interrupt::events_posted() || device_poll_due()
                   || smp::hotplug::pending() || audio::drain_pending();
    }
    // Last, after any serving waits. A prior post vetoes an unbounded run.
    if (!smp::return_work[cpu].try_user(cpu) || service)
    {
        shot.limit = Shot::slice;
    }
    timer.user = shot;
}
#endif

void end_user_timer()
{
#if defined(OK_PC_USER_TIMER)
    auto& timer = arch::x86::pc_timer();
    if (timer.managed)
    {
        timer.cancel();
        timer.managed = false;
    }
#endif
}

Result<hw::Trap> enter_unlocked(
    hw::AddressSpace& space,
    hw::UserFrame& frame,
    const hw::KernelEntryStackView& view,
    memory::KernelEntryStackHandle lease,
    u64 pid,
    u64 tid
)
{
#ifdef OK_RETURN_POINT
    OK_RETURN_POINT(backend);
#endif
    if (!smp::rcu_check(smp::RcuCheck::transition, __func__))
    {
        return Status::denied("user entry inside an RCU reader");
    }
    // Since WP6 the step enters user mode without the kernel lock. A step
    // that runs under it (the smp_unlocked=n arm, hosted step models)
    // releases it for user mode and takes it again after, as before: the
    // holder may wait for a device line routed to this CPU, and the step
    // asks the frozen check after its capture (smp::bkl_thread_frozen).
    const bool held = smp::kernel_lock.owned_by_current_cpu();
    using Entry = sched::SchedulerState::UserEntry;
    if (held)
    {
        smp::bkl_unlock();
    }
    const auto cpu = smp::current_cpu();
    auto& scheduler = runtime_kernel->scheduler();
    RepeatContext context{*runtime_kernel, scheduler.cpu_slot(cpu), space, frame, view, lease, pid, tid, cpu};
#ifdef OK_GPR_ENTRY
    hw::EntryFp fp(frame);
    context.fp = &fp;
#endif
    // This CPU may not reach the step destructor for an unbounded interval.
    flush_emit();
    // A run of immediate traps is one measured backend interval.
    u64 last_trap{};
    const auto begin = scheduler.account_user_mode(Entry::begin);
    // Dispatch itself can consume the rest of a turn.
    if (!return_window_open(cpu, begin))
    {
        scheduler.account_user_mode(Entry::refused);
        if (held)
        {
            interrupt::lock_kernel_serving_interrupts();
            smp::bkl_mark_work();
        }
        return Status::would_block("return slice elapsed during dispatch");
    }
    for (;;)
    {
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(account);
#endif
#if defined(OK_PC_USER_TIMER)
        prepare_user_timer(*runtime_kernel, cpu);
#endif
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(space);
#endif
        smp::begin_user(space.root, cpu);
        // The completed frame is authoritative, including an immediate
        // repeat. Never redispatch its syscall when a post wins admission.
        if (sched::terminal_outbox_pending.load(std::memory_order_acquire)
            || signal_return[cpu].load(std::memory_order_seq_cst))
        {
            smp::end_user(cpu);
#if defined(OK_PC_USER_TIMER)
            smp::return_work[cpu].leave_user(cpu);
#endif
#ifdef OK_GPR_ENTRY
            fp.spill();
#endif
            record_return_time(cpu, scheduler.account_user_mode(Entry::refused, last_trap));
            if (held)
            {
                interrupt::lock_kernel_serving_interrupts();
                smp::bkl_mark_work();
            }
            return Status::would_block("signal before user entry");
        }
        // SMP trap handlers resume before servicing interrupts. Refusals
        // and the other backends still need the wrapper to close the window.
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(rcu);
#endif
        const bool entered = smp::rcu_enter(smp::RcuMode::user);
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(enter);
#endif
#ifdef OK_GPR_ENTRY
        auto trap = entered ? fp.enter(space, view) : fp.refused();
#else
        auto trap =
            entered ? hw::enter_owned(space, frame, view) : Result<hw::Trap>{Status::denied("nested user entry")};
#endif
#if defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_SMP_START)
        if (entered && !trap)
#else
        if (entered)
#endif
        {
            smp::rcu_resume();
        }
        smp::end_user(cpu);
#if defined(OK_PC_USER_TIMER)
        // Before the repeat looks at the word: a post has to stay visible.
        smp::return_work[cpu].leave_user(cpu);
#endif
        if (!held && trap && context.repeat_immediate(trap.value(), last_trap))
        {
            continue;
        }
#if defined(OK_GPR_ENTRY) && defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_TARGET_X86_64)
        if (trap && trap.value().kernel_stack_pointer && !view.contains(trap.value().kernel_stack_pointer))
        {
            trap = fp.invalid_capture();
        }
#endif
        record_return_time(cpu, scheduler.account_user_mode(trap ? Entry::trapped : Entry::refused, last_trap));
        if (held)
        {
            interrupt::lock_kernel_serving_interrupts();
            // This stretch serves the trap.
            smp::bkl_mark_work();
        }
        return trap;
    }
}

bool group_frozen(u64 pid) noexcept
{
    return runtime_kernel != nullptr && runtime_kernel->scheduler().frozen(pid);
}

sched::QuiesceResult quiesce_group(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ThreadId claimer,
    sched::GroupTransition kind,
    sched::ExitRequest request,
    std::optional<sched::ExitRequest>* owed
)
{
    RuntimeQuiesceHost host;
    return sched::quiesce_group(kernel.scheduler(), pid, claimer, kind, host, request, owed);
}

static void wait_for_progress(u64 timeout_ns, auto pending)
{
    if (!pending())
    {
        return;
    }
    RuntimeQuiesceHost host;
    smp::require_class_wait("waiting for VM progress under a spin lock");
    host.release_kernel_lock();
    {
        const smp::SpinningScope spinning;
        const auto start = host.now_ns();
        // The iteration limit also bounds a stopped clock.
        for (usize i = 0; i < 1'000'000 && pending(); ++i)
        {
            smp::rcu_checkpoint();
            host.serve();
            arch::ArchOperations::spin_pause();
            if ((i & 255) == 255 && host.now_ns() - start >= timeout_ns)
            {
                break;
            }
        }
    }
    host.retake_kernel_lock();
}

void wait_cache_reclaim()
{
    if (!page_pool.reclaim_pending())
    {
        return;
    }
    const auto begin = arch::monotonic_nanoseconds();
    if (begin)
    {
        memory::memory_stalls.transition(begin.value(), true);
    }
    wait_for_progress(10'000'000, [] { return page_pool.reclaim_pending(); });
    if (begin)
    {
        const auto end = arch::monotonic_nanoseconds();
        memory::memory_stalls.transition(end ? end.value() : begin.value(), false);
    }
}

sched::SchedulerState::ClaimOutcome freeze_vfork(
    sched::SchedulerState& scheduler,
    sched::ProcessId pid,
    sched::ThreadId caller,
    bool wait
)
{
    using Outcome = sched::SchedulerState::ClaimOutcome;
    const auto claim = scheduler.claim_transition(pid, caller, sched::GroupTransition::exec, {}, !wait);
    if (claim.outcome != Outcome::claimed || !claim.kick)
    {
        return claim.outcome;
    }
    // Freeze before kicking so a preempted spinner cannot be picked again.
    kick(claim.kick);
    wait_for_progress(50'000'000, [&] { return !scheduler.group_quiesced(pid, caller); });
    if (scheduler.group_quiesced(pid, caller))
    {
        return Outcome::claimed;
    }
    scheduler.unfreeze(pid, caller);
    return Outcome::busy;
}

void request_group_exit(Kernel& kernel, sched::ProcessId pid, sched::ExitRequest request)
{
    kick(kernel.scheduler().request_group_exit(pid, request));
}

bool quiesce_for_exit(Kernel& kernel, sched::ProcessId pid, sched::ExitRequest& request)
{
    const auto cpu = smp::current_cpu();
    const auto& slot = kernel.scheduler().cpu_slot(cpu < smp::max_cpus ? cpu : 0);
    const bool own = cpu < smp::max_cpus && slot.occupied() && slot.pid == pid;
    std::optional<sched::ExitRequest> owed{};
    if (cpu < smp::max_cpus && slot.occupied() && !own && slot.process
        && slot.process->execution() == sched::ProcessExecution::user_process)
    {
        // A thread of another process never waits for this group (spec
        // 4.8). It exits a group none of whose threads is on a CPU (a fork
        // child it undoes) at once; any other group gets a pending exit,
        // which one of its own threads applies at its next pick.
        const auto claim = kernel.scheduler().claim_transition(
            pid,
            sched::SchedulerState::kernel_claimer(cpu),
            sched::GroupTransition::exit,
            request,
            true
        );
        if (claim.owed)
        {
            request = owed_exit(pid, *claim.owed);
        }
        switch (claim.outcome)
        {
            case sched::SchedulerState::ClaimOutcome::claimed:
            case sched::SchedulerState::ClaimOutcome::held:
            case sched::SchedulerState::ClaimOutcome::departed:
                return true;
            case sched::SchedulerState::ClaimOutcome::busy:
                request_group_exit(kernel, pid, request);
                return false;
            default:
                return false;
        }
    }
    // A thread of the group claims for itself; a CPU that runs no user
    // thread (its kernel loop, boot) claims for no thread: nothing waits for
    // it. Its identity is its CPU's, so a second such claim of the group is
    // another's (exit_held), never its own.
    const sched::ThreadId claimer = own ? slot.tid : sched::SchedulerState::kernel_claimer(cpu);
    const auto result = quiesce_group(kernel, pid, claimer, sched::GroupTransition::exit, request, &owed);
    if (owed)
    {
        request = owed_exit(pid, *owed);
    }
    return result != sched::QuiesceResult::lost;
}

Status wait_other_steps(Kernel& kernel)
{
    // Since WP6 a step runs without the kernel lock, so the lock no longer
    // keeps other CPUs out of their steps. Once shutdown is pending no step
    // starts (step() returns at its top). Post before the kick so a CPU
    // serving the IPI before entry cannot run indefinitely. It may need the
    // lock meanwhile, so it is released for the wait (rule W0).
    // Closing before the scan pairs with step()'s store of its active flag
    // before its check (both sequentially consistent): a step either sees
    // the close and leaves, or is seen active here and waited for.
    steps_closed.store(true, std::memory_order_seq_cst);
    smp::return_work[0].post();
    const auto self = smp::current_cpu();
    if (steps_drained_by == self)
    {
        return {};
    }
    auto busy = [&]
    {
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if (cpu != self
                && (runtime_step_active[cpu].load(std::memory_order_seq_cst)
                    || (cpu < kernel.scheduler().cpu_count() && kernel.scheduler().cpu_slot(cpu).occupied())))
            {
                return true;
            }
        }
        return false;
    };
    if (!busy())
    {
        steps_drained_by = self;
        return {};
    }
    smp::require_class_wait("shutdown CPU-slot wait under a spin lock");
    RuntimeQuiesceHost host;
    const bool held = host.kernel_lock_held();
    if (held)
    {
        host.release_kernel_lock();
    }
    const auto start = arch::monotonic_nanoseconds();
    Status result{};
    u32 kicked = 0;
    usize rounds = 1000000;
    for (;;)
    {
#if defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_SMP_START)
        const auto observed = interrupt::step_exit.observe();
#endif
        if (!busy())
        {
            break;
        }
        smp::rcu_checkpoint();
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if (cpu != self && runtime_step_active[cpu].load(std::memory_order_acquire))
            {
                smp::return_work[cpu].post_queue();
                kicked |= 1u << cpu;
            }
        }
        kick(kicked);
        kicked = 0;
#if defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_SMP_START)
        if (start && start.value() < ~u64{0} - sched::quiesce_report_ns
            && interrupt::wait_for_event(
                interrupt::step_exit,
                observed,
                start.value() + sched::quiesce_report_ns,
                interrupt::software_event
            ))
        {
            static_cast<void>(interrupt::drain_platform_irqs());
        }
        else
#endif
        {
            const smp::SpinningScope spinning;
            for (usize spin = 0; spin < 64; ++spin)
            {
                host.serve();
                arch::ArchOperations{}.spin_pause();
            }
        }
        const auto now = arch::monotonic_nanoseconds();
        if (busy() && (!--rounds || !start || !now || now.value() - start.value() >= sched::quiesce_report_ns))
        {
            smp::count_check(smp::KernelCheck::quiesce_timeouts, "shutdown step wait expired");
            result = Status::busy("shutdown could not quiesce runtime steps");
            break;
        }
    }
    if (held)
    {
        host.retake_kernel_lock();
    }
    if (result)
    {
        steps_drained_by = self;
    }
    return result;
}

Status validate_quiesced_leases(std::span<const sched::ThreadControlBlock> threads)
{
    // Every lease of a quiesced group is inactive: each sibling left its CPU
    // through put_prev, after its step deactivated its lease (spec 3.10).
    for (const auto& thread : threads)
    {
        if (thread.entry_stack.pool)
        {
            if (auto status = entry_stacks.validate_inactive(thread.entry_stack, {thread.owner, thread.tid}); !status)
            {
                return status;
            }
        }
    }
    return {};
}

sched::ExitRequest owed_exit([[maybe_unused]] sched::ProcessId pid, sched::ExitRequest request)
{
    const SignalHold signal_hold; // Signal state (WP7b).
#ifdef OK_PRIVATE_POLL_MASK
    // A fatal signal decision is applied: the signal state's record of it
    // names the signal (SIGKILL wins), and goes.
    if (auto* state = private_signal_find(pid); state && (state->group_kill || state->deferred_fatal))
    {
        request = {0, state->group_kill ? u8{OK_SIGKILL} : state->deferred_fatal};
        state->group_kill = false;
        state->deferred_fatal = 0;
    }
#endif
    return request;
}

bool deliver_pending_exit(Kernel& kernel, sched::ProcessId pid)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    auto request = kernel.scheduler().pending_exit(pid);
    if (!request)
    {
        return false;
    }
    *request = owed_exit(pid, *request);
    if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
    {
        smp::detail::owner_add(smp::evidence_cpus[cpu].exit_deliveries);
    }
    finish(kernel, pid, request->code, request->signal);
    return true;
}

// The rescue kill (terminate_native_process) never waits (spec 4.8, WP7b): a
// group none of whose threads is on a CPU ends at once, under this CPU's exit
// claim (true: the caller finishes it); any other group gets a pending exit
// that one of its own threads applies at its next pick (an exec in flight
// sees it at its commit check, an exit in flight is the group's already).
// The caller then leaves the reap to the group's parent or the orphan sweep.
bool claim_rescue_exit(Kernel& kernel, sched::ProcessId pid, u8 signal)
{
    sched::ExitRequest request{0, signal};
    const auto cpu = smp::current_cpu();
    const auto claim = kernel.scheduler().claim_transition(
        pid,
        sched::SchedulerState::kernel_claimer(cpu < smp::max_cpus ? cpu : 0),
        sched::GroupTransition::exit,
        request,
        true
    );
    using Outcome = sched::SchedulerState::ClaimOutcome;
    if (claim.outcome == Outcome::claimed || claim.outcome == Outcome::held)
    {
        return true;
    }
    // A pending exit is recorded by the claim itself when an exec runs.
    if (claim.outcome == Outcome::busy)
    {
        request_group_exit(kernel, pid, request);
    }
    return false;
}
} // namespace runtime_detail
} // namespace ok::user::native

// A secondary CPU leaving (hotplug), on that CPU under the kernel lock between
// steps: no user entry may remain, and what the runtime keeps per CPU starts
// fresh when it returns. A thread still in its scheduler slot (a step that
// returned without vacating it) goes back to runnable for the online CPUs.
extern "C" bool ok_smp_cpu_leaving(ok::smp::CpuId cpu)
{
    using namespace ok::user::native;
    if (cpu == 0 || cpu >= ok::smp::max_cpus)
    {
        return false;
    }
    const bool clean = !runtime_step_active[cpu] && !entry_stacks.active_on(cpu);
    runtime_step_active[cpu] = false;
    if (runtime_kernel != nullptr)
    {
        runtime_kernel->scheduler().leave_idle(cpu);
        if (runtime_kernel->scheduler().current_tid(cpu) != 0)
        {
            runtime_kernel->scheduler().put_prev(cpu);
        }
    }
    return clean;
}

// A secondary CPU's share of the native runtime: pending device bottom halves,
// then one step, which runs without the lock since WP6 (the smp_unlocked=n
// arm runs it under the lock). False when it found nothing to run, so the CPU
// idles until its local timer, an IPI or a device line routed to it.
extern "C" bool ok_smp_secondary_step(ok::smp::CpuId cpu)
{
    using namespace ok::user::native;
    if (ok::native_shutdown_pending())
    {
        return false;
    }
    if (!secondary_admission.load(std::memory_order_acquire))
    {
        // Not serving threads yet: drain a line this CPU took only while the
        // kernel lock is free. Boot still attaches drivers under the lock.
        if (ok::interrupt::platform_irq_pending() && ok::smp::bkl_try_lock())
        {
            static_cast<void>(ok::interrupt::drain_platform_irqs());
            ok::smp::bkl_unlock();
        }
        return false;
    }
    // Bottom halves need no kernel lock (spec 2, WP7a): a line's handlers
    // run on one CPU at a time and take only ranks from `device` up.
    if (ok::interrupt::platform_irq_pending())
    {
        static_cast<void>(ok::interrupt::drain_platform_irqs());
    }
    if (!started || runtime_kernel == nullptr)
    {
        return false;
    }
    if constexpr (dispatch_policy::bkl_dispatch_forced)
    {
        ok::interrupt::lock_kernel_serving_interrupts();
    }
    const bool stepped = run_step(*runtime_kernel, !dispatch_policy::bkl_dispatch_forced);
    if constexpr (dispatch_policy::bkl_dispatch_forced)
    {
        ok::smp::bkl_unlock();
    }
    return stepped && !runtime_kernel->scheduler().cpu_idle(cpu);
}

namespace ok::user::native
{
// CPU 0's userland step (spec 1): its kernel loop holds the kernel lock; the
// step runs without it unless the build forces it (smp_unlocked=n).
bool step_from_kernel_loop(Kernel& kernel)
{
    if constexpr (dispatch_policy::bkl_dispatch_forced)
    {
        return step(kernel);
    }
    const bool held = smp::kernel_lock.owned_by_current_cpu();
    if (held)
    {
        smp::bkl_unlock();
    }
    const bool stepped = run_step(kernel, true);
    if (held)
    {
        interrupt::lock_kernel_serving_interrupts();
        smp::bkl_mark_work();
    }
    return stepped;
}
} // namespace ok::user::native

namespace ok::user::linux_credentials
{
bool freeze(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid, bool& complete)
{
    // Reuse the reversible phase of exec. Losing callers retry at the boundary.
    const auto result = native::quiesce_group(kernel, pid, tid, sched::GroupTransition::exec);
    if (result == sched::QuiesceResult::lost)
    {
        complete = false;
    }
    return result == sched::QuiesceResult::quiesced;
}
} // namespace ok::user::linux_credentials
