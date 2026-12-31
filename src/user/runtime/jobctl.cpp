// Job control in the runtime: the signal generation core shared by every
// sender, kernel-originated signals and their owed retries, native SIG_DFL/
// SIG_IGN dispositions, parent notification, the orphaned-group pass at exit,
// applying a default stop that delivery consumed, and the settle pass that
// stops a Linux process whose pending stop signal is visible only to threads
// parked in waits (a stop never interrupts a wait). The scheduler overlay keeps
// a stopped process from being entered; its waits stay armed and still complete.
#include "file_io.hpp"
#include "ok/event/node.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
// File owners may still be settling a stop before the overlay takes effect.
bool jobctl_stop_decided(const sched::ProcessControlBlock& process)
{
    return process.job_control().stopped || file_io::stops[process.process_slot()].load(std::memory_order_acquire);
}

#ifdef OK_PRIVATE_POLL_MASK
ProcessTable<OwedKernelSignals> jobctl_owed{};
constinit sched::TaskBits<sched::max_processes> owed_slots{};
constinit sched::TaskBits<sched::max_processes> settle_slots{}, terminal_parks{};

namespace
{
using JobActions = SignalActionCodec<private_signal_profile>;
using JobPendingView = SignalPendingView<PrivateSignalQueue, PrivateProcessQueue>;

// Consume a pending default stop only when it is the signal `thread` would
// dequeue next in Linux order (directed queue, then shared, lowest number
// first). Ignored entries are passed over as get_signal discards them; a lower
// fatal or caught signal comes first and the wait selectors deliver it.
// Returns the signal, or 0.
u32 jobctl_take_stop(PrivateSignalActions& state, sched::ThreadControlBlock& thread, usize slot)
{
    JobPendingView view{private_signal_queue(thread), &state.shared};
    if (!view)
    {
        return 0;
    }
    auto blocked = thread.native_signal_mask;
    // sigtimedwait dequeues a signal it waits for instead of stopping.
    if (signal_waits.real_blocked(thread))
    {
        if (const auto* wait = signal_waits.find(thread))
        {
            for (usize i = 0; i < blocked.words.size(); ++i)
            {
                blocked.words[i] |= wait->request.wanted.words[i];
            }
        }
    }
    JobPendingView::Delivery next;
    while (view.peek(blocked, next))
    {
        const auto signal = next.info.signal;
        const auto* action = state.table.find(signal);
        if (!action)
        {
            return 0;
        }
        if (JobActions::ignored(signal, *action))
        {
            blocked.set(signal);
            continue;
        }
        if (action->handler != sched::SignalAction::default_handler || !JobActions::default_stop(signal))
        {
            // Delivery or a peer's mask change can expose the next decision.
            settle_slots.set(slot, true);
            return 0;
        }
        return consume_signal(state.pid, view, next, next.from_shared) ? signal : 0;
    }
    return 0;
}

bool jobctl_completed(const sched::ProcessControlBlock& process)
{
    return process.departed();
}

const job::Numbering& jobctl_numbering(const sched::ProcessControlBlock& process)
{
    return private_job_numbering(process.resources().personality);
}

// Ignored by its action: SIG_IGN, or a default that ignores (CHLD, WINCH, URG)
// or continues (Linux sig_kernel_ignore includes SIGCONT).
bool jobctl_ignored(const job::Numbering& numbering, u32 signal, const sched::SignalAction& action)
{
    if (action.handler == sched::SignalAction::ignored_handler)
    {
        return true;
    }
    if (action.handler != sched::SignalAction::default_handler)
    {
        return false;
    }
    const auto kind = job::default_action(numbering, signal);
    return kind == job::DefaultAction::ignore || kind == job::DefaultAction::cont;
}

bool jobctl_blocks(const sched::ThreadControlBlock& thread, u32 signal)
{
    const auto* real = signal_waits.real_blocked(thread);
    return thread.native_signal_mask.contains(signal) || (real && real->contains(signal));
}

bool jobctl_live(const sched::ThreadControlBlock& thread)
{
    return thread.native_active && thread.slot_state == sched::ThreadSlotState::live;
}

// Kernel signals a Linux handler could not take yet (timers.cpp pattern).
// Bit n is signal n in the recipient's numbering; every kernel signal is < 32.
OwedKernelSignals* jobctl_owed_find(sched::ProcessId pid)
{
    if (runtime_kernel)
    {
        auto index = runtime_kernel->scheduler().slot_of(pid);
        if (!index)
        {
            return nullptr;
        }
        auto& entry = jobctl_owed[*index];
        return entry.pid == pid && entry.bits ? &entry : nullptr;
    }
    for (auto& entry : jobctl_owed)
    {
        if (entry.pid == pid && entry.bits)
        {
            return &entry;
        }
    }
    return nullptr;
}

bool jobctl_owe(const PrivateSignalActions& state, u32 signal)
{
    if (!signal || signal >= 32)
    {
        return false;
    }
    if (auto* entry = jobctl_owed_find(state.pid))
    {
        if (entry->epoch == state.epoch)
        {
            entry->bits |= u32{1} << signal;
            return true;
        }
        *entry = {};
    }
    if (runtime_kernel)
    {
        auto index = runtime_kernel->scheduler().slot_of(state.pid);
        if (!index)
        {
            return false;
        }
        jobctl_owed[*index] = {state.pid, state.epoch, u32{1} << signal};
        owed_slots.set(*index, true);
        return true;
    }
#if !defined(OK_KERNEL_FREESTANDING) && !defined(OK_HOSTED_OWNER_ROWS)
    for (usize i = 0; i < jobctl_owed.size(); ++i)
    {
        auto& entry = jobctl_owed[i];
        if (!entry.bits)
        {
            owed_slots.set(i, true);
            entry = {state.pid, state.epoch, u32{1} << signal};
            return true;
        }
    }
#endif
    return false;
}

// CLD_STOPPED/CLD_CONTINUED to a Linux parent; `status` carries the signal in
// the child's numbering. The child-key wakes already came from the overlay.
void jobctl_notify_parent(
    Kernel& kernel,
    const sched::ProcessControlBlock& child,
    sched::ChildExitStatus status,
    PrivateChildExit::JobLinks* links = nullptr
)
{
    const auto* parent = kernel.scheduler().find(child.parent_pid());
    if (!parent || parent->resources().personality != Personality::linux)
    {
        return;
    }
    const auto signal =
        job::translate(jobctl_numbering(child), jobctl_numbering(*parent), static_cast<u32>(status.status()));
    if (!signal)
    {
        return;
    }
    const auto translated =
        status.code() == 5 ? sched::ChildExitStatus::stopped(signal) : sched::ChildExitStatus::continued(signal);
    PrivateChildExit::Notification notification{};
    if (auto result = PrivateChildExit::notify_job_state(
            kernel.scheduler(),
            child.pid(),
            translated,
            private_signal_find,
            [](const sched::ThreadControlBlock& thread) { return signal_waits.real_blocked(thread); },
            notification,
            links
        );
        !result)
    {
        runtime_failure = result;
        started = false;
        return;
    }
    // The parent's SIGCHLD probes its waits after the child's task lock was
    // released (spec 4.7 step 4); the child channel was woken by the overlay.
    if (notification == PrivateChildExit::Notification::queued
        || notification == PrivateChildExit::Notification::coalesced)
    {
        if (auto* recipient = kernel.scheduler().find(child.parent_pid()))
        {
            private_signal_probe(kernel, *recipient);
        }
    }
}

// A fatal decision (spec 4.8): the signal state records it (group_kill or
// deferred_fatal) and the group gets a pending exit that one of its own
// threads applies at its next pick; no CPU waits for the group. A stopped
// native process dies only after SIGCONT; SIGKILL acts at once.
void jobctl_condemn(Kernel& kernel, PrivateSignalActions& state, const sched::ProcessControlBlock& recipient)
{
    const bool kill = state.group_kill || state.deferred_fatal == OK_SIGKILL;
    if (!kill && recipient.job_control().stopped)
    {
        return;
    }
    const auto signal = state.group_kill ? u8{OK_SIGKILL} : state.deferred_fatal;
    if (signal)
    {
        request_group_exit(kernel, recipient.pid(), {0, signal});
    }
}

// Holds the task table unless this CPU holds it already (a group send
// enumerates under it, spec 4.7).
class TaskTableHold final
{
public:
    TaskTableHold(sched::TaskTableLock& lock, bool wanted)
        : lock_(lock)
        , taken_(wanted && !lock.owned_by_current_cpu())
    {
        if (taken_)
        {
            lock_.lock();
        }
    }

    ~TaskTableHold()
    {
        if (taken_)
        {
            lock_.unlock();
        }
    }

    TaskTableHold(const TaskTableHold&) = delete;
    TaskTableHold& operator=(const TaskTableHold&) = delete;

private:
    sched::TaskTableLock& lock_;
    bool taken_;
};

// Linux stops at dequeue; this kernel stops at generation when `thread` would
// dequeue the stop next: it does not block it (a sigtimedwait takes signals it
// waits for), and no pending signal it would take comes first (directed queue
// before shared, lower number first, ignored entries passed over).
bool jobctl_takes_now(PrivateSignalActions& state, sched::ThreadControlBlock& thread, u32 signal, bool directed)
{
    if (!jobctl_live(thread))
    {
        return false;
    }
    auto blocked = thread.native_signal_mask;
    if (signal_waits.real_blocked(thread))
    {
        if (const auto* wait = signal_waits.find(thread))
        {
            for (usize i = 0; i < blocked.words.size(); ++i)
            {
                blocked.words[i] |= wait->request.wanted.words[i];
            }
        }
    }
    if (blocked.contains(signal))
    {
        return false;
    }
    JobPendingView view{private_signal_queue(thread), &state.shared};
    if (!view)
    {
        return false;
    }
    JobPendingView::Delivery next;
    while (view.peek(blocked, next))
    {
        const auto pending = next.info.signal;
        const auto* action = state.table.find(pending);
        if (action && JobActions::ignored(pending, *action))
        {
            blocked.set(pending);
            continue;
        }
        return directed ? next.from_shared || pending > signal : next.from_shared && pending > signal;
    }
    return true;
}

JobSignalOutcome jobctl_enqueue(
    Kernel& kernel,
    PrivateSignalActions& state,
    sched::ProcessControlBlock& recipient,
    sched::ThreadControlBlock* thread,
    const sched::PendingSignalInfo& info
)
{
    if (thread && info.queued_value())
    {
        auto* queue = private_signal_queue(*thread);
        if (!queue)
        {
            return JobSignalOutcome::unavailable;
        }
        using Result = PrivateSignalQueue::Enqueue;
        const auto result = queue->enqueue_value(info);
        return result == Result::full                                    ? JobSignalOutcome::full
               : result == Result::queued || result == Result::coalesced ? JobSignalOutcome::accepted
                                                                         : JobSignalOutcome::invalid;
    }
    const bool timer = info.code == sched::PendingSignalInfo::timer_code(JobActions::max_signal);
    if (thread)
    {
        if (info.code != 128 && !timer)
        {
            switch (private_signal_wait_enqueue(kernel, recipient, *thread, info))
            {
                case 0:
                    return JobSignalOutcome::accepted;
                case -11:
                    return JobSignalOutcome::full;
                case -12:
                    return JobSignalOutcome::unavailable;
                default:
                    return JobSignalOutcome::invalid;
            }
        }
        auto* queue = private_signal_queue(*thread);
        if (!queue)
        {
            return JobSignalOutcome::retry;
        }
        const auto result = timer ? queue->enqueue_timer(info.signal, info.timer, info.overrun, info.value)
                                  : queue->enqueue_kernel(info.signal);
        return result == PrivateSignalQueue::Enqueue::queued
                       || (!timer && result == PrivateSignalQueue::Enqueue::coalesced)
                   ? JobSignalOutcome::accepted
                   : JobSignalOutcome::retry;
    }
    if (info.code == 128 || timer)
    {
        // A legacy timer record coalesced into another pending occurrence was
        // not queued; Linux keeps a timer's own record, so it stays owed.
        const auto result = timer ? state.shared.enqueue_timer(info.signal, info.timer, info.overrun, info.value)
                                  : state.shared.enqueue_kernel(info.signal);
        return result == PrivateProcessQueue::Queue::Enqueue::queued
                       || (!timer && result == PrivateProcessQueue::Queue::Enqueue::coalesced)
                   ? JobSignalOutcome::accepted
                   : JobSignalOutcome::retry;
    }
    const bool message = info.code == sched::PendingSignalInfo::message_code(JobActions::max_signal);
    if (info.queued_value() || message)
    {
        using Result = PrivateProcessQueue::Queue::Enqueue;
        const auto result = message ? state.shared.enqueue_message(info) : state.shared.enqueue_value(info);
        if (result == Result::full)
        {
            return JobSignalOutcome::full;
        }
        return result == Result::queued || result == Result::coalesced ? JobSignalOutcome::accepted
                                                                       : JobSignalOutcome::invalid;
    }
    const auto result = state.shared.enqueue(info);
    if (result == PrivateProcessQueue::Enqueue::exhausted)
    {
        runtime_failure = Status::fault("private process signal sequence exhausted");
        started = false;
        return JobSignalOutcome::exhausted;
    }
    return result == PrivateProcessQueue::Enqueue::queued || result == PrivateProcessQueue::Enqueue::coalesced
               ? JobSignalOutcome::accepted
               : JobSignalOutcome::invalid;
}

bool holds_group(const sched::ProcessControlBlock* parent, sched::ProcessId group, sched::ProcessId session)
{
    return parent && parent->pid() != sched::user_init_pid && parent->process_group_id() != group
           && parent->session_id() == session;
}

// Slot order within each group also determines signal order. Group IDs
// can outlive their leaders, so they cannot be indexed by leader slot.
class OrphanGroups
{
public:
    explicit OrphanGroups(sched::SchedulerState& scheduler)
        : scheduler_(scheduler)
    {
        bool stopped = false;
        for (const auto& process : scheduler_.processes())
        {
            order_[count_++] = process.process_slot();
            stopped |= process.job_control().stopped;
        }
        if (!stopped)
        {
            count_ = 0;
            return;
        }
        // Stable radix passes over the four bytes of a task ID.
        std::array<u16, sched::max_processes> scratch;
        auto* from = order_.data();
        auto* to = scratch.data();
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            std::array<u16, 256> offsets{};
            const auto digit = [&](u16 index) { return static_cast<u8>(process(index).process_group_id() >> shift); };
            for (usize i = 0; i < count_; ++i)
            {
                ++offsets[digit(from[i])];
            }
            u16 start = 0;
            for (auto& offset : offsets)
            {
                const auto size = offset;
                offset = start;
                start += size;
            }
            for (usize i = 0; i < count_; ++i)
            {
                to[offsets[digit(from[i])]++] = from[i];
            }
            auto* previous = from;
            from = to;
            to = previous;
        }
    }

    bool empty() const
    {
        return !count_;
    }

    const sched::ProcessControlBlock& process(u16 slot) const
    {
        return scheduler_.slot_process(slot * sched::max_threads_per_process);
    }

    // Visit even a rejected group's members at most once.
    std::span<const u16> take(sched::ProcessId group, sched::ProcessId ignored)
    {
        usize first = 0, last = count_;
        while (first < last)
        {
            const auto middle = first + (last - first) / 2;
            if (process(order_[middle]).process_group_id() < group)
            {
                first = middle + 1;
            }
            else
            {
                last = middle;
            }
        }
        if (first == count_ || process(order_[first]).process_group_id() != group)
        {
            return {};
        }
        const auto bit = u32{1} << (first % 32);
        auto& word = seen_[first / 32];
        if (word & bit)
        {
            return {};
        }
        word |= bit;
        bool stopped = false;
        for (; last < count_; ++last)
        {
            const auto& member = process(order_[last]);
            if (member.process_group_id() != group)
            {
                break;
            }
            stopped |= member.job_control().stopped;
            if (member.pid() == ignored || member.departed())
            {
                continue;
            }
            const auto* parent = scheduler_.find(member.parent_pid());
            if (holds_group(parent, group, member.session_id()))
            {
                return {};
            }
        }
        if (!stopped)
        {
            return {};
        }
        return {order_.data() + first, last - first};
    }

private:
    sched::SchedulerState& scheduler_;
    std::array<u16, sched::max_processes> order_;
    std::array<u32, sched::max_processes / 32> seen_{};
    usize count_{};
};

// Terminal hangups precede the orphan signals. Signal generation posts
// exits for a later pick, so the slot snapshot lasts through both sends.
void jobctl_orphan_pass(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessId parent_pid,
    const PrivateChildExit::Adoption& adoption
)
{
    const SignalHold signals;
    auto& scheduler = kernel.scheduler();
    const TaskTableHold table{scheduler.task_table_lock(), true};
    const auto* exited = scheduler.find(pid);
    if (!exited)
    {
        return;
    }
    const auto group = exited->process_group_id(), session = exited->session_id();
    const auto* parent = scheduler.find(parent_pid);
    const bool own = holds_group(parent, group, session);
    if (!own && adoption.live_children.empty())
    {
        return;
    }
    OrphanGroups groups{scheduler};
    if (groups.empty())
    {
        return;
    }
    PrivateChildExit::JobLinks links;
    const auto consider = [&](sched::ProcessId candidate, sched::ProcessId ignored)
    {
        const auto members = groups.take(candidate, ignored);
        for (auto signal : {job::native.hup, job::native.cont})
        {
            for (auto slot : members)
            {
                static_cast<void>(send_kernel_process_signal(kernel, groups.process(slot).pid(), signal, &links));
            }
        }
    };
    if (own)
    {
        consider(group, pid);
    }
    for (const auto id : adoption.live_children)
    {
        if (const auto* child = scheduler.find(id);
            child && !child->departed() && holds_group(exited, child->process_group_id(), child->session_id()))
        {
            consider(child->process_group_id(), 0);
        }
    }
}
} // namespace

namespace
{
constinit GroupStopScope* group_stop{}; // Under the signal gate.
} // namespace

GroupStopScope::GroupStopScope()
    : outer_(group_stop)
{
    group_stop = this;
}

GroupStopScope::~GroupStopScope()
{
    group_stop = outer_;
}

bool GroupStopScope::orphaned(Kernel& kernel, sched::ProcessId group)
{
    if (group != group_)
    {
        orphaned_ = kernel.scheduler().process_group_orphaned(group);
        group_ = group;
    }
    return orphaned_;
}

bool private_jobctl_discard_stop(Kernel& kernel, const sched::ProcessControlBlock& process, u32 signal)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    // Linux get_signal: TSTP, TTIN and TTOU to an orphaned group are dropped,
    // and init (SIGNAL_UNKILLABLE) never stops on a default action. The signal
    // is in the recipient's numbering: native SIGSTOP is 19, Linux MIPS is 23.
    if (process.pid() == sched::user_init_pid || signal == jobctl_numbering(process).stop)
    {
        return process.pid() == sched::user_init_pid;
    }
    const auto group = process.process_group_id();
    return group_stop ? group_stop->orphaned(kernel, group) : kernel.scheduler().process_group_orphaned(group);
}

void private_jobctl_stop(Kernel& kernel, sched::ProcessControlBlock& process, u32 signal)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    if (process.job_control().stopped)
    {
        return;
    }
    // Under the task table (spec 4.9): stop_process sets the flag under the
    // task lock and kicks every CPU running a thread of the process out of
    // user mode (Linux kick_process); no step enters it again.
    const TaskTableHold table{kernel.scheduler().task_table_lock(), true};
    if (!file_io::prepare_stop(kernel.scheduler(), process, signal))
    {
        return;
    }
    if (auto status = kernel.scheduler().stop_process(process.pid(), static_cast<u8>(signal)); !status)
    {
        runtime_failure = status;
        started = false;
        return;
    }
    jobctl_notify_parent(kernel, process, sched::ChildExitStatus::stopped(signal));
}

bool private_jobctl_stop_wait(Kernel& kernel, sched::ProcessControlBlock& process, sched::ThreadControlBlock& thread)
{
    if (jobctl_stop_decided(process))
    {
        return true;
    }
    auto* state = private_signal_find(process.pid());
    if (state && process.resources().personality == Personality::linux)
    {
        while (const auto signal = jobctl_take_stop(*state, thread, process.process_slot()))
        {
            if (!private_jobctl_discard_stop(kernel, process, signal))
            {
                private_jobctl_stop(kernel, process, signal);
                return true;
            }
        }
    }
    return false;
}

void private_jobctl_settle(Kernel& kernel)
{
    const SignalHold signal_hold;
    for (auto& process : kernel.scheduler().processes_in(settle_slots.indices()))
    {
        const auto slot = process.process_slot();
        settle_slots.set(slot, false);
        if (process.resources().personality != Personality::linux || process.job_control().stopped || process.departed()
            || !private_signal_find(process.pid()))
        {
            continue;
        }
        for (auto& thread : process.live_threads())
        {
            if (!thread.native_active || !private_signal_maybe_pending(kernel, process, thread)
                || kernel.scheduler().wait_snapshot(process, thread).state != sched::ProcessState::blocked)
            {
                continue;
            }
            if (private_jobctl_stop_wait(kernel, process, thread))
            {
                break;
            }
            // An eligible peer can still exit or mask the shared signal.
            private_park_condemn(kernel, process, thread);
        }
    }
    private_terminal_park_settle(kernel);
}

namespace
{
bool jobctl_qualified(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    bool allow_deferred = false
)
{
    const auto wait = kernel.scheduler().wait_snapshot(process, thread);
    return wait.runnable() || (allow_deferred && wait.active && wait.wait_class == sched::WaitClass::deferred)
           || private_wait_interruptible(kernel, process, thread, wait);
}

JobSignalOutcome generate_signal(Kernel& kernel, sched::ProcessControlBlock& recipient, const JobSignalRequest& request)
{
    auto& scheduler = kernel.scheduler();
    const auto pid = recipient.pid();
    // 1. A departed target accepts nothing; a live group needs a live thread.
    if (jobctl_completed(recipient))
    {
        return JobSignalOutcome::departed;
    }
    bool live = false;
    for (const auto& thread : recipient.thread_records())
    {
        live |= jobctl_live(thread);
    }
    if (!live)
    {
        return request.kernel ? JobSignalOutcome::departed : JobSignalOutcome::refused;
    }
    const auto& numbering = jobctl_numbering(recipient);
    const bool linux = recipient.resources().personality == Personality::linux;
    const auto signal = request.info.signal;
    if (!signal || signal > numbering.max)
    {
        return JobSignalOutcome::invalid;
    }
    auto* state = private_signal_process(kernel, pid);
    if (!state)
    {
        return JobSignalOutcome::unavailable;
    }
    const auto action = *state->table.find(signal);
    const bool default_action = action.handler == sched::SignalAction::default_handler;
    const auto kind = job::default_action(numbering, signal);
    const bool init = pid == sched::user_init_pid;
    if (!request.replay)
    {
        // 2. Any stop discards a pending SIGCONT, whatever its action.
        if (job::stop_family(numbering, signal))
        {
            discard_signals(kernel, recipient, state->shared, numbering.cont, SignalDiscard::job_control);
        }
        // 3. SIGCONT discards pending stops and continues, even ignored or blocked.
        else if (signal == numbering.cont)
        {
            for (const auto stop : {numbering.stop, numbering.tstp, numbering.ttin, numbering.ttou})
            {
                discard_signals(kernel, recipient, state->shared, stop, SignalDiscard::job_control);
            }
            file_io::stops[recipient.process_slot()].store(0, std::memory_order_release);
            settle_slots.set(recipient.process_slot(), true);
            if (scheduler.continue_process(pid))
            {
                jobctl_notify_parent(
                    kernel,
                    recipient,
                    sched::ChildExitStatus::continued(numbering.cont),
                    request.links
                );
                // A native fatal default decided while stopped applies now.
                if (state->deferred_fatal)
                {
                    jobctl_condemn(kernel, *state, recipient);
                }
                else if (linux)
                {
                    for (const auto& thread : recipient.live_threads())
                    {
                        if (thread.native_active)
                        {
                            private_park_condemn(kernel, recipient, thread);
                        }
                    }
                }
            }
        }
    }
    // 4. SIGKILL acts at the group's next pick, stopped or not; init ignores it.
    if (signal == numbering.kill)
    {
        if (init)
        {
            return JobSignalOutcome::ignored;
        }
        if (linux)
        {
            state->group_kill = true;
        }
        else
        {
            state->deferred_fatal = static_cast<u8>(signal);
        }
        jobctl_condemn(kernel, *state, recipient);
        return JobSignalOutcome::accepted;
    }
    auto* named = scheduler.find_thread(pid, request.named ? request.named : pid);
    if (!named && !request.directed)
    {
        for (auto& thread : recipient.thread_records())
        {
            if (jobctl_live(thread))
            {
                named = &thread;
                break;
            }
        }
    }
    if (request.directed && (!named || !jobctl_live(*named)))
    {
        return JobSignalOutcome::departed;
    }
    const bool named_blocks = linux && named && jobctl_blocks(*named, signal);
    // 5. Ignored, unless the named task blocks it (Linux sig_ignored). Init
    // (SIGNAL_UNKILLABLE) ignores terminating and stopping defaults under the
    // same rule; a blocked one is queued and dropped when dequeued.
    const bool ignored = jobctl_ignored(numbering, signal, action);
    if (ignored && !named_blocks)
    {
        return JobSignalOutcome::ignored;
    }
    if (init && default_action && !named_blocks
        && (kind == job::DefaultAction::terminate || kind == job::DefaultAction::stop))
    {
        return JobSignalOutcome::ignored;
    }
    // 6. A default stop applies now when deliverable. Linux get_signal drops a
    // deliverable TSTP/TTIN/TTOU in an orphaned group (and any stop of init);
    // otherwise it stays pending for delivery or settle, which apply the same
    // drop. A process already condemned by a fatal signal does not stop.
    const bool stop = default_action && kind == job::DefaultAction::stop;
    if (stop)
    {
        if (state->group_kill || state->deferred_fatal)
        {
            return JobSignalOutcome::ignored;
        }
        bool now = !linux;
        if (linux && request.directed)
        {
            now = jobctl_takes_now(*state, *named, signal, true);
        }
        else if (linux)
        {
            for (auto& thread : recipient.thread_records())
            {
                if ((now = jobctl_takes_now(*state, thread, signal, false)))
                {
                    break;
                }
            }
        }
        if (!now)
        {
            return jobctl_enqueue(kernel, *state, recipient, request.directed ? named : nullptr, request.info);
        }
        if (private_jobctl_discard_stop(kernel, recipient, signal))
        {
            return JobSignalOutcome::ignored;
        }
        private_jobctl_stop(kernel, recipient, signal);
        return JobSignalOutcome::accepted;
    }
    // 7. Native processes never queue: a terminating default is decided now
    // and the first fatal signal wins (KILL above always wins). A stopped
    // native process applies it only after SIGCONT (jobctl_condemn).
    if (!linux)
    {
        if (!state->deferred_fatal)
        {
            state->deferred_fatal = static_cast<u8>(signal);
        }
        jobctl_condemn(kernel, *state, recipient);
        return JobSignalOutcome::accepted;
    }
    // 8. Linux: queue for a thread that can take it. A stopped process takes
    // every signal after SIGCONT, so it stays pending (Linux wants_signal).
    // A terminating default that no thread of a running process can take now
    // is the complete_signal fatal shortcut (never for init). CONT and the
    // stops already acted above, so they are queued rather than refused.
    const bool fatal = !init && default_action && kind == job::DefaultAction::terminate;
    bool unblocked = false, qualified = false;
    for (auto& thread : recipient.thread_records())
    {
        if (!jobctl_live(thread) || (request.directed && &thread != named))
        {
            continue;
        }
        if (thread.native_signal_mask.contains(signal))
        {
            continue;
        }
        unblocked = true;
        qualified |= jobctl_qualified(kernel, recipient, thread, !fatal);
    }
    if (!ignored && unblocked && !qualified && !recipient.job_control().stopped)
    {
        if (fatal)
        {
            if (!state->deferred_fatal)
            {
                state->deferred_fatal = static_cast<u8>(signal);
            }
            jobctl_condemn(kernel, *state, recipient);
            return JobSignalOutcome::accepted;
        }
        const bool acted = !request.replay && (signal == numbering.cont || job::stop_family(numbering, signal));
        // User signals stay pending until the uninterruptible operation completes.
        if (request.kernel && !acted && !request.broadcast && !(init && default_action))
        {
            return JobSignalOutcome::retry;
        }
    }
    return jobctl_enqueue(kernel, *state, recipient, request.directed ? named : nullptr, request.info);
}
} // namespace

// The generation lock order (spec 4.7): the stop family and SIGCONT take
// the task table first (orphaned-group checks, the stop and continue of the
// overlay, the child-channel wakes); every other signal takes none. Under
// it, each task lock is taken by the overlay, the probe and the pending
// exit in turn, never two at once, and the parent's (its SIGCHLD) only
// after the target's was released. A queued signal then probes the waits
// it may interrupt.
JobSignalOutcome private_generate_signal(
    Kernel& kernel,
    sched::ProcessControlBlock& recipient,
    const JobSignalRequest& request
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    const auto& numbering = jobctl_numbering(recipient);
    const auto signal = request.info.signal;
    const bool lineage =
        signal && signal <= numbering.max && (job::stop_family(numbering, signal) || signal == numbering.cont);
    const auto pid = recipient.pid();
    const TaskTableHold table{kernel.scheduler().task_table_lock(), lineage};
    const auto outcome = generate_signal(kernel, recipient, request);
    if (outcome == JobSignalOutcome::accepted)
    {
        if (auto* process = kernel.scheduler().find(pid); process && process == &recipient)
        {
            private_signal_probe(kernel, *process);
        }
    }
    return outcome;
}

namespace
{
void condemn_pending_default(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    bool parking
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    if (process.resources().personality != Personality::linux || process.pid() == sched::user_init_pid)
    {
        return;
    }
    auto* state = private_signal_process(kernel, process.pid());
    if (!state || state->group_kill || state->deferred_fatal)
    {
        return;
    }
    JobPendingView view{private_signal_queue(thread), &state->shared};
    if (!view)
    {
        return;
    }
    const auto& numbering = jobctl_numbering(process);
    auto blocked = thread.native_signal_mask;
    JobPendingView::Delivery next;
    while (view.peek(blocked, next))
    {
        const auto signal = next.info.signal;
        const auto* action = state->table.find(signal);
        if (action && action->handler == sched::SignalAction::default_handler
            && job::default_action(numbering, signal) == job::DefaultAction::terminate)
        {
            if (parking && next.from_shared)
            {
                bool eligible = false;
                for (const auto& peer : process.live_threads())
                {
                    if (&peer != &thread && peer.native_active && !peer.native_signal_mask.contains(signal)
                        && jobctl_qualified(kernel, process, peer))
                    {
                        eligible = true;
                        break;
                    }
                }
                if (eligible)
                {
                    blocked.set(signal);
                    continue;
                }
            }
            state->deferred_fatal = static_cast<u8>(signal);
            jobctl_condemn(kernel, *state, process);
            return;
        }
        blocked.set(signal);
    }
}

} // namespace

// Decide a fatal default before publishing a child or resuming a file call.
void private_condemn_pending(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    condemn_pending_default(kernel, process, thread, false);
}

// A provisional recipient can no longer take its pending default.
void private_park_condemn(Kernel& kernel, sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    if (!process.job_control().stopped && private_signal_maybe_pending(kernel, process, thread))
    {
        if (!jobctl_qualified(kernel, process, thread))
        {
            condemn_pending_default(kernel, process, thread, true);
        }
    }
}

bool private_jobctl_admit_blocked(
    Kernel&,
    const sched::ProcessControlBlock& recipient,
    const sched::ThreadControlBlock& target,
    i32,
    const sched::SchedulerState::WaitSnapshot&
)
{
    return target.owner == recipient.pid() && target.native_active;
}

void notify_parent_death(Kernel& kernel, const sched::ProcessControlBlock& parent, sched::ThreadId tid)
{
    const SignalHold signals;
    const TaskTableLookup table{kernel.scheduler().task_table_lock()};
    for (const auto pid : parent.children())
    {
        auto* child = kernel.scheduler().find(pid);
        if (!child || child->departed() || !child->parent_thread() || (tid && child->parent_thread() != tid))
        {
            continue;
        }
        child->set_parent(parent.pid());
        if (child->resources().personality != Personality::linux)
        {
            continue;
        }
        for (auto& thread : child->thread_records())
        {
            if (const auto signal = thread.parent_death_signal)
            {
                static_cast<void>(private_generate_signal(
                    kernel,
                    *child,
                    {{signal, 0, static_cast<u32>(parent.pid()), parent.credentials().uid}}
                ));
            }
        }
    }
}

KernelSignalSend send_kernel_process_signal(
    Kernel& kernel,
    sched::ProcessId pid,
    u32 signal,
    PrivateChildExit::JobLinks* links
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    auto* recipient = kernel.scheduler().find(pid);
    if (!recipient || recipient->execution() != sched::ProcessExecution::user_process || recipient->created()
        || jobctl_completed(*recipient))
    {
        return KernelSignalSend::departed;
    }
    const auto translated = job::translate(job::native, jobctl_numbering(*recipient), signal);
    if (!translated)
    {
        return KernelSignalSend::ignored;
    }
    switch (private_generate_signal(kernel, *recipient, {{translated, 128, 0, 0}, 0, false, true, false, links}))
    {
        case JobSignalOutcome::accepted:
            return KernelSignalSend::sent;
        case JobSignalOutcome::ignored:
            return KernelSignalSend::ignored;
        case JobSignalOutcome::retry:
            if (const auto* state = private_signal_find(pid); state && jobctl_owe(*state, translated))
            {
                private_signal_probe(kernel, *recipient);
                return KernelSignalSend::owed;
            }
            return KernelSignalSend::departed;
        default:
            return KernelSignalSend::departed;
    }
}

KernelGroupSignal send_kernel_group_signal(Kernel& kernel, sched::ProcessId group, u32 signal)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    // The group is enumerated and signalled under the task table (spec 4.7).
    const TaskTableHold table{kernel.scheduler().task_table_lock(), true};
    GroupStopScope stops;
    // Snapshot PIDs only; each send may change the process table.
    std::array<u32, sched::max_processes> targets;
    usize count = 0;
    for (const auto& process : kernel.scheduler().processes())
    {
        if (group && process.process_group_id() == group && count < targets.size())
        {
            targets[count++] = process.pid();
        }
    }
    KernelGroupSignal result{};
    result.matched = static_cast<u32>(count);
    for (usize i = 0; i < count; ++i)
    {
        switch (send_kernel_process_signal(kernel, targets[i], signal))
        {
            case KernelSignalSend::sent:
                ++result.sent;
                break;
            case KernelSignalSend::ignored:
                ++result.ignored;
                break;
            case KernelSignalSend::departed:
                ++result.departed;
                break;
            case KernelSignalSend::owed:
                ++result.owed;
                break;
        }
    }
    return result;
}

bool private_jobctl_owed(usize slot)
{
    const decltype(owed_slots)::Range range{&owed_slots, slot, slot + 1};
    return range.begin() != range.end();
}

// An uninterruptible wait may have completed on a different CPU since
// generation. Do not wait for the housekeeping cursor to reach this slot.
void private_jobctl_retry(Kernel& kernel, sched::ProcessControlBlock& process)
{
    const SignalHold signals;
    const auto slot = process.process_slot();
    auto& entry = jobctl_owed[slot];
    const auto* state = private_signal_find(process.pid());
    if (entry.pid == process.pid() && state && entry.epoch == state->epoch)
    {
        for (auto bit : sched::SlotIndices{entry.bits})
        {
            const auto signal = static_cast<u32>(bit);
            if (private_generate_signal(kernel, process, {{signal, 128, 0, 0}, 0, false, true, true})
                != JobSignalOutcome::retry)
            {
                entry.bits &= ~(1u << signal);
            }
        }
    }
    if (!entry.bits)
    {
        owed_slots.set(slot, false);
        entry = {};
    }
}

bool private_jobctl_service(Kernel& kernel)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    // Resume at the first untried signal. Blocked and stale slots cost budget too.
    static usize slot{}, first{};
    usize budget = sched::job_signal_budget;
    for (auto index : owed_slots.indices().from(slot))
    {
        if (!budget)
        {
            slot = index;
            first = 0;
            return false;
        }
        auto& entry = jobctl_owed[index];
        if (!entry.bits)
        {
            --budget;
            owed_slots.set(index, false);
            continue;
        }
        auto* process = kernel.scheduler().find(entry.pid);
        const auto* state = private_signal_find(entry.pid);
        if (!process || jobctl_completed(*process) || !state || state->epoch != entry.epoch)
        {
            --budget;
            owed_slots.set(index, false);
            entry = {};
            continue;
        }
        for (auto bit : sched::SlotIndices{entry.bits}.from(index == slot ? first : 0))
        {
            if (!budget)
            {
                slot = index;
                first = bit;
                return false;
            }
            --budget;
            const auto signal = static_cast<u32>(bit);
            const auto outcome = private_generate_signal(kernel, *process, {{signal, 128, 0, 0}, 0, false, true, true});
            if (outcome != JobSignalOutcome::retry)
            {
                entry.bits &= ~(u32{1} << signal);
            }
            // The table may have been retired by a fatal decision; re-resolve.
            process = kernel.scheduler().find(entry.pid);
            if (!process || jobctl_completed(*process))
            {
                entry = {};
                break;
            }
        }
        if (!entry.bits)
        {
            owed_slots.set(index, false);
            entry = {};
        }
    }
    slot = first = 0;
    // Owed work alone causes no step. The CPU that resumes a completed wait
    // posts CPU 0.
    return false;
}

void private_jobctl_retire(sched::ProcessId pid)
{
    if (runtime_kernel)
    {
        if (const auto slot = runtime_kernel->scheduler().slot_of(pid))
        {
            settle_slots.set(*slot, false);
            terminal_parks.set(*slot, false);
        }
    }
    if (auto* entry = jobctl_owed_find(pid))
    {
        *entry = {};
    }
}

void private_jobctl_discard_owed(sched::ProcessId pid, u32 signal)
{
    if (signal >= 32)
    {
        return;
    }
    if (auto* entry = jobctl_owed_find(pid))
    {
        if (!(entry->bits &= ~(u32{1} << signal)))
        {
            *entry = {};
        }
    }
}

bool private_signal_ignored_or_blocked(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    u32 signal
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    const auto translated = job::translate(job::native, jobctl_numbering(process), signal);
    auto* state = translated ? private_signal_process(kernel, process.pid()) : nullptr;
    if (!state)
    {
        return false;
    }
    if (state->table.find(translated)->handler == sched::SignalAction::ignored_handler)
    {
        return true;
    }
    return process.resources().personality == Personality::linux && thread.native_signal_mask.contains(translated);
}

bool private_group_orphaned(Kernel& kernel, sched::ProcessId group)
{
    return kernel.scheduler().process_group_orphaned(group);
}

// Linux __tty_check_change for a background member of its terminal's
// foreground session: ignored or blocked SIGTTIN is EIO and SIGTTOU allowed,
// an orphaned group gets EIO, else the signal goes to the caller's group and
// the call restarts. A caller that neither stopped nor has a signal that can
// interrupt the park (init drops its stop; a Linux call without a captured
// syscall origin cannot bind one) gets EIO rather than a park that nothing
// ends (section 14, item 13).
BackgroundAccess private_terminal_background(
    Kernel& kernel,
    sched::ProcessControlBlock& caller,
    sched::ThreadControlBlock& thread,
    u32 signal
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    if (private_signal_ignored_or_blocked(kernel, caller, thread, signal))
    {
        return signal == job::native.ttin ? BackgroundAccess::io_error : BackgroundAccess::allowed;
    }
    const auto group = caller.process_group_id();
    if (private_group_orphaned(kernel, group))
    {
        return BackgroundAccess::io_error;
    }
    // A continue can run between this stop and the job-control park.
    thread.terminal_gate_mark = kernel.scheduler().wait_snapshot(caller, thread).continue_generation;
    static_cast<void>(send_kernel_group_signal(kernel, group, signal));
    const auto* process = kernel.scheduler().find(caller.pid());
    if (!process || jobctl_completed(*process))
    {
        return BackgroundAccess::io_error;
    }
    if (jobctl_stop_decided(*process))
    {
        return BackgroundAccess::restart;
    }
    u32 pending{};
    sched::SignalAction action{};
    const bool bindable =
        process->resources().personality != Personality::linux || syscall_origins.identity(*process, thread).capture;
    return bindable && private_signal_interrupting(kernel, *process, thread, pending, action)
               ? BackgroundAccess::restart
               : BackgroundAccess::io_error;
}

i64 private_job_control_park(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    u64 key,
    i32 fd,
    bool& complete
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    auto ticket = register_terminal_wait(kernel.scheduler(), sched::ThreadWaitReason::job_control, key);
    if (!ticket)
    {
        return error(ticket.status());
    }
    terminal_parks.set(process.process_slot(), true);
    thread.console_wait_epoch = 0;
    if (process.resources().personality == Personality::linux)
    {
        if (const auto origin = syscall_origins.identity(process, thread); origin.capture)
        {
            // The park replaces any data-wait binding of this frame.
            syscall_origins.release_terminal(origin, thread.native_frame, false);
            if (!syscall_origins.bind(
                    origin,
                    thread.native_frame,
                    SyscallOrigins::TerminalControlBinding{ticket.value(), fd, key}
                ))
            {
                syscall_origins.revoke(thread);
            }
        }
    }
    complete = false;
    return -11;
}

i64 native_signal_action(Kernel& kernel, sched::ProcessControlBlock& process, const std::array<uptr, 6>& a)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    // Order: sigsetsize, act copy, number, KILL/STOP, handler, flags/mask,
    // SIGCHLD SIG_IGN, commit, oact copy (a fault there follows the commit).
    if (a[3] != 8)
    {
        return -22;
    }
    auto& space = process.resources().native_space;
    ok_sigaction requested{};
    if (a[1] && !uaccess::copy_from_user(space, &requested, a[1], sizeof(requested)))
    {
        return -14;
    }
    const auto signal = static_cast<i32>(a[0]);
    if (signal < 1 || signal > OK_NATIVE_SIGNAL_MAX)
    {
        return -22;
    }
    if (a[1])
    {
        if (signal == OK_SIGKILL || signal == OK_SIGSTOP)
        {
            return -22;
        }
        if (requested.handler != OK_SIG_DFL && requested.handler != OK_SIG_IGN)
        {
            return -22;
        }
        if (requested.flags || requested.mask)
        {
            return -22;
        }
        // No autoreap: refusing beats silently diverging from POSIX.
        if (signal == OK_SIGCHLD && requested.handler == OK_SIG_IGN)
        {
            return -22;
        }
    }
    auto* state = private_signal_process(kernel, process.pid());
    if (!state)
    {
        return -12;
    }
    auto& current = *state->table.find(static_cast<u32>(signal));
    const ok_sigaction old{current.handler, 0, 0};
    if (a[1])
    {
        current = {};
        current.handler = requested.handler;
        if (requested.handler == OK_SIG_IGN)
        {
            private_jobctl_discard_owed(process.pid(), static_cast<u32>(signal));
        }
    }
    if (a[2] && !uaccess::copy_to_user(space, a[2], &old, sizeof(old)))
    {
        return -14;
    }
    return 0;
}

void private_jobctl_exec(Kernel& kernel, sched::ProcessControlBlock& process, Personality previous)
{
    auto* state = private_signal_find(process.pid());
    if (!state)
    {
        return;
    }
    const auto personality = process.resources().personality;
    // Owed signals survive an exec in the same personality, like Linux shared
    // pending signals; a personality change drops them with their numbering.
    if (personality != previous)
    {
        private_jobctl_retire(process.pid());
    }
    const auto &from = private_job_numbering(previous), &to = jobctl_numbering(process);
    if (&from != &to)
    {
        // Exec already reset every action other than SIG_IGN.
        sched::SignalActionTable next{};
        for (u32 signal = 1; signal <= from.max; ++signal)
        {
            if (state->table.find(signal)->handler == sched::SignalAction::ignored_handler)
            {
                if (const auto translated = job::translate(from, to, signal))
                {
                    next.find(translated)->handler = sched::SignalAction::ignored_handler;
                }
            }
        }
        state->table = next;
    }
    // The native personality has no SIGCHLD SIG_IGN (no autoreap, section 9.5):
    // an inherited one reverts to SIG_DFL.
    if (personality != Personality::linux)
    {
        *state->table.find(job::native.child) = {};
    }
    static_cast<void>(kernel);
}

Status private_exit_commit(
    Kernel& kernel,
    sched::ProcessId pid,
    const PrivateChildExit::Completion& completion,
    const PrivateChildExit::Adoption& adoption
)
{
    if (auto status = PrivateChildExit::commit_adoption(kernel.scheduler(), adoption, private_signal_find); !status)
    {
        return status;
    }
    // Terminal signals precede the orphan signals (Linux disassociate_ctty runs
    // before kill_orphaned_pgrp).
    tty_drain_outbox(kernel);
    jobctl_orphan_pass(kernel, pid, completion.parent, adoption);
    return runtime_failure;
}

// Interruptible terminal waits of Linux processes (docs/modules/tty.md
// section 9.9), and a native module's file calls parked on their file
// (docs/modules/module-files.md "Signals"). One constrained family serves the
// PTY continuation (a captured wait object), the console read and the module
// call (their frames are re-dispatched),
// with the same order as the pipe families: readiness first, then the first
// pending signal that interrupts; a terminating default ends the process, a
// handler gets EINTR (a partial write its count) or a restart under SA_RESTART.
namespace
{
template <typename Binding>
bool jobctl_publish_restart(
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    const SyscallOrigins::Identity& origin,
    const Binding& binding
)
{
#if defined(OK_PRIVATE_MIPS64_N64_SIGNAL) || defined(OK_PRIVATE_PPC32_SIGNAL)
    using Publication = SyscallRestartPublication<private_signal_profile>;
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    auto* state = private_n64_state(process, thread);
    const auto identity = private_n64_identity(process, thread);
    const auto capability = private_n64_backend::capability();
#else
    auto* state = private_ppc_state(process, thread);
    const auto identity = private_ppc_identity(process, thread);
    const auto capability = private_ppc_backend::capability();
#endif
    if (!state)
    {
        return false;
    }
    auto staged =
        Publication::stage(syscall_origins, origin, binding, *state, identity, thread.native_frame, capability);
    return staged && Publication::commit(staged.value(), origin, binding, identity, thread.native_frame, capability);
#else
    static_cast<void>(process);
    const auto permit = syscall_origins.prepare_restart(origin, thread.native_frame, binding);
    if (!permit || !syscall_origins.consume_restart(permit.value(), origin, thread.native_frame, binding))
    {
        return false;
    }
    thread.native_frame = permit.value().plan().frame;
    return true;
#endif
}

template <typename Access>
concept TerminalWaitAccess = requires(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    typename Access::Selection& selection,
    const SyscallOrigins::Identity& origin
) {
    { Access::kind } -> std::convertible_to<std::string_view>;
    // The thread's bound wait of this kind, owned by `origin`.
    { Access::find(kernel, process, thread, origin, selection) } -> std::same_as<bool>;
    // The call would complete now (data, EOF, room or an error).
    { Access::ready_now(kernel, process, std::as_const(selection)) } -> std::same_as<bool>;
    { Access::restartable(std::as_const(selection)) } -> std::same_as<bool>;
    { Access::interrupted_result(std::as_const(selection)) } -> std::same_as<i64>;
    {
        Access::with_binding(std::as_const(selection), [](const auto&) { return true; })
    } -> std::same_as<bool>;
    Access::retire(kernel, thread, std::as_const(selection), i64{});
};

struct PtyWaitAccess
{
    static constexpr std::string_view kind = "pty";

    struct Selection
    {
        memory::ObjectHandle object{};
        PtyWait wait{};
    };

    static bool find(
        Kernel&,
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        const SyscallOrigins::Identity& origin,
        Selection& out
    )
    {
        const auto object = thread_wait_object(pty_waits, thread);
        if (!object.pool)
        {
            return false;
        }
        auto resolved = pty_wait_objects.resolve(object);
        if (!resolved)
        {
            return false;
        }
        const auto& wait = *resolved.value();
        if (wait.pid != process.pid() || wait.tid != thread.tid || wait.personality != Personality::linux
            || !wait.origin || wait.origin != origin.capture)
        {
            return false;
        }
        const bool bound =
            wait.writing
                ? syscall_origins.validate_bound(origin, thread.native_frame, pty_write_origin_binding(object, wait))
                : syscall_origins.validate_bound(origin, thread.native_frame, pty_read_origin_binding(object, wait));
        if (!bound)
        {
            return false;
        }
        out.object = object;
        out.wait = wait;
        return true;
    }

    static bool ready_now(Kernel& kernel, const sched::ProcessControlBlock&, const Selection& selection)
    {
        const auto& wait = selection.wait;
        if (wait.writing)
        {
            return pty_write_ready(kernel, wait);
        }
        const auto state = kernel.scheduler().pty_read_state(wait.description, wait.count, wait.vtime);
        return !state || state.value().wait == decltype(state.value().wait)::none;
    }

    static bool restartable(const Selection& selection)
    {
        return !selection.wait.committed;
    }

    static i64 interrupted_result(const Selection& selection)
    {
        return selection.wait.committed ? static_cast<i64>(selection.wait.committed) : -4;
    }

    template <typename Visit>
    static auto with_binding(const Selection& selection, Visit&& visit)
    {
        return selection.wait.writing ? visit(pty_write_origin_binding(selection.object, selection.wait))
                                      : visit(pty_read_origin_binding(selection.object, selection.wait));
    }

    static void retire(Kernel& kernel, sched::ThreadControlBlock&, const Selection& selection, i64 result)
    {
        cancel_pty_wait(kernel, selection.object, "interrupted", result);
    }
};

struct ConsoleReadAccess
{
    static constexpr std::string_view kind = "console";

    struct Selection
    {
        SyscallOrigins::ConsoleReadBinding binding{};
    };

    static bool find(
        Kernel&,
        const sched::ProcessControlBlock&,
        const sched::ThreadControlBlock& thread,
        const SyscallOrigins::Identity& origin,
        Selection& out
    )
    {
        if (!thread.console_wait_epoch)
        {
            return false;
        }
        const auto bound = syscall_origins.bound_console_read(origin, thread.native_frame);
        if (!bound || bound->epoch != thread.console_wait_epoch)
        {
            return false;
        }
        out.binding = *bound;
        return true;
    }

    // Lease authority and an ldisc read of the call's bytes that would
    // complete; the re-dispatch then reads. No foreground check: background
    // reads are gated at entry.
    static bool ready_now(Kernel& kernel, const sched::ProcessControlBlock& process, const Selection& selection)
    {
        return kernel.scheduler().console_read_ready(process.pid(), selection.binding.epoch, selection.binding.bytes);
    }

    static bool restartable(const Selection&)
    {
        return true;
    }

    static i64 interrupted_result(const Selection&)
    {
        return -4;
    }

    template <typename Visit>
    static auto with_binding(const Selection& selection, Visit&& visit)
    {
        return visit(selection.binding);
    }

    static void retire(Kernel&, sched::ThreadControlBlock& thread, const Selection& selection, i64)
    {
        syscall_origins.retire_binding(&thread, selection.binding);
        thread.console_wait_epoch = 0;
    }
};

// A job-control park is never ready: a continue or foreground change ends it
// and the call re-dispatches; only a signal interrupts it here.
struct JobControlAccess
{
    static constexpr std::string_view kind = "job_control";

    struct Selection
    {
        SyscallOrigins::TerminalControlBinding binding{};
    };

    static bool find(
        Kernel&,
        const sched::ProcessControlBlock&,
        const sched::ThreadControlBlock& thread,
        const SyscallOrigins::Identity& origin,
        Selection& out
    )
    {
        const auto bound = syscall_origins.bound_terminal_control(origin, thread.native_frame);
        if (!bound)
        {
            return false;
        }
        out.binding = *bound;
        return true;
    }

    static bool ready_now(Kernel&, const sched::ProcessControlBlock&, const Selection&)
    {
        return false;
    }

    static bool restartable(const Selection&)
    {
        return true;
    }

    static i64 interrupted_result(const Selection&)
    {
        return -4;
    }

    template <typename Visit>
    static auto with_binding(const Selection& selection, Visit&& visit)
    {
        return visit(selection.binding);
    }

    static void retire(Kernel&, sched::ThreadControlBlock& thread, const Selection& selection, i64)
    {
        syscall_origins.retire_binding(&thread, selection.binding);
    }
};

// A native module's file call parked on the file's channel (a blocking read,
// or a call whose module returned -ERESTARTSYS; docs/modules/module-files.md
// "Signals"). Readiness is never asked of the module here: no module code runs
// under the signal gate, and an interruption consumes nothing the module holds
// (the next call gets it). The call re-dispatches when its wait completes.
struct ModuleCallAccess
{
    static constexpr std::string_view kind = "module";

    struct Selection
    {
        SyscallOrigins::ModuleCallBinding binding{};
        bool timed_socket{};
    };

    static bool find(
        Kernel&,
        const sched::ProcessControlBlock&,
        const sched::ThreadControlBlock& thread,
        const SyscallOrigins::Identity& origin,
        Selection& out
    )
    {
        const auto bound = syscall_origins.bound_module_call(origin, thread.native_frame);
        if (!bound)
        {
            return false;
        }
        out.binding = *bound;
        out.timed_socket = thread.batch_socket_deadline != 0;
        return true;
    }

    static bool ready_now(Kernel&, const sched::ProcessControlBlock&, const Selection& selection)
    {
        // A call that a service let sleep comes back for its result and takes the signal itself.
        if (selection.binding.key >> 56 == ModuleCallParking::key >> 56)
        {
            return true;
        }
        // A completed IPC vector or receive has already consumed its input.
        return ipc::sysv::wait_key(selection.binding.key) && sysv_completed(selection.binding.ticket);
    }

    static bool restartable(const Selection& selection)
    {
        return !selection.timed_socket && !ipc::sysv::wait_key(selection.binding.key)
               && !event::wait_key(selection.binding.key) && selection.binding.key != sched::mqueue_timed_key;
    }

    static i64 interrupted_result(const Selection& selection)
    {
        const auto& binding = selection.binding;
        return event::wait_key(binding.key) ? event::hooks.interrupted(binding.key, binding.ticket, false) : -4;
    }

    template <typename Visit>
    static auto with_binding(const Selection& selection, Visit&& visit)
    {
        return visit(selection.binding);
    }

    static void retire(Kernel& kernel, sched::ThreadControlBlock& thread, const Selection& selection, i64)
    {
        syscall_origins.retire_binding(&thread, selection.binding);
        interrupt_file_wait(kernel, thread, selection.binding.ticket);
        cancel_lock_waits(kernel, thread.owner, thread.tid);
        if (ipc::sysv::wait_key(selection.binding.key))
        {
            sysv_cancel(thread.owner, thread.tid);
        }
        if (event::wait_key(selection.binding.key))
        {
            static_cast<void>(event::hooks.interrupted(selection.binding.key, selection.binding.ticket, true));
        }
        cancel_queue_waits(kernel, thread.owner, thread.tid);
    }
};

template <typename Access>
requires TerminalWaitAccess<Access>
struct TerminalSignalFamily
{
    struct Selected
    {
        typename Access::Selection wait{};
        SyscallOrigins::Identity origin{};
        u32 signal{};
        sched::SignalAction action{};
    };

    static bool owned(
        Kernel& kernel,
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        Selected& out
    )
    {
        if (kernel.scheduler().find(process.pid()) != &process
            || kernel.scheduler().find_thread(process.pid(), thread.tid) != &thread
            || process.resources().personality != Personality::linux || thread.owner != process.pid()
            || !thread.native_active || !thread.syscall_pending
            || !kernel.scheduler().wait_snapshot(process, thread).live())
        {
            return false;
        }
        out.origin = syscall_origins.identity(process, thread);
        return out.origin.capture && Access::find(kernel, process, thread, out.origin, out.wait);
    }

    static bool select(
        Kernel& kernel,
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        Selected& out
    )
    {
        return owned(kernel, process, thread, out) && !Access::ready_now(kernel, process, out.wait)
               && private_signal_interrupting(kernel, process, thread, out.signal, out.action);
    }

    static bool complete(Kernel& kernel, sched::ProcessControlBlock& process, sched::ThreadControlBlock& thread)
    {
        Selected selected;
        if (!select(kernel, process, thread, selected))
        {
            return false;
        }
        if (selected.action.handler == sched::SignalAction::default_handler)
        {
            finish(kernel, process.pid(), 0, static_cast<u8>(selected.signal));
            return false;
        }
        constexpr u64 sa_restart = 0x10000000;
        const auto ticket = Access::with_binding(selected.wait, [](const auto& binding) { return binding.ticket; });
        const bool restart = Access::restartable(selected.wait) && (selected.action.flags & sa_restart) != 0;
        const i64 result = Access::interrupted_result(selected.wait);
        const bool published = restart
                                   ? Access::with_binding(
                                         selected.wait,
                                         [&](const auto& binding)
                                         { return jobctl_publish_restart(process, thread, selected.origin, binding); }
                                     )
                                   : set_result(process, thread.native_frame, result).ok();
        if (!published)
        {
            runtime_failure = Status::fault("terminal signal publication lost owned origin");
            started = false;
            return false;
        }
        // No scheduler or user boundary occurs from selection through handler setup.
        if (kernel.scheduler().signal_wait(ticket) == sched::SchedulerState::WaitClaim::stale)
        {
            runtime_failure = Status::fault("terminal signal lost current wait");
            started = false;
            return false;
        }
        Access::retire(kernel, thread, selected.wait, restart ? 0 : result);
        thread.syscall_pending = false;
        if (!runtime_failure)
        {
            started = false;
            return false;
        }
#ifdef OK_ENABLE_TEST_POINTS
        emit("OK_NATIVE_TERMINAL_SIGNAL pid=");
        emit_number(process.pid());
        emit(" tid=");
        emit_number(thread.tid);
        emit(" kind=");
        emit(Access::kind);
        emit(" wait=");
        emit_number(ticket.generation);
        emit(" signal=");
        emit_number(selected.signal);
        emit(restart ? " outcome=restart" : result > 0 ? " outcome=partial" : " outcome=eintr");
        emit(" pc=");
        emit_number(thread.native_frame.pc);
        emit("\n");
#endif
        return true;
    }
};

using PtySignalFamily = TerminalSignalFamily<PtyWaitAccess>;
using ConsoleSignalFamily = TerminalSignalFamily<ConsoleReadAccess>;
using JobControlSignalFamily = TerminalSignalFamily<JobControlAccess>;
using ModuleCallSignalFamily = TerminalSignalFamily<ModuleCallAccess>;
} // namespace

bool private_fork_stop(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
)
{
    const SignalHold signal_hold;
    auto* state = private_signal_find(process.pid());
    if (!state || state->group_kill || state->deferred_fatal)
    {
        return false;
    }
    const auto pending = JobPendingView{private_signal_queue(thread), &state->shared}.pending_mask();
    const auto& n = jobctl_numbering(process);
    for (const auto signal : {n.stop, n.tstp, n.ttin, n.ttou})
    {
        if (!pending.contains(signal) || thread.native_signal_mask.contains(signal))
        {
            continue;
        }
        const auto* action = state->table.find(signal);
        if (!action || action->handler != sched::SignalAction::default_handler
            || private_jobctl_discard_stop(kernel, process, signal))
        {
            continue;
        }
        // Leave both queues intact. Normal delivery must run earlier handlers first.
        const sched::AddressSpaceGate::Hold hold(process.resources().vm().mm);
        const auto origin = syscall_origins.identity(process, thread);
        if (origin.capture && jobctl_publish_restart(process, thread, origin, SyscallOrigins::ForkBinding{}))
        {
            thread.syscall_pending = false;
            complete = false;
        }
        return true;
    }
    return false;
}

bool publish_tcp_restart(
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    const SyscallOrigins::TcpBinding& binding
)
{
    return jobctl_publish_restart(process, thread, syscall_origins.identity(process, thread), binding);
}

bool private_terminal_signal_owned(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    PtySignalFamily::Selected pty;
    ConsoleSignalFamily::Selected console;
    JobControlSignalFamily::Selected park;
    ModuleCallSignalFamily::Selected module;
    return PtySignalFamily::owned(kernel, process, thread, pty)
           || ConsoleSignalFamily::owned(kernel, process, thread, console)
           || JobControlSignalFamily::owned(kernel, process, thread, park)
           || ModuleCallSignalFamily::owned(kernel, process, thread, module);
}

bool private_terminal_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    PtySignalFamily::Selected pty;
    ConsoleSignalFamily::Selected console;
    JobControlSignalFamily::Selected park;
    ModuleCallSignalFamily::Selected module;
    return PtySignalFamily::select(kernel, process, thread, pty)
           || ConsoleSignalFamily::select(kernel, process, thread, console)
           || JobControlSignalFamily::select(kernel, process, thread, park)
           || ModuleCallSignalFamily::select(kernel, process, thread, module);
}

bool private_terminal_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
)
{
    PtySignalFamily::Selected pty;
    if (PtySignalFamily::owned(kernel, process, thread, pty))
    {
        return PtySignalFamily::complete(kernel, process, thread);
    }
    JobControlSignalFamily::Selected park;
    if (JobControlSignalFamily::owned(kernel, process, thread, park))
    {
        return JobControlSignalFamily::complete(kernel, process, thread);
    }
    ModuleCallSignalFamily::Selected module;
    if (ModuleCallSignalFamily::owned(kernel, process, thread, module))
    {
        return ModuleCallSignalFamily::complete(kernel, process, thread);
    }
    return ConsoleSignalFamily::complete(kernel, process, thread);
}

// A park that no stop holds lives on the signal its check sent. Once that
// signal is gone (another thread took it, a SIGCONT or SIG_IGN discarded it)
// the park ends and the call re-runs its check, as Linux restarts the call
// and runs __tty_check_change again: a new signal, EIO, or the call itself.
void private_terminal_park_settle(Kernel& kernel)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    for (auto& process : kernel.scheduler().processes_in(terminal_parks.indices()))
    {
        const auto slot = process.process_slot();
        terminal_parks.set(slot, false);
        if (process.departed() || process.job_control().stopped)
        {
            continue;
        }
        if (jobctl_stop_decided(process))
        {
            terminal_parks.set(slot, true);
            continue;
        }
        for (auto& thread : process.thread_records())
        {
            const auto wait = kernel.scheduler().wait_snapshot(process, thread);
            if (wait.view == sched::SchedulerState::WaitView::not_waiting
                || wait.reason != sched::ThreadWaitReason::job_control)
            {
                continue;
            }
            JobControlSignalFamily::Selected park;
            u32 signal{};
            sched::SignalAction action{};
            // A decided stop needs no restart binding. An early continue
            // releases even an unbound park.
            if (JobControlSignalFamily::owned(kernel, process, thread, park)
                && private_signal_interrupting(kernel, process, thread, signal, action))
            {
                terminal_parks.set(slot, true);
                continue;
            }
            static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
        }
    }
}
#endif
} // namespace runtime_detail
} // namespace ok::user::native
